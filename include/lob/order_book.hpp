// order_book.hpp — the book itself.
//
// Implements SPEC.md §6 (data structures) and declares §11 (public API).
// Invariant checking is §7; matching is §4 and lives in order_book.cpp.
//
// Single-threaded by design (§10.3): no locks, no atomics, no shared state.

#pragma once

#include <cassert>
#include <cstddef>
#include <functional>
#include <list>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "lob/types.hpp"

namespace lob {
namespace detail {

// ---------------------------------------------------------------------------
// §6.2 A single price level: a FIFO of resting orders plus a cached total.
//
// std::list, not vector/deque, for ONE reason: ITERATOR STABILITY (§6.3).
// A list iterator survives insertion anywhere and erasure of other elements,
// which is exactly what lets OrderBook::index_ hold iterators and never be
// rebuilt. With a vector, every pop_front shifts the tail and invalidates every
// stored position — turning an O(1) cancel into O(n) index repair on the hot
// path, which is strictly worse than the problem it solves.
//
// The cost is a node allocation per order and a pointer chase per step, which
// is the tail-latency story in §9.4. §10.1 fixes it with a pool allocator
// without changing a line of logic here.
// ---------------------------------------------------------------------------

struct Level {
    Qty                     total_qty = 0;  // == sum of orders[i].remaining (invariant 3)
    std::list<RestingOrder> orders;         // front == best time priority
};

using LevelIter = std::list<RestingOrder>::iterator;

// ---------------------------------------------------------------------------
// One side of the book.
//
// Templated on the comparator so that Compare{}(a, b) means "a is a BETTER
// price than b" on both sides uniformly: std::greater for bids (higher is
// better), std::less for asks (lower is better). That single choice means the
// best price is always at levels_.begin(), sweeping multiple levels is a
// forward iteration on both sides, and the best-price maintenance below needs
// no side-specific branch.
//
// §6.5 Why a tree and not a heap: a heap gives O(1) best but cancel is O(n),
// because there is no way to locate an arbitrary element without a scan. Real
// order flow is >90% cancels. Lazy deletion doesn't save it — the heap then
// grows without bound. This is the most common wrong answer to "what structure
// for an order book," and knowing why is the point.
// ---------------------------------------------------------------------------

template <class Compare>
class BookSide {
  public:
    using Map = std::map<Price, Level, Compare>;

    [[nodiscard]] bool empty() const noexcept { return levels_.empty(); }

    // §6.6 Cached top of book. O(1), never touches the tree — Part 2 reads this
    // for every agent every round and must not pay a tree descent for it.
    [[nodiscard]] std::optional<Price> best() const noexcept { return best_; }

    [[nodiscard]] std::size_t order_count() const noexcept { return order_count_; }
    [[nodiscard]] std::size_t level_count() const noexcept { return levels_.size(); }

    [[nodiscard]] const Map& levels() const noexcept { return levels_; }

    [[nodiscard]] Level* best_level() noexcept {
        return levels_.empty() ? nullptr : &levels_.begin()->second;
    }

    [[nodiscard]] const Level* find(Price p) const noexcept {
        auto it = levels_.find(p);
        return it == levels_.end() ? nullptr : &it->second;
    }

    // Append to the back of the level's FIFO. Returns the stable iterator that
    // OrderBook::index_ will hold for O(1) cancel.
    LevelIter push_back(Price price, const RestingOrder& o) {
        Level& lvl = levels_[price];  // creates the level if absent
        lvl.total_qty += o.remaining;
        lvl.orders.push_back(o);
        ++order_count_;
        // New level is the best iff it beats the incumbent under Compare.
        if (!best_ || Compare{}(price, *best_)) best_ = price;
        return std::prev(lvl.orders.end());
    }

    // Partial fill of a resting order: shrink it in place. It keeps its
    // position and its seq — §5.3, time priority is not forfeited by being
    // partially executed.
    void reduce(Price price, LevelIter it, Qty by) noexcept {
        auto lit = levels_.find(price);
        assert(lit != levels_.end() && "reduce on a missing level");
        assert(by < it->remaining && "use erase() for a full fill");
        lit->second.total_qty -= by;
        it->remaining -= by;
    }

    // Remove an order entirely (full fill or cancel). Erases the level if it
    // empties — §5.11, an empty level left in the map becomes a phantom quote
    // at the top of the book.
    void erase(Price price, LevelIter it) {
        auto lit = levels_.find(price);
        assert(lit != levels_.end() && "erase on a missing level");
        Level& lvl = lit->second;
        assert(lvl.total_qty >= it->remaining);
        lvl.total_qty -= it->remaining;
        lvl.orders.erase(it);
        --order_count_;
        if (lvl.orders.empty()) {
            const bool was_best = best_ && *best_ == price;
            levels_.erase(lit);
            if (was_best) refresh_best();
        }
    }

    void clear() noexcept {
        levels_.clear();
        best_.reset();
        order_count_ = 0;
    }

  private:
    void refresh_best() noexcept {
        if (levels_.empty()) best_.reset();
        else                 best_ = levels_.begin()->first;
    }

