# SPEC.md — Limit Order Book Matching Engine (C++)

**Status:** v1.0 — written before implementation
**Purpose:** This document defines the exact behavior of the matching engine. Every rule here becomes a unit test. Every "Rationale" note is an interview answer.

---

## 1. Scope

### In scope (v1)

- Single instrument, single-threaded, in-memory limit order book
- Price-time priority (FIFO within price level)
- Order types: `LIMIT`, `MARKET`
- Time-in-force: `GTC`, `IOC`, `FOK`
- Cancel by order ID
- Deterministic event output: acks, fills, cancels, rejects
- Latency and throughput benchmark harness
- C ABI / pybind11 binding for the Part 2 agent simulation

### Out of scope (v1) — explicitly

- Multiple instruments (the book is instrument-agnostic; the caller shards)
- Multithreading, lock-free queues, networking, FIX/ITCH parsing
- Persistence, recovery, sequencing gaps
- Stop orders, iceberg/hidden quantity, pegged orders, auctions/crossing sessions
- Modify/replace (a modify is `cancel` + `new`, which loses queue priority — same as most real venues for price/size-up changes)
- Fees, margin, position limits, risk checks
- Self-trade prevention (see §5.7)

**Rationale for the cuts:** each of these is a real feature of a real venue, but none of them change the core data-structure story. A tight engine that handles every edge case in §5 is worth more than a sprawling one that mishandles a cancel-after-fill.

---

## 2. Domain model

### 2.1 Fundamental types

```cpp
using OrderId = std::uint64_t;   // caller-assigned, must be unique among live orders
using Price   = std::int64_t;    // INTEGER TICKS, never a float
using Qty     = std::uint64_t;   // integer units/lots
using Seq     = std::uint64_t;   // engine-assigned arrival sequence, monotonic

enum class Side        : std::uint8_t { Buy, Sell };
enum class OrdType     : std::uint8_t { Limit, Market };
enum class TimeInForce : std::uint8_t { GTC, IOC, FOK };
```

### 2.2 Prices are integers. Non-negotiable.

All prices are expressed in **ticks**, an integer count of the minimum price increment. Display conversion (`ticks × tick_size`) happens only at the presentation boundary, never inside the engine.

**Rationale (interview answer):** three reasons, in order of importance.

1. **Exact equality.** Price levels are keyed by price. `0.1 + 0.2 != 0.3` in IEEE-754, so with floats two orders intended for the same level can land in different map keys, silently splitting the queue and breaking FIFO priority.
2. **Exact comparison.** The crossing condition (`bid >= ask`) must be exact. A float epsilon-comparison introduces a policy decision into the hot path.
3. **No drift in accounting.** Notional = `price_ticks × qty` stays exact in integer arithmetic; summed P&L over a million fills does not accumulate error.

Integer compare is also a single instruction versus FP compare plus flag handling, but that is a distant fourth reason and I would not lead with it.

**Range:** `Price` is signed `int64_t` and negative prices are representable. This is deliberate — negative prices occur in real markets (WTI, April 2020; European power). The engine does not reject them.

Two sentinels are reserved and are **not** valid limit prices:

```cpp
constexpr Price PRICE_INVALID = std::numeric_limits<Price>::min();
constexpr Price PRICE_MAX     = std::numeric_limits<Price>::max();
```

Market orders are internally represented as a limit at `PRICE_MAX` (buy) or `PRICE_INVALID + 1` (sell), which lets the matching loop stay a single code path. This is an implementation detail and must not leak into the public API.

### 2.3 Order

```cpp
struct Order {
    OrderId     id;
    Seq         seq;         // assigned on accept; the tiebreaker for time priority
    Side        side;
    OrdType     type;
    TimeInForce tif;
    Price       price;       // ticks; ignored (and must be PRICE_INVALID) for Market
    Qty         qty;         // original quantity, immutable after accept
    Qty         remaining;   // qty minus cumulative filled
};
```

