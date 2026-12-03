// order_book.cpp — matching (§4), cancels (§5), and the invariant checker (§7).

#include "lob/order_book.hpp"

#include <algorithm>
#include <string>

namespace lob {

OrderBook::OrderBook() {
    trade_buf_.reserve(kTradeBufReserve);
    index_.reserve(kIndexReserve);
}

// ---------------------------------------------------------------------------
// §4 Matching
//
// ONE loop, re-reading the best level on every iteration. That is deliberate.
//
// The tempting structure is an outer loop over levels and an inner loop over
// orders within a level, caching `Level* lvl = book.best_level()` in the outer.
// It is wrong: erasing the last order in a level erases the level from the map
// (§5.11), which destroys the Level and leaves the cached pointer dangling. The
// inner loop's next `lvl->orders.empty()` is then UB, and in a release build it
// usually "works" until it silently doesn't.
//
// Re-fetching costs an optional check and a begin() per fill, which is nothing
// against the trade push. Buying obvious correctness for that is a good trade.
// ---------------------------------------------------------------------------

template <class PassiveSide>
void OrderBook::match(PassiveSide& book, const NewOrder& o, Price limit, Qty& remaining) {
    while (remaining > 0) {
        const std::optional<Price> best = book.best();
        if (!best || !crosses(o.side, limit, *best)) break;

        const Price px = *best;
        detail::Level* lvl = book.best_level();
        assert(lvl && !lvl->orders.empty() && "invariant 2: no empty levels");

        // Front of the FIFO == best time priority at this price (§4.1).
        const detail::LevelIter it = lvl->orders.begin();
        const Qty fill = std::min(remaining, it->remaining);

        trade_buf_.push_back(Trade{
            .seq            = next_seq(),
            .price          = px,  // §4.2 the RESTING price, always
            .qty            = fill,
            .aggressor_id   = o.id,
            .resting_id     = it->id,
            .aggressor_side = o.side,
        });

        remaining -= fill;

        if (fill == it->remaining) {
            // Full fill of the resting order. Erasing from index_ here is the
            // single most important line in this file: miss it and invariants 5
            // and 6 break, and a later cancel unlinks through a dangling
            // iterator. The fuzzer (§8.3) catches this within a few thousand ops.
            index_.erase(it->id);
            book.erase(px, it);  // may erase the level; `lvl` is dead after this
        } else {
            // §5.3 Partial fill: shrink in place. The order keeps its position
            // and its seq — time priority is earned at arrival and is not
            // forfeited because the aggressor happened to be small.
            book.reduce(px, it, fill);
        }
    }
}

// §4.4 FOK must decide before touching the book, so this walk is const.
// Early-exits once `need` is covered, which also means the running total can
// never overflow no matter how adversarial the book is.
bool OrderBook::has_liquidity_for(Side aggressor_side, Price limit, Qty need) const noexcept {
    Qty total = 0;
    if (aggressor_side == Side::Buy) {
        for (const auto& [px, lvl] : asks_.levels()) {
            if (!crosses(Side::Buy, limit, px)) break;  // levels are in price order
            total += lvl.total_qty;
            if (total >= need) return true;
        }
    } else {
        for (const auto& [px, lvl] : bids_.levels()) {
            if (!crosses(Side::Sell, limit, px)) break;
            total += lvl.total_qty;
            if (total >= need) return true;
        }
    }
    return total >= need;
}

void OrderBook::rest(const NewOrder& o, Seq s, Price price, Qty remaining) {
    const RestingOrder ro{.id = o.id, .seq = s, .remaining = remaining};
    const detail::LevelIter it = (o.side == Side::Buy) ? bids_.push_back(price, ro)
                                                       : asks_.push_back(price, ro);
    index_.emplace(o.id, Locator{o.side, price, it});
}

// ---------------------------------------------------------------------------
// §11 submit
// ---------------------------------------------------------------------------

SubmitResult OrderBook::submit(const NewOrder& o) {
    trade_buf_.clear();

    // §5.1 Validation first — a rejected order never touches the book and never
    // consumes a Seq (test 26).
    if (const RejectReason r = validate_new_order(o); r != RejectReason::None)
        return SubmitResult::reject(o.id, r);
    if (index_.find(o.id) != index_.end())
        return SubmitResult::reject(o.id, RejectReason::DuplicateOrderId);

    const Price       limit = effective_limit(o);   // market -> PRICE_MAX / PRICE_MIN
    const TimeInForce tif   = effective_tif(o);     // market GTC -> IOC

    // Accepted. Seq is assigned here, at arrival, so it reflects arrival order
    // rather than fill order — that is what makes it a valid time-priority key.
    const Seq s = next_seq();

    // §4.4 FOK: all-or-nothing, and on failure the book must be bit-identical
    // to what it was before the call.
    if (tif == TimeInForce::FOK && !has_liquidity_for(o.side, limit, o.qty)) {
        return SubmitResult{.status        = Status::Cancelled,
                            .reason        = RejectReason::None,
                            .id            = o.id,
                            .filled_qty    = 0,
                            .remaining_qty = o.qty};
    }

    Qty remaining = o.qty;
    if (o.side == Side::Buy) match(asks_, o, limit, remaining);
    else                     match(bids_, o, limit, remaining);

    SubmitResult res;
    res.id            = o.id;
    res.filled_qty    = o.qty - remaining;
    res.remaining_qty = remaining;

    if (res.filled_qty > 0) {
        // __int128 because price * qty overflows int64 for large books (§5.13).
        __int128 notional = 0;
        for (const Trade& t : trade_buf_)
            notional += static_cast<__int128>(t.price) * static_cast<__int128>(t.qty);
        res.avg_fill_price = static_cast<Price>(notional / static_cast<__int128>(res.filled_qty));
    }

    if (remaining == 0) {
        res.status = Status::FilledComplete;
    } else if (tif == TimeInForce::GTC) {
        // §5.2 The remainder rests at ITS OWN limit price, not at the level it
        // stopped against. Market orders never reach here (their tif is IOC).
        rest(o, s, o.price, remaining);
        res.status = Status::Accepted;
    } else {
        res.status = Status::Cancelled;  // IOC / market remainder killed (§5.8, §5.9)
    }

    res.trades = std::span<const Trade>(trade_buf_);
    return res;
}

// ---------------------------------------------------------------------------
// §5.4–5.6 cancel
// ---------------------------------------------------------------------------

SubmitResult OrderBook::cancel(OrderId id) {
    trade_buf_.clear();

    const auto it = index_.find(id);
    if (it == index_.end()) {
        // Covers three cases the engine cannot distinguish, by design: never
        // seen, already cancelled, and fully filled (§5.4). Real venues behave
        // the same way — an in-flight cancel racing a fill gets a cancel-reject,
        // and the client learns the truth from the fill it already has.
        return SubmitResult::reject(id, RejectReason::UnknownOrder);
    }

    // Copy: erasing from index_ invalidates the reference into it.
    const Locator loc = it->second;
    const Qty removed = loc.it->remaining;  // §5.5 only the unfilled part remains

    if (loc.side == Side::Buy) bids_.erase(loc.price, loc.it);
    else                       asks_.erase(loc.price, loc.it);
    index_.erase(it);

    SubmitResult res;
    res.status        = Status::Cancelled;
    res.id            = id;
    res.remaining_qty = removed;
    res.trades        = std::span<const Trade>(trade_buf_);  // empty
    return res;
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------

Qty OrderBook::qty_at(Side side, Price price) const noexcept {
    const detail::Level* lvl = (side == Side::Buy) ? bids_.find(price) : asks_.find(price);
    return lvl ? lvl->total_qty : 0;
}

std::vector<LevelView> OrderBook::depth(Side side, std::size_t max_levels) const {
    std::vector<LevelView> out;
    out.reserve(max_levels);
    auto take = [&](const auto& sidebook) {
        for (const auto& [px, lvl] : sidebook.levels()) {
            if (out.size() == max_levels) break;
            out.push_back(LevelView{px, lvl.total_qty,
                                    static_cast<std::uint32_t>(lvl.orders.size())});
        }
    };
    // Both sides iterate forward from best — that is the whole point of the
    // comparator convention in BookSide (§6.4).
    if (side == Side::Buy) take(bids_);
    else                   take(asks_);
    return out;
}

void OrderBook::clear() noexcept {
    bids_.clear();
    asks_.clear();
    index_.clear();
    trade_buf_.clear();
    seq_ = 0;
}

// ---------------------------------------------------------------------------
// §7 Invariants
//
// Called after every mutation in debug builds and after every op by the fuzzer.
// O(live orders), so never inside a benchmarked loop.
//
// Invariants 5 and 6 are the ones that earn their keep: they catch a missing
// index_.erase() in the match loop, which is the bug that otherwise costs a
// weekend because it corrupts state now and crashes several thousand ops later.
// ---------------------------------------------------------------------------

bool OrderBook::validate(std::string* err) const {
    auto fail = [&](const std::string& m) {
        if (err) *err = m;
        return false;
    };

    std::size_t counted = 0;
    Seq         max_seq = 0;
    bool        ok      = true;
    std::string msg;

    // Generic over both map types (C++20 templated lambda).
    auto check_side = [&](const auto& sidebook, Side side) {
        for (const auto& [px, lvl] : sidebook.levels()) {
            // Invariant 2
            if (lvl.orders.empty()) {
                ok = true, msg = "invariant 2: empty level at price " + std::to_string(px);
                ok = false;
                return;
            }

            Qty sum       = 0;
            Seq prev_seq  = 0;
            bool first    = true;
            for (const RestingOrder& ord : lvl.orders) {
                // Invariant 4
                if (ord.remaining == 0) {
                    msg = "invariant 4: zero-remaining resting order " + std::to_string(ord.id);
                    ok = false;
                    return;
                }
                // Invariant 7 — FIFO order is strictly increasing by arrival seq
                if (!first && ord.seq <= prev_seq) {
                    msg = "invariant 7: seq out of order at price " + std::to_string(px) +
                          " (order " + std::to_string(ord.id) + ")";
                    ok = false;
                    return;
                }
                first    = false;
                prev_seq = ord.seq;
                max_seq  = std::max(max_seq, ord.seq);
                sum     += ord.remaining;

                // Invariant 6 — the index points at THIS order, on this side,
                // at this price.
                const auto idx = index_.find(ord.id);
                if (idx == index_.end()) {
                    msg = "invariant 6: order " + std::to_string(ord.id) + " missing from index";
                    ok = false;
                    return;
                }
                const Locator& loc = idx->second;
                if (loc.side != side || loc.price != px || &(*loc.it) != &ord) {
                    msg = "invariant 6: index mismatch for order " + std::to_string(ord.id);
                    ok = false;
                    return;
                }
                ++counted;
            }

            // Invariant 3
            if (sum != lvl.total_qty) {
                msg = "invariant 3: level " + std::to_string(px) + " total_qty=" +
                      std::to_string(lvl.total_qty) + " but sum=" + std::to_string(sum);
                ok = false;
                return;
            }
        }

        // Invariant 8 — the cached best matches the tree.
        const auto cached = sidebook.best();
        if (sidebook.levels().empty()) {
            if (cached) { msg = "invariant 8: best cached on an empty side"; ok = false; }
        } else if (!cached || *cached != sidebook.levels().begin()->first) {
            msg = "invariant 8: stale best cache";
            ok = false;
        }
    };

    check_side(bids_, Side::Buy);
    if (!ok) return fail(msg);
    check_side(asks_, Side::Sell);
    if (!ok) return fail(msg);

    // Invariant 5 — no orphans in the index (an order erased from a level but
    // left in the index would not be reached by the walk above).
    if (counted != index_.size())
        return fail("invariant 5: index size " + std::to_string(index_.size()) +
                    " != live orders " + std::to_string(counted));

    // Invariant 1 — the book is never crossed, and never even locked: anything
    // that would lock instead matched (§5.10).
    if (bids_.best() && asks_.best() && *bids_.best() >= *asks_.best())
        return fail("invariant 1: crossed book, bid " + std::to_string(*bids_.best()) +
                    " >= ask " + std::to_string(*asks_.best()));

    // Invariant 9
    if (max_seq > seq_)
        return fail("invariant 9: resting seq " + std::to_string(max_seq) +
                    " exceeds counter " + std::to_string(seq_));

    return true;
}

}  // namespace lob
