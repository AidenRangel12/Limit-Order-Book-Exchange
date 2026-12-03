// generator.hpp — realistic order-flow generation for the fuzzer (§8.3) and the
// benchmark (§9.1).
//
// Shared by both binaries on purpose: the fuzzer and the benchmark must hammer
// the engine with the SAME flow, or the benchmark measures a code path the
// fuzzer never validated.
//
// THE KEY IDEA: generation runs against a scratch OrderBook so it can see the
// live touch and pick valid cancel IDs. The recorded ops are then replayed
// against a FRESH book in the timed loop, which does nothing but call
// submit()/cancel(). Because the engine is deterministic (§4.5), the replay
// reproduces the generation run's state evolution exactly — same books, same
// trades, same everything.

#pragma once

#include <algorithm>
#include <cstdint>
#include <random>
#include <vector>

#include "lob/order_book.hpp"

namespace lob::gen {

struct Op {
    enum class Kind : std::uint8_t { Submit, Cancel };
    Kind     kind  = Kind::Submit;
    NewOrder order{};                 // valid iff kind == Submit
    OrderId  cancel_id = 0;           // valid iff kind == Cancel
};

struct Params {
    std::size_t n_ops       = 1'000'000;
    std::size_t target_live = 10'000;  // §9.1 wants a book that doesn't fit in L1
    Price       ref_price   = 10'000;  // only used to bootstrap an empty book
    int         seed_spread = 2;

    // Geometric offset from the touch. mean = (1-p)/p ticks.
    // 0.12 -> ~7 ticks, which lands around 60-120 occupied levels in practice.
    // Raise it for a tighter, deeper book; lower it for a wider, thinner one.
    double geom_p = 0.12;

    double p_cross      = 0.10;  // fraction placed THROUGH the touch
    double base_cancel  = 0.25;  // cancel rate at exactly target depth
    double p_ioc        = 0.04;  // of crossing orders
    double p_fok        = 0.01;
    double p_market     = 0.03;
    Qty    max_qty      = 100;
    std::uint64_t seed  = 1;
};

struct Stats {
    std::size_t submits = 0, cancels = 0;
    std::size_t peak_live = 0, peak_levels = 0;
    std::size_t final_live = 0, final_levels = 0;
};

// ---------------------------------------------------------------------------
// Generate a replayable op stream.
//
// `out_stats` describes the book the stream PRODUCES — check it before trusting
// a benchmark. If peak_live is 300 rather than 10'000, the numbers are
// measuring an L1-resident book and mean very little.
// ---------------------------------------------------------------------------

inline std::vector<Op> generate(const Params& p, Stats* out_stats = nullptr) {
    std::mt19937_64                        rng(p.seed);
    std::geometric_distribution<int>       offset(p.geom_p);
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    std::uniform_int_distribution<Qty>     qty_dist(1, p.max_qty);

    OrderBook            scratch;
    std::vector<Op>      ops;
    std::vector<OrderId> pool;  // cancel candidates; pruned lazily (see below)
    ops.reserve(p.n_ops);
    pool.reserve(p.target_live * 2);

    Stats   st;
    OrderId next_id = 1;

    while (ops.size() < p.n_ops) {
        // --- Depth controller ----------------------------------------------
        //
        // Cancel pressure scales with how full the book is relative to target,
        // so the stream self-stabilizes: below target it mostly adds, above it
        // mostly cancels. A fixed cancel rate cannot do this — depth then drifts
        // to wherever the fill rate happens to pin it, which is what left the
        // original generator at ~350 live orders.
        //
        // Uses scratch.live_order_count(), NOT pool.size(): the pool still holds
        // IDs of orders that were filled out from under it.
        const double load =
            static_cast<double>(scratch.live_order_count()) / static_cast<double>(p.target_live);
        const double p_cancel = std::clamp(p.base_cancel * load, 0.01, 0.60);

        if (!pool.empty() && unit(rng) < p_cancel) {
            const std::size_t k  = rng() % pool.size();
            const OrderId     id = pool[k];
            pool[k] = pool.back();
            pool.pop_back();

            ops.push_back(Op{.kind = Op::Kind::Cancel, .cancel_id = id});
            scratch.cancel(id);  // may be UnknownOrder if it filled — realistic,
                                 // and exactly the §5.4 path worth exercising
            ++st.cancels;
        } else {
            // --- Price placement, relative to the live touch -----------------
            //
            // This is the fix. A passive buy at (best_bid - offset) CANNOT
            // cross; it rests, and depth accumulates. Drawing the price from a
            // fixed absolute range instead means ~half of all orders arrive
            // already crossing and never rest at all.
            const Side side = (rng() & 1) ? Side::Buy : Side::Sell;
            const auto bb   = scratch.best_bid();
            const auto ba   = scratch.best_ask();
            const Price mid = (bb && ba) ? (*bb + *ba) / 2 : p.ref_price;

            const double roll = unit(rng);
            NewOrder     o;

            if (roll < p.p_market) {
                o = NewOrder::market(next_id, side, qty_dist(rng));
            } else if (roll < p.p_market + p.p_cross) {
                // Aggressive: a few ticks THROUGH the opposite touch. Capped at
                // 3 ticks so a single order can't strip the whole book and undo
                // the depth we just built.
                const int through = offset(rng) % 4;
                const Price px =
                    (side == Side::Buy) ? (ba ? *ba + through : mid + p.seed_spread)
                                        : (bb ? *bb - through : mid - p.seed_spread);
                TimeInForce tif = TimeInForce::GTC;
                const double t  = unit(rng);
                if (t < p.p_fok)               tif = TimeInForce::FOK;
                else if (t < p.p_fok + p.p_ioc) tif = TimeInForce::IOC;
                o = NewOrder::limit(next_id, side, px, qty_dist(rng), tif);
            } else {
                // Passive: at or behind the touch. Geometric offset -> dense at
                // the touch, thin tail outward, which is the shape real books
                // have and what yields 50-200 occupied levels for free.
                const int   d  = offset(rng);
                const Price px = (side == Side::Buy)
                                     ? (bb ? *bb - d : mid - p.seed_spread - d)
                                     : (ba ? *ba + d : mid + p.seed_spread + d);
                o = NewOrder::limit(next_id, side, px, qty_dist(rng));
            }

            ++next_id;
            ops.push_back(Op{.kind = Op::Kind::Submit, .order = o});
            const SubmitResult r = scratch.submit(o);
            if (r.status == Status::Accepted) pool.push_back(o.id);
            ++st.submits;
        }

        st.peak_live = std::max(st.peak_live, scratch.live_order_count());
        st.peak_levels = std::max(st.peak_levels,
                                  scratch.depth(Side::Buy, 100'000).size() +
                                      scratch.depth(Side::Sell, 100'000).size());
    }

    st.final_live   = scratch.live_order_count();
    st.final_levels = scratch.depth(Side::Buy, 100'000).size() +
                      scratch.depth(Side::Sell, 100'000).size();
    if (out_stats) *out_stats = st;
    return ops;
}

// Replay helper. The timed loop should contain NOTHING but this — no
// generation, no RNG, no logging, no validate().
inline void replay(OrderBook& bk, const std::vector<Op>& ops) {
    for (const Op& op : ops) {
        if (op.kind == Op::Kind::Submit) bk.submit(op.order);
        else                             bk.cancel(op.cancel_id);
    }
}

}  // namespace lob::gen