`remaining` is the only mutable field after acceptance. `qty - remaining` is the filled quantity; it is not stored separately.

### 2.4 Trade

```cpp
struct Trade {
    Seq     seq;              // engine-assigned, monotonic across all trades
    Price   price;            // ALWAYS the resting order's price (see §4.2)
    Qty     qty;
    OrderId aggressor_id;     // the incoming, liquidity-taking order
    OrderId resting_id;       // the book-resident, liquidity-providing order
    Side    aggressor_side;   // Buy => the trade lifted the offer
};
```

**Rationale for carrying `aggressor_side`:** it is the trade sign. Part 2's markout and order-flow-imbalance calculations need to know which side initiated, and reconstructing it downstream from the mid-price is a lossy heuristic (the "tick rule"). Real feeds carry this; so does this one.

### 2.5 Result of a submission

```cpp
enum class Status : std::uint8_t {
    Accepted,        // resting on the book (possibly after partial fill)
    FilledComplete,  // fully filled, nothing rested
    Cancelled,       // IOC/FOK/Market remainder killed, or unfilled entirely
    Rejected         // never entered the book; see RejectReason
};

enum class RejectReason : std::uint8_t {
    None,
    DuplicateOrderId,
    ZeroQuantity,
    InvalidPrice,         // limit order with PRICE_INVALID, or market order with a price set
    UnknownOrder,         // cancel of an ID the engine has never seen or no longer holds
    AlreadyComplete       // cancel of an order that is fully filled (see §5.4)
};

struct SubmitResult {
    Status        status;
    RejectReason  reason;
    OrderId       id;
    Qty           filled_qty;
    Price         avg_fill_price;   // rounded, informational only; PRICE_INVALID if no fills
    std::span<const Trade> trades;  // view into the engine's per-call trade buffer
};
```

`trades` is a **view into a member buffer that is overwritten on the next call**. The caller copies if it needs to retain. This avoids an allocation per submit on the hot path.

---

## 3. Order lifecycle

```
                 submit()
                    |
              [validate §5.1]
               /          \
          Rejected     [match §4]
                        /      \
             remaining==0    remaining>0
                  |               |
           FilledComplete    TIF check
                              /      \
                          GTC        IOC/FOK/Market
                           |               |
                    rest on book       Cancelled
                           |
                    ┌──────┴──────┐
                 cancel()      further fills
                    |               |
               Cancelled       (partial → stays)
                                    |
                              (full → removed,
                               FilledComplete)
```

An order is **live** if it is resting on the book with `remaining > 0`. Only live orders appear in the order-ID index. The moment an order is fully filled or cancelled, it is erased from the index and its level; the engine keeps **no** history of dead orders.

**Consequence, and it is deliberate:** a cancel for a fully-filled order and a cancel for an order ID that never existed are indistinguishable to the engine. See §5.4 for how this is resolved.

---

## 4. Matching rules

### 4.1 Price-time priority

Resting orders are matched in order of:

1. **Price** — best price first. For bids, highest; for asks, lowest.
2. **Time** — within a price level, earliest arrival (lowest `seq`) first, strict FIFO.

**Rationale (interview answer):** price-time is the dominant model because it makes the incentive structure clean. Price priority rewards the trader willing to give up the most economically; time priority rewards the trader who committed to a quote earliest and has therefore borne the most risk of being adversely selected while resting. Together they give liquidity providers a deterministic, non-discretionary reason to quote tighter and earlier, which is exactly what a venue wants to maximize.

The main alternative is **pro-rata** (fill proportionally to displayed size at the level), used on some short-term interest-rate futures — e.g. CME Eurodollar/SOFR. It is chosen where the tick is wide relative to the instrument's volatility: when everyone is queued at the same price because the tick is too coarse to improve on, time priority creates a lottery on queue position and encourages massive size inflation to grab it. Pro-rata rewards displayed size instead. The tradeoff is that pro-rata *also* encourages size inflation (quoting more than you want to trade), which venues then patch with size-pro-rata caps and top-order allocation. Most venues with a fine tick use price-time because it is simpler and the incentives are less gameable.

