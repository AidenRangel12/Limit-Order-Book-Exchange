// fuzz_order_book.cpp — SPEC.md §8.3.
//
// Random op stream against a shadow model, with all nine invariants (§7)
// checked after every single operation. This is the highest-value test in the
// project: the unit tests confirm the cases you thought of, this finds the ones
// you didn't.
//
//   g++ -std=c++20 -O1 -g -fsanitize=address,undefined \
//       -Iinclude src/order_book.cpp tests/fuzz_order_book.cpp -o build/fuzz
//
//   ./build/fuzz                       # seed 1, 200k ops
//   ./build/fuzz --seed 42 --ops 1000000
//   ./build/fuzz --seed 42 --stop 8134 --verbose   # bisect a failure
//
// On failure it prints the seed and the op index. Re-run with --stop set just
// past that index and --verbose to get the op log leading up to it; halve the
// stop point until you have a minimal repro. Poor man's shrinking, and enough.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#include "lob/order_book.hpp"

using namespace lob;

namespace {

// ---------------------------------------------------------------------------
// Shadow model.
//
// An independent record of what SHOULD be live, maintained purely from the
// engine's reported results. Comparing it against the engine catches the whole
// class of bug that invariants alone cannot: an order the engine forgot to
// erase from index_ is internally consistent, but the shadow knows it died.
// ---------------------------------------------------------------------------

struct Shadow {
    std::unordered_map<OrderId, Qty> live;  // id -> remaining
    std::vector<OrderId>             ids;   // sampling pool; stale entries pruned lazily

    void add(OrderId id, Qty remaining) {
        live[id] = remaining;
        ids.push_back(id);
    }

    // Returns false if the engine reported a fill against an order the shadow
    // does not believe is live, or for more than its remaining quantity.
    bool on_fill(OrderId resting_id, Qty qty, std::string* err) {
        auto it = live.find(resting_id);
        if (it == live.end()) {
            *err = "fill against order " + std::to_string(resting_id) +
                   " which the shadow does not have live";
            return false;
        }
        if (qty > it->second) {
            *err = "overfill of order " + std::to_string(resting_id) + ": " +
                   std::to_string(qty) + " > " + std::to_string(it->second);
            return false;
        }
        it->second -= qty;
        if (it->second == 0) live.erase(it);
        return true;
    }

    OrderId pick_live(std::mt19937_64& rng) {
        for (int tries = 0; tries < 64 && !ids.empty(); ++tries) {
            std::size_t i = std::uniform_int_distribution<std::size_t>(0, ids.size() - 1)(rng);
            if (live.count(ids[i])) return ids[i];
            ids[i] = ids.back();  // stale: swap-and-pop
            ids.pop_back();
        }
        return 0;
    }
};

struct Stats {
    std::uint64_t submits = 0, cancels = 0, trades = 0, rejects = 0;
    std::uint64_t accepted = 0, filled = 0, killed = 0;
    Qty submitted_qty = 0, traded_qty = 0, cancelled_qty = 0;
    std::size_t  max_live = 0, max_levels = 0;
};

[[noreturn]] void die(std::uint64_t seed, std::uint64_t op, const std::string& what,
                      const OrderBook& bk) {
    std::printf("\nFUZZ FAILURE\n  seed = %llu\n  op   = %llu\n  what = %s\n",
                (unsigned long long)seed, (unsigned long long)op, what.c_str());
    std::printf("\n  book state:\n");
    for (Side s : {Side::Sell, Side::Buy}) {
        for (const auto& l : bk.depth(s, 8))
            std::printf("    %-4s %8lld x %llu  (%u orders)\n", to_string(s).data(),
                        (long long)l.price, (unsigned long long)l.qty, l.order_count);
    }
    std::printf("\n  reproduce: --seed %llu --stop %llu --verbose\n",
                (unsigned long long)seed, (unsigned long long)(op + 1));
    std::exit(1);
}

}  // namespace