    Map                  levels_;
    std::optional<Price> best_;          // invariant 8: == levels_.begin()->first
    std::size_t          order_count_ = 0;
};

using BidSide = BookSide<std::greater<Price>>;  // best bid = highest
using AskSide = BookSide<std::less<Price>>;     // best ask = lowest

}  // namespace detail

// ---------------------------------------------------------------------------
// §11 Public API
// ---------------------------------------------------------------------------

class OrderBook {
  public:
    OrderBook();

    // Non-copyable: index_ holds iterators into the levels' lists, so a
    // memberwise copy would leave the copy's index pointing into the original's
    // nodes. A correct copy would have to rebuild the index; nothing in this
    // project needs one, so it is deleted rather than written and left untested.
    OrderBook(const OrderBook&)            = delete;
    OrderBook& operator=(const OrderBook&) = delete;
    OrderBook(OrderBook&&)                 = delete;
    OrderBook& operator=(OrderBook&&)      = delete;

    // --- Mutations ---------------------------------------------------------
    //
    // Neither throws. Errors are returned as Status/RejectReason (§2.5):
    // exceptions on a matching hot path are a non-starter.
    //
    // The returned SubmitResult::trades is a view into trade_buf_ and is
    // INVALIDATED by the next call to either method.

    SubmitResult submit(const NewOrder& o);
    SubmitResult cancel(OrderId id);

    // --- Queries: all O(1) except depth() ----------------------------------

    [[nodiscard]] std::optional<Price> best_bid() const noexcept { return bids_.best(); }
    [[nodiscard]] std::optional<Price> best_ask() const noexcept { return asks_.best(); }

    // Empty if either side is empty. Guaranteed > 0 when present (invariant 1).
    [[nodiscard]] std::optional<Price> spread() const noexcept {
        if (!bids_.best() || !asks_.best()) return std::nullopt;
        return *asks_.best() - *bids_.best();
    }

    [[nodiscard]] Qty         qty_at(Side, Price) const noexcept;
    [[nodiscard]] std::size_t live_order_count() const noexcept { return index_.size(); }
    [[nodiscard]] Seq         last_seq() const noexcept { return seq_; }

    // Snapshot for the Part 2 agents. Allocates — not a hot path, and the
    // pybind11 boundary is going to copy anyway (§11.1).
    [[nodiscard]] std::vector<LevelView> depth(Side, std::size_t max_levels) const;

    // --- Debug -------------------------------------------------------------

    // §7 All nine invariants. Called after every mutation in debug builds and
    // after every op by the fuzzer (§8.3). On failure, writes the first
    // violation to *err if non-null. O(orders), so never call it in a
    // benchmarked loop.
    [[nodiscard]] bool validate(std::string* err = nullptr) const;

    void clear() noexcept;

  private:
    // §6.2 Where a live order lives. One hash lookup gives the side and price;
    // the iterator then unlinks in O(1) without a scan.
    //
    // §10.1 storing Level* here as well would drop the O(log L) map lookup in
    // BookSide::erase/reduce, and it is safe because std::map node references
    // are stable. Deliberately not done in v1 — measure first, then apply it and
    // show the delta.
    struct Locator {
        Side              side  = Side::Buy;
        Price             price = PRICE_INVALID;
        detail::LevelIter it{};
    };

    // Matching (§4), defined in order_book.cpp.
    //
    // Only the passive side is a parameter: matching consumes the opposite book
    // and never reads or writes the aggressor's own side. What is left over
    // after the sweep goes to rest() (or is cancelled), so threading the
    // aggressor's side through here would be an unused argument.
    template <class PassiveSide>
    void match(PassiveSide& book, const NewOrder& o, Price limit, Qty& remaining);

    // §4.4 FOK must decide before mutating anything, so this walk is const.
    //
    // Answers the yes/no question directly instead of returning a total: the
    // walk stops as soon as `need` is covered, which both skips the rest of the
    // book and keeps the running sum from ever exceeding one order's worth of
    // headroom — no overflow to reason about.
    [[nodiscard]] bool has_liquidity_for(Side, Price limit, Qty need) const noexcept;

    // `s` is the arrival seq already assigned by submit() — the order keeps the
    // number it got on arrival, not one taken at rest time (§5.1, §5.3).
    void rest(const NewOrder& o, Seq s, Price price, Qty remaining);

    detail::BidSide bids_;
    detail::AskSide asks_;

    // Only LIVE orders appear here. A fully filled or cancelled order is erased
    // immediately and the engine keeps no history — which is precisely why a
    // cancel-after-fill is indistinguishable from a cancel of a never-seen ID
    // and returns UnknownOrder (§5.4).
    std::unordered_map<OrderId, Locator> index_;

    Seq seq_ = 0;  // strictly monotonic; a REJECTED order never consumes one (§5.1)

    // The only place seq_ advances. Called once validation has passed, so the
    // rejected path above it cannot burn a number.
    [[nodiscard]] Seq next_seq() noexcept { return ++seq_; }

    // Reused across calls so submit() allocates nothing in steady state.
    std::vector<Trade> trade_buf_;

    static constexpr std::size_t kTradeBufReserve = 256;
    static constexpr std::size_t kIndexReserve    = 1 << 16;
};

}  // namespace lob