Follow-up worth being ready for: *"What's the cost of price-time?"* — it makes queue position a valuable, non-transferable asset, which is a large part of why latency matters so much. In a pro-rata book, being first is worth much less.

### 4.2 Fill price: the resting order's price

When an aggressive order crosses a resting order, **the trade prints at the resting order's price.** Price improvement accrues entirely to the aggressor.

Worked example:

```
Book:  ASK 100 @ 50
Incoming: LIMIT BUY 100 @ 52

Trade prints at 50, not 52 and not 51.
The buyer saves 2 ticks/unit; the seller receives exactly the price it quoted.
```

**Rationale:** the resting order is a firm, public commitment to trade at that price. Filling it at a better price than it advertised would be a windfall, and it would make the displayed book a lie — you could no longer compute the cost of sweeping N levels from the book alone. Filling the aggressor at its own worse limit would let the venue capture the spread, which is not the venue's to take. The resting price is the only choice that keeps the book's displayed depth an honest quote of execution cost.

### 4.3 The crossing condition

An incoming order continues to match while both hold:

- `remaining > 0`
- the opposite side has a best level whose price crosses:
  - Buy: `best_ask <= order.price`
  - Sell: `best_bid >= order.price`

Each iteration takes `fill = min(order.remaining, resting.remaining)` from the front of the best level's FIFO. The engine walks **multiple orders within a level, then multiple levels**, until the condition breaks.

### 4.4 Order type semantics

| Type | Price | Behavior |
|---|---|---|
| `Limit` + `GTC` | required | Match what crosses; rest the remainder indefinitely. |
| `Limit` + `IOC` | required | Match what crosses; cancel the remainder. Partial fills allowed. |
| `Limit` + `FOK` | required | **Pre-check** available crossing quantity. If `< qty`, do nothing and return `Cancelled` with zero fills. Otherwise fill completely. |
| `Market` | must be `PRICE_INVALID` | Equivalent to a limit at the extreme price with `IOC`. Walks the book until filled or the opposite side is exhausted; remainder cancelled. |

**There is no resting market order.** A market order that exhausts the book does not sit there waiting. Say this explicitly in an interview — it is a common confusion, and the reason is that a resting market order has no price, so it cannot be assigned a position in a price-ordered book.

**FOK is the only order type requiring a pre-scan.** It must not mutate the book before deciding. Implement as a `const` walk computing available quantity, then either a full match or an immediate return.

### 4.5 Determinism

Given an identical sequence of API calls, the engine produces a byte-identical sequence of trades and results. No wall-clock time, no randomness, no hash-iteration-order dependence anywhere in matching. `seq` comes from a monotonic counter, not a timer.

**Rationale:** determinism is what makes the fuzz test in §8.3 meaningful, and it is what lets Part 2 replay a flash crash to inspect it.

---

## 5. Edge cases — enumerated, with required behavior

Each of these is a named unit test.

### 5.1 Validation, before anything touches the book

| Condition | Result |
|---|---|
| `qty == 0` | `Rejected / ZeroQuantity` |
| `id` already live in the index | `Rejected / DuplicateOrderId` |
| `type == Limit && price == PRICE_INVALID` | `Rejected / InvalidPrice` |
| `type == Market && price != PRICE_INVALID` | `Rejected / InvalidPrice` |
| `type == Market && tif == GTC` | Treated as `IOC`. Not a reject — GTC is meaningless on a market order and silently coercing is friendlier than rejecting. Document it. |

A rejected order **never receives a `seq`** and never appears in the index.

### 5.2 Order crossing multiple price levels

```
Book:  ASK 50 @ 10,  ASK 30 @ 11,  ASK 100 @ 12
Incoming: LIMIT BUY 120 @ 11

Fills: 50 @ 10, 30 @ 11        (total 80)
Remainder: 40 rests as BID 40 @ 11
Resulting book: BID 40 @ 11 | ASK 100 @ 12
```