int main(int argc, char** argv) {
    std::uint64_t seed    = 1;
    std::uint64_t n_ops   = 200'000;
    std::uint64_t stop_at = 0;      // 0 == no limit
    bool          verbose = false;
    std::uint64_t check_every = 1;  // §8.3 says every op; loosen only for huge runs

    for (int i = 1; i < argc; ++i) {
        auto next = [&]() -> std::uint64_t { return std::strtoull(argv[++i], nullptr, 10); };
        if (!std::strcmp(argv[i], "--seed"))        seed = next();
        else if (!std::strcmp(argv[i], "--ops"))    n_ops = next();
        else if (!std::strcmp(argv[i], "--stop"))   stop_at = next();
        else if (!std::strcmp(argv[i], "--every"))  check_every = next();
        else if (!std::strcmp(argv[i], "--verbose")) verbose = true;
    }
    if (stop_at) n_ops = stop_at;

    std::mt19937_64 rng(seed);
    OrderBook       bk;
    Shadow          sh;
    Stats           st;

    OrderId next_id = 1;
    Price   ref     = 10'000;  // reference price; drifts so the book doesn't ossify

    auto U = [&](std::int64_t lo, std::int64_t hi) {
        return std::uniform_int_distribution<std::int64_t>(lo, hi)(rng);
    };

    std::string err;

    for (std::uint64_t op = 0; op < n_ops; ++op) {
        // Slow drift keeps the touch moving, so levels are created and
        // destroyed continuously rather than the book settling into a fixed set.
        if (U(0, 99) < 5) ref += U(-2, 2);

        const std::size_t live_n = sh.live.size();
        std::int64_t roll = U(0, 99);

        // Steady state: lean on cancels when the book is fat, on adds when thin.
        // A fuzzer that lets the book empty or explode stops exercising matching.
        if (live_n > 8'000 && roll < 60) roll = 60 + U(0, 24);
        if (live_n < 200 && roll >= 60)  roll = U(0, 59);

        if (roll < 60) {
            // --- passive-ish limit, clustered near the touch ------------------
            const Side  side  = U(0, 1) ? Side::Buy : Side::Sell;
            const Price off   = static_cast<Price>(U(0, 20));
            const Price price = (side == Side::Buy) ? ref - 1 - off : ref + 1 + off;
            const Qty   qty   = static_cast<Qty>(U(1, 100));
            const OrderId id  = next_id++;

            const TimeInForce tif =
                (U(0, 99) < 90) ? TimeInForce::GTC
                                : (U(0, 1) ? TimeInForce::IOC : TimeInForce::FOK);

            if (verbose)
                std::printf("[%llu] LIMIT %s %llu @ %lld id=%llu %s\n",
                            (unsigned long long)op, to_string(side).data(),
                            (unsigned long long)qty, (long long)price,
                            (unsigned long long)id, to_string(tif).data());

            auto r = bk.submit(NewOrder::limit(id, side, price, qty, tif));
            ++st.submits;
            if (r.status != Status::Rejected) st.submitted_qty += qty;
            else ++st.rejects;

            // Snapshot for the price-path checks below, taken before we mutate
            // the shadow.
            Price prev = PRICE_INVALID;
            for (const Trade& t : r.trades) {
                if (t.price > price && side == Side::Buy)
                    die(seed, op, "trade above a buy limit", bk);
                if (t.price < price && side == Side::Sell)
                    die(seed, op, "trade below a sell limit", bk);
                // Prices must walk monotonically AWAY from the aggressor as it
                // sweeps deeper. Non-monotonic means levels came out of order.
                if (prev != PRICE_INVALID) {
                    if (side == Side::Buy && t.price < prev)
                        die(seed, op, "buy sweep visited a cheaper level after a dearer one", bk);
                    if (side == Side::Sell && t.price > prev)
                        die(seed, op, "sell sweep visited a dearer level after a cheaper one", bk);
                }
                prev = t.price;

                if (!sh.on_fill(t.resting_id, t.qty, &err)) die(seed, op, err, bk);
                st.traded_qty += t.qty;
                ++st.trades;
            }
            if (r.status == Status::Accepted) {
                sh.add(id, r.remaining_qty);
                ++st.accepted;
            } else if (r.status == Status::FilledComplete) {
                ++st.filled;
            } else if (r.status == Status::Cancelled) {
                st.cancelled_qty += r.remaining_qty;
                ++st.killed;
            }

        } else if (roll < 85) {
            // --- cancel a live order -----------------------------------------
            const OrderId id = sh.pick_live(rng);
            if (id == 0) continue;
            const Qty expect = sh.live[id];

            if (verbose)
                std::printf("[%llu] CANCEL id=%llu\n", (unsigned long long)op,
                            (unsigned long long)id);

            auto r = bk.cancel(id);
            ++st.cancels;
            if (r.status != Status::Cancelled)
                die(seed, op, "cancel of a live order returned " + std::string(to_string(r.status)),
                    bk);
            if (r.remaining_qty != expect)
                die(seed, op, "cancel returned " + std::to_string(r.remaining_qty) +
                              " but shadow expected " + std::to_string(expect), bk);
            st.cancelled_qty += r.remaining_qty;
            sh.live.erase(id);

        } else if (roll < 90) {
            // --- cancel something that is definitely not live (§5.4, §5.6) ----
            const OrderId id = next_id + 1'000'000 + static_cast<OrderId>(U(0, 999));
            auto r = bk.cancel(id);
            ++st.cancels;
            if (r.status != Status::Rejected || r.reason != RejectReason::UnknownOrder)
                die(seed, op, "cancel of an unknown id did not reject", bk);
            ++st.rejects;

        } else if (roll < 97) {
            // --- aggressive crosser -------------------------------------------
            const Side side = U(0, 1) ? Side::Buy : Side::Sell;
            const auto opp  = (side == Side::Buy) ? bk.best_ask() : bk.best_bid();
            if (!opp) continue;
            // Deliberately reach several levels past the touch so multi-level
            // sweeps and level erasure get hammered.
            const Price price = (side == Side::Buy) ? *opp + static_cast<Price>(U(0, 10))
                                                    : *opp - static_cast<Price>(U(0, 10));
            const Qty     qty = static_cast<Qty>(U(1, 500));
            const OrderId id  = next_id++;

            if (verbose)
                std::printf("[%llu] CROSS %s %llu @ %lld id=%llu\n",
                            (unsigned long long)op, to_string(side).data(),
                            (unsigned long long)qty, (long long)price,
                            (unsigned long long)id);

            auto r = bk.submit(NewOrder::limit(id, side, price, qty, TimeInForce::IOC));
            ++st.submits;
            if (r.status != Status::Rejected) st.submitted_qty += qty;
            for (const Trade& t : r.trades) {
                if (!sh.on_fill(t.resting_id, t.qty, &err)) die(seed, op, err, bk);
                st.traded_qty += t.qty;
                ++st.trades;
            }
            if (r.status == Status::Cancelled) st.cancelled_qty += r.remaining_qty;
            // IOC never rests, so nothing is added to the shadow.

        } else {
            // --- market order --------------------------------------------------
            const Side    side = U(0, 1) ? Side::Buy : Side::Sell;
            const Qty     qty  = static_cast<Qty>(U(1, 300));
            const OrderId id   = next_id++;

            if (verbose)
                std::printf("[%llu] MARKET %s %llu id=%llu\n", (unsigned long long)op,
                            to_string(side).data(), (unsigned long long)qty,
                            (unsigned long long)id);

            auto r = bk.submit(NewOrder::market(id, side, qty));
            ++st.submits;
            st.submitted_qty += qty;
            for (const Trade& t : r.trades) {
                if (!sh.on_fill(t.resting_id, t.qty, &err)) die(seed, op, err, bk);
                st.traded_qty += t.qty;
                ++st.trades;
            }
            if (r.status == Status::Accepted)
                die(seed, op, "a market order rested on the book", bk);  // §4.4
            if (r.status == Status::Cancelled) st.cancelled_qty += r.remaining_qty;
        }

        // ------------------------------------------------------------------
        // Checks after EVERY op.
        // ------------------------------------------------------------------
        if (op % check_every == 0) {
            if (!bk.validate(&err)) die(seed, op, err, bk);

            // The shadow oracle. This is what catches a missing index_.erase():
            // the book stays internally consistent, but its live count drifts
            // above what the shadow knows actually survived.
            if (sh.live.size() != bk.live_order_count())
                die(seed, op, "live count: engine " + std::to_string(bk.live_order_count()) +
                              " vs shadow " + std::to_string(sh.live.size()), bk);
        }

        st.max_live   = std::max(st.max_live, bk.live_order_count());
        st.max_levels = std::max(st.max_levels,
                                 bk.depth(Side::Buy, 100000).size() +
                                     bk.depth(Side::Sell, 100000).size());
    }

    // Final conservation check (§8.2): every unit submitted either traded (once
    // as aggressor, once as resting), still rests, or was cancelled.
    Qty resting = 0;
    for (const auto& l : bk.depth(Side::Buy, 1'000'000)) resting += l.qty;
    for (const auto& l : bk.depth(Side::Sell, 1'000'000)) resting += l.qty;

    const Qty accounted = st.traded_qty * 2 + resting + st.cancelled_qty;
    if (accounted != st.submitted_qty) {
        std::printf("\nCONSERVATION FAILURE\n  submitted %llu\n  traded*2  %llu\n"
                    "  resting   %llu\n  cancelled %llu\n  total     %llu\n",
                    (unsigned long long)st.submitted_qty,
                    (unsigned long long)(st.traded_qty * 2),
                    (unsigned long long)resting,
                    (unsigned long long)st.cancelled_qty,
                    (unsigned long long)accounted);
        return 1;
    }

    std::printf("fuzz OK  seed=%llu ops=%llu\n", (unsigned long long)seed,
                (unsigned long long)n_ops);
    std::printf("  submits %llu (accepted %llu, filled %llu, killed %llu, rejected %llu)\n",
                (unsigned long long)st.submits, (unsigned long long)st.accepted,
                (unsigned long long)st.filled, (unsigned long long)st.killed,
                (unsigned long long)st.rejects);
    std::printf("  cancels %llu   trades %llu\n", (unsigned long long)st.cancels,
                (unsigned long long)st.trades);
    std::printf("  qty: submitted %llu  traded %llu  resting %llu  cancelled %llu\n",
                (unsigned long long)st.submitted_qty, (unsigned long long)st.traded_qty,
                (unsigned long long)resting, (unsigned long long)st.cancelled_qty);
    std::printf("  peak live orders %zu   peak levels %zu   final live %zu\n",
                st.max_live, st.max_levels, bk.live_order_count());
    return 0;
}