Note the remainder rests **at its own limit price (11)**, not at the level it stopped against. And note that the ask level at 11 was fully consumed and must be erased from the map — a level with zero orders must never persist.

### 5.3 Partial fill of the resting order

```
Book:  ASK 100 @ 50
Incoming: LIMIT BUY 30 @ 50

Trade: 30 @ 50
Resting order stays at the FRONT of the queue with remaining = 70.
Its seq is unchanged. It does NOT lose time priority.
```

**Rationale (interview answer):** time priority is earned at arrival and is not forfeited by being partially executed. Losing priority on a partial fill would punish the liquidity provider for the aggressor's choice of size and would create a bizarre incentive to quote in many small slices instead of one honest large order.

### 5.4 Cancel of a fully-filled order

The order is gone from the index. The engine returns `Rejected / UnknownOrder`.

**This is correct and it is what real venues do** — an in-flight cancel racing a fill produces a "cancel reject / too late to cancel," and the client learns the true state from the fill it already received. The engine's contract is: *the fill report is authoritative; a cancel reject after a fill is not an error condition for the client.*

Optionally distinguish `AlreadyComplete` from `UnknownOrder` by retaining a small ring buffer of recently-completed IDs. **v1 does not do this.** Note it in the README as a known simplification with a stated cost (memory proportional to retention window, and an arbitrary policy choice about window length).

### 5.5 Cancel of a partially-filled order

Removes only `remaining`. The already-executed quantity is untouched and the trades already reported stand. Returns `Cancelled` with the cancelled quantity reported.

### 5.6 Cancel of an unknown / already-cancelled ID

`Rejected / UnknownOrder`. Idempotent: cancelling twice yields one `Cancelled` then one `Rejected`. Must not throw, must not corrupt state.

### 5.7 Self-trade

**v1 allows self-trading.** The engine has no concept of an account, so it cannot detect it. Trades are logged normally.

State this deliberately in the README rather than leaving it unaddressed, because an interviewer will ask. The real-world answer: venues implement **self-trade prevention (STP)** — on a would-be self-match, either cancel the resting order (`cancel-resting`), cancel the incoming order (`cancel-incoming`), or cancel both (`cancel-both`). It exists mainly to prevent wash trades that create fake volume, and secondarily to stop a firm's two strategies from paying each other fees. Adding it requires an `account_id` on the order and a check inside the matching loop — cheap to add, but it is a policy layer, not a matching-engine concern, and v1 keeps the layers separate.

### 5.8 Market order into an empty book

Zero fills. Returns `Cancelled` with `filled_qty = 0`. Not a reject — the order was well-formed, there was simply no liquidity.

### 5.9 Market order that partially fills then exhausts the book

Fills what it can; remainder cancelled. Returns `Cancelled` with `filled_qty > 0`. The book on that side is now empty and both the levels and the map entries are erased.

### 5.10 Crossed / locked book

**Must be impossible.** After every operation, `best_bid < best_ask` strictly. A locked book (`best_bid == best_ask`) is also impossible in this engine, because any order that would lock instead matches.

If the invariant checker ever fires here, the bug is almost certainly an early loop exit — a `<` where a `<=` belongs in the crossing condition, or a level erased before its orders were drained.

### 5.11 Aggressive order exactly consuming a level

The level must be erased from the map, not left as an empty `Level`. An empty level that persists will be found by `begin()` and reported as the best price, producing a phantom quote.

### 5.12 Very large quantity sweeping the entire book

Must terminate. Loop guard: the condition is `remaining > 0 && opposite_side_has_crossing_level`, and every iteration strictly decreases either `remaining` or the number of resting orders. Assert no infinite loop under the fuzzer with a max-iteration counter.

### 5.13 Integer overflow

`Qty` is `uint64_t`. `price_ticks × qty` for notional can overflow for adversarial inputs. The engine does not compute notional; the caller does. Document that P&L accounting in Part 2 must use `__int128` or checked arithmetic.

---

## 6. Data structures

### 6.1 The three requirements

Any design must serve exactly three access patterns:

1. **Find the best price on a side** — every single match, so it must be O(1) amortized.
2. **FIFO within a price level** — push back, pop front, O(1).
3. **Cancel by order ID** — O(1) lookup, O(1) unlink.

Nothing else matters. Every design decision below traces to one of these three.

### 6.2 v1 design

```cpp
// One resting order, stored by value inside the level's list.
struct RestingOrder {
    OrderId id;
    Seq     seq;
    Qty     remaining;
};

struct Level {
    Qty                      total_qty;    // cached sum; maintained incrementally
    std::list<RestingOrder>  orders;       // FIFO: push_back on arrival, pop_front on fill
};

// Bids descend (best = highest), asks ascend (best = lowest).
// Both therefore have their best at begin().
std::map<Price, Level, std::greater<Price>> bids_;
std::map<Price, Level, std::less<Price>>    asks_;

struct Locator {
    Side                          side;
    Price                         price;
    std::list<RestingOrder>::iterator it;
};
std::unordered_map<OrderId, Locator> index_;
```

### 6.3 Why `std::list` for the level queue — the key design point

`std::list` is chosen over `std::vector` or `std::deque` for one reason: **iterator stability**. A `std::list` iterator remains valid across insertions anywhere and across erasures of *other* elements. That is precisely what makes the `OrderId → iterator` index in `index_` remain correct without ever being rebuilt.

With a `std::vector`, every `pop_front` (which is itself O(n)) shifts all remaining elements, invalidating every index into that level. The cancel index would have to be repaired on every fill — turning an O(1) cancel into O(n) maintenance on the *hot* path, which is far worse.

Be precise about this in an interview. The answer is **"iterator stability lets the ID index stay valid,"** not "hash map gives O(1)." The hash map is the easy half; iterator stability is why the two structures compose.

The cost is real and worth naming: `std::list` is a node-per-order allocation and a pointer chase per traversal step. It is the worst possible cache behavior for the exact operation the engine does most (walking a level front-to-back). §10 addresses this.

### 6.4 Why `std::map` (red-black tree) for price levels

- **Ordered.** `begin()` is the best price. Iterating in order is exactly what sweeping multiple levels requires.
- **Reference stability.** `std::map` nodes are stable; a `Level*` or `Level&` stays valid as long as that key is not erased. This means `Locator` could hold a `Level*` directly instead of a `Price` — see §10.1.
- **Sparse-safe.** A price key can be anywhere in `int64` range with no memory cost, which handles the negative-price and wide-range cases with no special logic.

Cost: O(log L) per level lookup and pointer-chasing through tree nodes, where L is the number of distinct occupied price levels. In practice L is small (tens to low hundreds), so the log factor is negligible; the cache misses are the real cost.

### 6.5 Alternatives considered, and why not

| Alternative | Why rejected for v1 |
|---|---|
| **Heap (priority_queue) per side** | Gives O(1) best price, but **cancel is O(n)** — there is no way to locate and remove an arbitrary element from a binary heap without a scan, and lazy deletion (marking cancelled and skipping on pop) makes the heap grow without bound under a cancel-heavy flow. Real books are >90% cancels. This is the single most common wrong answer to "what data structure for an order book," and knowing *why* it is wrong is the point. |
| **Sorted `std::vector` of levels** | Cache-friendly and fast to iterate, but insertion of a new price level in the middle is O(L) memmove, and it invalidates every pointer into it. Viable if levels are pre-allocated — which is exactly what the array book in §10.2 does. |
| **Skip list** | Comparable complexity to a tree, worse constants in practice, and much more code to get right. No advantage without concurrency. |
| **Single `unordered_map<Price, Level>` + tracked best** | O(1) level access, but finding the *new* best after the current best is consumed requires a full scan of the map. Fine only if paired with a separate ordered structure — at which point you have the tree back. |

### 6.6 Cached top of book

```cpp
std::optional<Price> best_bid_, best_ask_;
```

Maintained incrementally on every insert and erase, so the quote-read path never touches the tree. Part 2 reads top-of-book every round for every agent; that must not cost a tree descent.

**Invariant:** the cache must equal `bids_.begin()->first` / `asks_.begin()->first`, or be empty when the side is empty. The checker in §7 verifies this. Stale-cache bugs are subtle and this assertion is what will catch them.

---

## 7. Invariants

Checked by `bool validate() const` after **every** mutating operation in debug builds, and by the fuzzer in release.

1. **No crossed book:** if both sides are non-empty, `best_bid < best_ask` strictly.
2. **No empty levels:** every `Level` in either map has `!orders.empty()`.
3. **Level total is exact:** for every level, `total_qty == Σ orders[i].remaining`.
4. **No zero-remaining resting orders:** every resting order has `remaining > 0`.
5. **Index completeness:** `index_.size() == Σ (orders in all levels, both sides)`.
6. **Index correctness:** for every `(id, loc)` in `index_`, `loc.it->id == id`, and the order is genuinely in the level at `loc.price` on `loc.side`.
7. **FIFO ordering:** within every level, `seq` is strictly increasing front to back.
8. **Cache correctness:** `best_bid_`/`best_ask_` match the maps' `begin()`, or are empty iff the side is empty.
9. **Sequence monotonicity:** every assigned `seq` is strictly greater than the previous.

Invariants 5 and 6 are the ones that catch the class of bug that actually costs a weekend: forgetting to erase from `index_` when an order is fully filled inside the match loop.

---

## 8. Test plan

### 8.1 Unit tests (table-driven, one per rule above)

**Basic matching**
1. Single order rests, book reflects it
2. Exact cross, single trade, both sides empty after
3. Aggressor larger than resting → partial, remainder rests
4. Aggressor smaller than resting → resting keeps priority (§5.3)
5. Fill price is the resting price, not the aggressor's (§4.2)
6. Multi-level sweep with remainder resting at its own limit (§5.2)
7. Multi-order sweep within one level, FIFO order verified by trade sequence

**Priority**
8. Two orders at the same price fill in arrival order
9. Better price fills first regardless of arrival order
10. Partial fill does not reorder the queue

**Cancels**
11. Cancel a resting order → gone from book and index
12. Cancel a partially filled order → only remainder removed (§5.5)
13. Cancel a fully filled order → `UnknownOrder` (§5.4)
14. Cancel an unknown ID → `UnknownOrder`
15. Double cancel → `Cancelled` then `Rejected`
16. Cancel the last order at a level → level erased, best price updates

**Order types**
17. Market buy sweeps multiple levels
18. Market order into empty book → `Cancelled`, zero fills (§5.8)
19. Market order partially fills then exhausts book (§5.9)
20. IOC partially fills, remainder cancelled, nothing rests
21. FOK with sufficient liquidity → full fill
22. FOK with insufficient liquidity → zero fills, **book completely unmodified**

**Validation**
23. Zero quantity → `ZeroQuantity`
24. Duplicate live order ID → `DuplicateOrderId`
25. Limit with no price / market with a price → `InvalidPrice`
26. Rejected order does not consume a `seq`

**Edge**
27. Negative prices match correctly
28. Order sweeping the entire book terminates with correct state
29. Self-trade executes and is logged (§5.7)
30. Empty book: all queries return sensible empties, nothing throws

### 8.2 Property tests

- Total quantity is conserved: `Σ submitted = Σ traded×2 + Σ resting + Σ cancelled`
- No trade ever prints at a price worse than the aggressor's limit
- Every trade price lies within `[best_bid, best_ask]` as of immediately before the aggressor arrived

### 8.3 Fuzz / invariant harness

Random op stream, 1M operations, seeded and reproducible:

- 60% new limit orders, price drawn from a distribution concentrated near the touch
- 25% cancels of a randomly chosen live order ID (and 5% of that, a dead ID)
- 10% aggressive crossers
- 5% market orders

Run `validate()` after every single op. Assert every invariant in §7. Log the seed on failure and provide a shrink mode that replays a prefix.

**This is the highest-value test in the project.** It will find two bugs that no hand-written test would. Budget the time.

---

## 9. Benchmark specification

The methodology matters more than the number. A benchmark that measures the RNG or only non-crossing inserts is worthless, and an interviewer will find that out in one question.

### 9.1 Rules

1. **Pre-generate the entire order stream into a `std::vector` before timing starts.** The timed loop does nothing but call `submit`/`cancel`.
2. **Realistic mix**, matching §8.3 above. A benchmark of pure inserts at unique prices is a benchmark of `std::map::emplace`, not of a matching engine.
3. **Warm up** with ≥500k operations before recording, so the book has realistic depth (target ~50–200 levels, ~10k live orders) and the allocator has stopped growing.
4. **Record per-op latency into a pre-allocated array.** Never allocate, never format, never log inside the timed loop.
5. **Steady state:** the stream must be balanced so the book neither empties nor grows unboundedly over the run.
6. Report **p50, p90, p99, p99.9, p99.99, and max.** Report the max honestly.
7. Report throughput separately (total ops / total wall time), measured over the same run.

### 9.2 Timing mechanism

`rdtscp` with a measured TSC frequency, or `std::chrono::steady_clock` if the overhead is characterized. Measure and subtract the timer's own overhead — at sub-100ns latencies, `clock_gettime` is a meaningful fraction of the measurement. Report the timer overhead in the README.

### 9.3 Environment

Pin the thread (`taskset` / `pthread_setaffinity_np`), disable turbo and frequency scaling if possible, note whether the build is `-O2`/`-O3`, note CPU model and compiler version. Run 5 times, report the median run and the spread.

### 9.4 Targets

These are order-of-magnitude sanity checks for a single-threaded tree-based book, not promises:

| Metric | Target |
|---|---|
| Throughput | 1–5M ops/sec |
| p50 latency | < 500 ns |
| p99 latency | < 2 μs |
| p99.9 latency | < 10 μs |

**Then explain the tail.** If p99.9 is 40× p50, the cause is almost certainly allocation — a new `std::list` node, or a new `std::map` node on first touch of a price level. Say that, and then show the fix in §10. A candidate who reports a tail and correctly attributes it is considerably more impressive than one who reports only a headline throughput number.

---

## 10. Known limitations and the v2 path

Implement v1 first. Ship it. Then, if time allows, implement v2 **behind the identical public interface** and benchmark both — a chart of tree-book vs array-book latency distributions is the single most compelling artifact this project can produce.

### 10.1 Cheap wins on v1

- Store `Level*` in `Locator` instead of `Price`, eliminating the O(log L) map lookup on cancel. Safe because `std::map` node references are stable. Keep the `Price` too, for erasing the level when it empties.
- Custom pool allocator for `std::list` nodes (`std::list<T, PoolAlloc<T>>`), removing the per-order malloc. This alone should collapse the tail.
- `reserve()` the `unordered_map` index to the expected live-order count to avoid rehashing mid-run.

### 10.2 The v2 array book

The real design used in production engines:

- **Flat array of levels indexed by tick offset** from a reference price. Prices near the touch are dense — a book spans maybe a few hundred ticks — so the tree's ordering machinery is pure overhead. Level lookup becomes one array index and one cache line.
- **Bitmask or per-side occupancy summary** to find the best occupied level: a hierarchical bitmap plus `__builtin_ctzll` locates the best price in a couple of instructions.
- **Intrusive doubly-linked list** for the level FIFO — `prev`/`next` pointers live inside the order struct, which is itself in a **slab of pre-allocated orders**. Zero allocation in steady state, and cancel is a two-pointer unlink with no indirection.
- **Order ID → slab index** via an open-addressed table, not `std::unordered_map` (which is a node-per-element chained map by standard mandate, so every lookup is a pointer chase).
- Handle prices outside the array window by re-basing, which is rare and can be slow.

Expected effect: p50 down several-fold, and the tail down by an order of magnitude because allocation leaves the hot path entirely.

### 10.3 Other acknowledged simplifications

- Single-threaded. Real engines are single-threaded *by design* on the matching core (determinism and no lock contention), with I/O and risk on other threads feeding a queue. Note this — it reframes "single-threaded" from a limitation into a design choice, which it genuinely is.
- No sequenced output feed / gap recovery.
- No self-trade prevention (§5.7).
- No `AlreadyComplete` distinction on cancel (§5.4).

---

## 11. Public API

```cpp
class OrderBook {
public:
    // Mutations
    SubmitResult submit(const NewOrder& o);
    SubmitResult cancel(OrderId id);

    // Queries — all O(1), all const
    std::optional<Price> best_bid() const noexcept;
    std::optional<Price> best_ask() const noexcept;
    std::optional<Price> spread()   const noexcept;   // ticks; empty if either side empty
    Qty qty_at(Side, Price)         const noexcept;
    std::size_t live_order_count()  const noexcept;

    // Market data snapshot for the agents in Part 2
    struct LevelView { Price price; Qty qty; std::uint32_t order_count; };
    std::vector<LevelView> depth(Side, std::size_t max_levels) const;

    // Debug
    bool validate() const;   // §7; returns false and logs the first violated invariant
    void clear();

private:
    // §6.2
};
```

`submit` and `cancel` are `noexcept`-in-spirit: errors are returned as `Status`/`RejectReason`, never thrown. Exceptions on a matching hot path are a non-starter.

### 11.1 Binding to Python (Part 2 seam)

pybind11, exposing `submit`, `cancel`, `depth`, and top-of-book. Copy `trades` into an owned Python list at the boundary since the internal `span` is invalidated on the next call.

The alternative — a line protocol over a socket — is more faithful to a real venue but costs hours that are better spent on agents. The binding is the right call for this project, and saying *why* it was the right call is itself a reasonable interview answer about scoping.

---

## 12. Milestones / definition of done

| # | Deliverable | Done when |
|---|---|---|
| 0 | This spec | Committed before any engine code |
| 1 | Types + book skeleton + `validate()` | Compiles, empty-book queries pass |
| 2 | Insert + cancel, no matching | Tests 1, 11–16, 30 pass |
| 3 | Matching loop | Tests 1–10, 17–22, 27–29 pass |
| 4 | Validation layer | Tests 23–26 pass |
| 5 | Fuzz harness | 1M ops, zero invariant violations, seed logged |
| 6 | Benchmark | Percentile table in the README, tail explained |
| 7 | pybind11 binding | Python round-trips an order and reads depth |
| 8 | *(stretch)* v2 array book | Same tests pass; comparison chart in README |

Part 1 is complete and defensible at milestone 6. Everything after is upside.

---

## Appendix A — Interview questions this spec answers

Rehearse against the spec, not against memory.

- Why price-time priority? When would you use pro-rata instead? → §4.1
- What happens on a partial fill — does the resting order lose priority? → §5.3
- At what price does a crossing trade print, and why? → §4.2
- Why integers for price? → §2.2
- Why a linked list inside each price level, and not a vector? → §6.3
- Why not a heap? → §6.5
- How do you cancel in O(1)? → §6.3, §6.2
- What happens when a cancel arrives for an order that just filled? → §5.4
- Can the book ever be crossed? How do you know? → §5.10, §7
- What's the difference between a market order and an IOC limit at the extreme price? → §4.4 (answer: nothing, in this engine, by construction)
- How would you make this faster? → §10.2
- How would you test it? → §8.3
- Why is your p99.9 so much worse than your p50? → §9.4
- Why single-threaded? → §10.3
