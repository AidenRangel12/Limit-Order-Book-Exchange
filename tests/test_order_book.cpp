// test_order_book.cpp — SPEC.md §8.1 (30 unit tests) and §8.2 (properties).
//
// Deliberately dependency-free: a ~60-line harness instead of Catch2/doctest.
// For a project this size the framework buys tag filtering and prettier output,
// and costs a submodule plus a build-system story. Not worth it.
//
//   g++ -std=c++20 -O0 -g -fsanitize=address,undefined \
//       -Iinclude src/order_book.cpp tests/test_order_book.cpp -o build/tests
//
// Always run the test binary under ASan+UBSan. This engine is a pile of
// iterators into node containers; sanitizers turn "works until it doesn't"
// into a stack trace pointing at the line that lied.

#include <cstdio>
#include <optional>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "lob/order_book.hpp"

using namespace lob;

// ---------------------------------------------------------------------------
// Harness
// ---------------------------------------------------------------------------

namespace {

using TestFn = void (*)();
std::vector<std::pair<std::string, TestFn>>& registry() {
    static std::vector<std::pair<std::string, TestFn>> r;
    return r;
}
bool register_test(const char* name, TestFn fn) {
    registry().emplace_back(name, fn);
    return true;
}

int         g_checks      = 0;
int         g_failures    = 0;
bool        g_case_failed = false;
const char* g_case        = "";

void report(int line, const std::string& what) {
    ++g_failures;
    g_case_failed = true;
    std::printf("  FAIL %s:%d  %s\n", g_case, line, what.c_str());
}

std::string str(const std::optional<Price>& v) {
    return v ? std::to_string(*v) : std::string("none");
}
template <class T>
std::string str(const T& v) {
    if constexpr (std::is_enum_v<T>) return std::string(to_string(v));
    else {
        std::ostringstream os;
        os << v;
        return os.str();
    }
}

}  // namespace

#define TEST(name)                                                  \
    static void name();                                             \
    static const bool reg_##name = register_test(#name, name);      \
    static void name()

#define REQUIRE(cond)                                               \
    do {                                                            \
        ++g_checks;                                                 \
        if (!(cond)) { report(__LINE__, #cond); return; }           \
    } while (0)

#define REQUIRE_EQ(a, b)                                            \
    do {                                                            \
        ++g_checks;                                                 \
        auto lhs_ = (a);                                            \
        auto rhs_ = (b);                                            \
        if (!(lhs_ == rhs_)) {                                      \
            report(__LINE__, std::string(#a) + " == " + #b +        \
                             "  (" + str(lhs_) + " vs " +           \
                             str(rhs_) + ")");                      \
            return;                                                 \
        }                                                           \
    } while (0)

// §7 — after EVERY mutation. This is what turns a silent corruption into a
// failure at the operation that caused it.
#define VALID(book)                                                 \
    do {                                                            \
        ++g_checks;                                                 \
        std::string err_;                                           \
        if (!(book).validate(&err_)) {                              \
            report(__LINE__, "invariant violated: " + err_);        \
            return;                                                 \
        }                                                           \
    } while (0)

namespace {

constexpr Side B = Side::Buy;
constexpr Side S = Side::Sell;

NewOrder lim(OrderId id, Side s, Price p, Qty q,
             TimeInForce t = TimeInForce::GTC) {
    return NewOrder::limit(id, s, p, q, t);
}
NewOrder mkt(OrderId id, Side s, Qty q) { return NewOrder::market(id, s, q); }

}  // namespace

// ===========================================================================
// Basic matching
// ===========================================================================

TEST(t01_single_order_rests) {
    OrderBook bk;
    auto r = bk.submit(lim(1, B, 100, 10));
    VALID(bk);
    REQUIRE_EQ(r.status, Status::Accepted);
    REQUIRE_EQ(r.filled_qty, Qty{0});
    REQUIRE_EQ(r.remaining_qty, Qty{10});
    REQUIRE(r.trades.empty());
    REQUIRE_EQ(bk.best_bid(), std::optional<Price>{100});
    REQUIRE_EQ(bk.best_ask(), std::optional<Price>{});
    REQUIRE_EQ(bk.qty_at(B, 100), Qty{10});
    REQUIRE_EQ(bk.live_order_count(), std::size_t{1});
}

TEST(t02_exact_cross) {
    OrderBook bk;
    bk.submit(lim(1, S, 50, 10));
    VALID(bk);
    auto r = bk.submit(lim(2, B, 50, 10));
    VALID(bk);
    REQUIRE_EQ(r.status, Status::FilledComplete);
    REQUIRE_EQ(r.filled_qty, Qty{10});
    REQUIRE_EQ(r.trades.size(), std::size_t{1});
    REQUIRE_EQ(r.trades[0].price, Price{50});
    REQUIRE_EQ(r.trades[0].qty, Qty{10});
    REQUIRE_EQ(r.trades[0].aggressor_id, OrderId{2});
    REQUIRE_EQ(r.trades[0].resting_id, OrderId{1});
    REQUIRE_EQ(r.trades[0].aggressor_side, Side::Buy);
    REQUIRE_EQ(bk.live_order_count(), std::size_t{0});
    REQUIRE_EQ(bk.best_bid(), std::optional<Price>{});
    REQUIRE_EQ(bk.best_ask(), std::optional<Price>{});
}

TEST(t03_aggressor_larger_remainder_rests) {
    OrderBook bk;
    bk.submit(lim(1, S, 50, 10));
    auto r = bk.submit(lim(2, B, 50, 25));
    VALID(bk);
    REQUIRE_EQ(r.status, Status::Accepted);
    REQUIRE_EQ(r.filled_qty, Qty{10});
    REQUIRE_EQ(r.remaining_qty, Qty{15});
    REQUIRE_EQ(bk.best_ask(), std::optional<Price>{});
    REQUIRE_EQ(bk.qty_at(B, 50), Qty{15});
}

// §5.3 — the resting order is partially filled and MUST keep its place.
TEST(t04_partial_fill_keeps_time_priority) {
    OrderBook bk;
    bk.submit(lim(1, S, 50, 100));  // arrives first
    bk.submit(lim(2, B, 50, 30));   // takes 30 from #1, leaving 70
    VALID(bk);
    REQUIRE_EQ(bk.qty_at(S, 50), Qty{70});

    bk.submit(lim(3, S, 50, 50));   // queues BEHIND the partially filled #1
    VALID(bk);
    REQUIRE_EQ(bk.qty_at(S, 50), Qty{120});

    auto r = bk.submit(lim(4, B, 50, 80));
    VALID(bk);
    REQUIRE_EQ(r.trades.size(), std::size_t{2});
    REQUIRE_EQ(r.trades[0].resting_id, OrderId{1});  // #1 still first
    REQUIRE_EQ(r.trades[0].qty, Qty{70});
    REQUIRE_EQ(r.trades[1].resting_id, OrderId{3});
    REQUIRE_EQ(r.trades[1].qty, Qty{10});
}

// §4.2 — price improvement goes to the aggressor, always.
TEST(t05_fill_price_is_resting_price) {
    OrderBook bk;
    bk.submit(lim(1, S, 50, 100));
    auto r = bk.submit(lim(2, B, 52, 100));
    VALID(bk);
    REQUIRE_EQ(r.trades.size(), std::size_t{1});
    REQUIRE_EQ(r.trades[0].price, Price{50});  // not 52, not 51
    REQUIRE_EQ(r.avg_fill_price, Price{50});
}

// §5.2 — sweep several levels; the remainder rests at ITS OWN limit.
TEST(t06_multi_level_sweep) {
    OrderBook bk;
    bk.submit(lim(1, S, 10, 50));
    bk.submit(lim(2, S, 11, 30));
    bk.submit(lim(3, S, 12, 100));
    auto r = bk.submit(lim(4, B, 11, 120));
    VALID(bk);
    REQUIRE_EQ(r.status, Status::Accepted);
    REQUIRE_EQ(r.filled_qty, Qty{80});
    REQUIRE_EQ(r.trades.size(), std::size_t{2});
    REQUIRE_EQ(r.trades[0].price, Price{10});
    REQUIRE_EQ(r.trades[0].qty, Qty{50});
    REQUIRE_EQ(r.trades[1].price, Price{11});
    REQUIRE_EQ(r.trades[1].qty, Qty{30});
    REQUIRE_EQ(bk.best_bid(), std::optional<Price>{11});
    REQUIRE_EQ(bk.qty_at(B, 11), Qty{40});
    REQUIRE_EQ(bk.best_ask(), std::optional<Price>{12});
    REQUIRE_EQ(bk.qty_at(S, 10), Qty{0});  // §5.11 level erased, not left empty
    REQUIRE_EQ(bk.qty_at(S, 11), Qty{0});
}

TEST(t07_fifo_within_level) {
    OrderBook bk;
    bk.submit(lim(1, S, 50, 10));
    bk.submit(lim(2, S, 50, 10));
    bk.submit(lim(3, S, 50, 10));
    auto r = bk.submit(lim(4, B, 50, 25));
    VALID(bk);
    REQUIRE_EQ(r.trades.size(), std::size_t{3});
    REQUIRE_EQ(r.trades[0].resting_id, OrderId{1});
    REQUIRE_EQ(r.trades[1].resting_id, OrderId{2});
    REQUIRE_EQ(r.trades[2].resting_id, OrderId{3});
    REQUIRE_EQ(r.trades[2].qty, Qty{5});
    REQUIRE_EQ(bk.qty_at(S, 50), Qty{5});
}

// ===========================================================================
// Priority
// ===========================================================================

TEST(t08_same_price_arrival_order) {
    OrderBook bk;
    bk.submit(lim(1, B, 100, 10));
    bk.submit(lim(2, B, 100, 10));
    auto r = bk.submit(lim(3, S, 100, 10));
    VALID(bk);
    REQUIRE_EQ(r.trades.size(), std::size_t{1});
    REQUIRE_EQ(r.trades[0].resting_id, OrderId{1});
    REQUIRE_EQ(r.trades[0].aggressor_side, Side::Sell);
}

// Price beats time: #2 arrived later but quotes better.
TEST(t09_better_price_wins_over_earlier_time) {
    OrderBook bk;
    bk.submit(lim(1, B, 100, 10));
    bk.submit(lim(2, B, 101, 10));
    auto r = bk.submit(lim(3, S, 100, 10));
    VALID(bk);
    REQUIRE_EQ(r.trades.size(), std::size_t{1});
    REQUIRE_EQ(r.trades[0].resting_id, OrderId{2});
    REQUIRE_EQ(r.trades[0].price, Price{101});
    REQUIRE_EQ(bk.best_bid(), std::optional<Price>{100});
}

TEST(t10_partial_fill_does_not_reorder_queue) {
    OrderBook bk;
    bk.submit(lim(1, B, 50, 100));
    bk.submit(lim(2, B, 50, 100));
    bk.submit(lim(3, S, 50, 30));   // #1 -> 70 remaining, stays at front
    VALID(bk);
    auto r = bk.submit(lim(4, S, 50, 70));
    VALID(bk);
    REQUIRE_EQ(r.trades.size(), std::size_t{1});
    REQUIRE_EQ(r.trades[0].resting_id, OrderId{1});
    REQUIRE_EQ(bk.qty_at(B, 50), Qty{100});  // only #2 left
}

// ===========================================================================
// Cancels
// ===========================================================================

TEST(t11_cancel_resting) {
    OrderBook bk;
    bk.submit(lim(1, B, 100, 10));
    auto r = bk.cancel(1);
    VALID(bk);
    REQUIRE_EQ(r.status, Status::Cancelled);
    REQUIRE_EQ(r.remaining_qty, Qty{10});
    REQUIRE_EQ(bk.live_order_count(), std::size_t{0});
    REQUIRE_EQ(bk.best_bid(), std::optional<Price>{});
}

// §5.5 — only the unfilled part is removed.
TEST(t12_cancel_partially_filled) {
    OrderBook bk;
    bk.submit(lim(1, S, 50, 100));
    bk.submit(lim(2, B, 50, 30));
    auto r = bk.cancel(1);
    VALID(bk);
    REQUIRE_EQ(r.status, Status::Cancelled);
    REQUIRE_EQ(r.remaining_qty, Qty{70});
    REQUIRE_EQ(bk.live_order_count(), std::size_t{0});
}

// §5.4 — a filled order is gone; the engine keeps no history, so this is
// indistinguishable from an ID it never saw. Real venues behave the same way.
TEST(t13_cancel_fully_filled_order) {
    OrderBook bk;
    bk.submit(lim(1, S, 50, 10));
    bk.submit(lim(2, B, 50, 10));
    auto r = bk.cancel(1);
    VALID(bk);
    REQUIRE_EQ(r.status, Status::Rejected);
    REQUIRE_EQ(r.reason, RejectReason::UnknownOrder);
}

TEST(t14_cancel_unknown_id) {
    OrderBook bk;
    auto r = bk.cancel(999);
    VALID(bk);
    REQUIRE_EQ(r.status, Status::Rejected);
    REQUIRE_EQ(r.reason, RejectReason::UnknownOrder);
}

TEST(t15_double_cancel_is_idempotent) {
    OrderBook bk;
    bk.submit(lim(1, B, 100, 10));
    auto a = bk.cancel(1);
    auto b = bk.cancel(1);
    VALID(bk);
    REQUIRE_EQ(a.status, Status::Cancelled);
    REQUIRE_EQ(b.status, Status::Rejected);
    REQUIRE_EQ(b.reason, RejectReason::UnknownOrder);
}

// §5.11 + invariant 8 — the level must be erased and the cached best refreshed.
TEST(t16_cancel_last_at_level_updates_best) {
    OrderBook bk;
    bk.submit(lim(1, B, 100, 10));
    bk.submit(lim(2, B, 99, 10));
    bk.cancel(1);
    VALID(bk);
    REQUIRE_EQ(bk.best_bid(), std::optional<Price>{99});
    REQUIRE_EQ(bk.qty_at(B, 100), Qty{0});
}

// ===========================================================================
// Order types
// ===========================================================================

TEST(t17_market_sweeps_levels) {
    OrderBook bk;
    bk.submit(lim(1, S, 50, 10));
    bk.submit(lim(2, S, 51, 10));
    auto r = bk.submit(mkt(3, B, 15));
    VALID(bk);
    REQUIRE_EQ(r.status, Status::FilledComplete);
    REQUIRE_EQ(r.filled_qty, Qty{15});
    REQUIRE_EQ(r.trades.size(), std::size_t{2});
    REQUIRE_EQ(r.trades[0].price, Price{50});
    REQUIRE_EQ(r.trades[1].price, Price{51});
    REQUIRE_EQ(r.trades[1].qty, Qty{5});
    REQUIRE_EQ(bk.qty_at(S, 51), Qty{5});
}

// §5.8 — well-formed order, no liquidity. Cancelled, not Rejected.
TEST(t18_market_into_empty_book) {
    OrderBook bk;
    auto r = bk.submit(mkt(1, B, 10));
    VALID(bk);
    REQUIRE_EQ(r.status, Status::Cancelled);
    REQUIRE_EQ(r.filled_qty, Qty{0});
    REQUIRE_EQ(r.remaining_qty, Qty{10});
    REQUIRE(r.trades.empty());
    REQUIRE_EQ(bk.live_order_count(), std::size_t{0});
}

// §5.9 + §4.4 — there is no such thing as a resting market order.
TEST(t19_market_partial_then_exhausts) {
    OrderBook bk;
    bk.submit(lim(1, S, 50, 10));
    auto r = bk.submit(mkt(2, B, 25));
    VALID(bk);
    REQUIRE_EQ(r.status, Status::Cancelled);
    REQUIRE_EQ(r.filled_qty, Qty{10});
    REQUIRE_EQ(r.remaining_qty, Qty{15});
    REQUIRE_EQ(bk.live_order_count(), std::size_t{0});
    REQUIRE_EQ(bk.best_bid(), std::optional<Price>{});
}

TEST(t20_ioc_kills_remainder) {
    OrderBook bk;
    bk.submit(lim(1, S, 50, 10));
    auto r = bk.submit(lim(2, B, 50, 25, TimeInForce::IOC));
    VALID(bk);
    REQUIRE_EQ(r.status, Status::Cancelled);
    REQUIRE_EQ(r.filled_qty, Qty{10});
    REQUIRE_EQ(bk.live_order_count(), std::size_t{0});
}

TEST(t21_fok_with_sufficient_liquidity) {
    OrderBook bk;
    bk.submit(lim(1, S, 50, 10));
    bk.submit(lim(2, S, 51, 10));
    auto r = bk.submit(lim(3, B, 51, 20, TimeInForce::FOK));
    VALID(bk);
    REQUIRE_EQ(r.status, Status::FilledComplete);
    REQUIRE_EQ(r.filled_qty, Qty{20});
    REQUIRE_EQ(bk.live_order_count(), std::size_t{0});
}

// §4.4 — the critical half: on failure the book must be untouched.
TEST(t22_fok_insufficient_leaves_book_untouched) {
    OrderBook bk;
    bk.submit(lim(1, S, 50, 10));
    bk.submit(lim(2, S, 60, 100));  // outside the FOK's limit, must not count
    auto r = bk.submit(lim(3, B, 50, 20, TimeInForce::FOK));
    VALID(bk);
    REQUIRE_EQ(r.status, Status::Cancelled);
    REQUIRE_EQ(r.filled_qty, Qty{0});
    REQUIRE(r.trades.empty());
    REQUIRE_EQ(bk.qty_at(S, 50), Qty{10});
    REQUIRE_EQ(bk.qty_at(S, 60), Qty{100});
    REQUIRE_EQ(bk.live_order_count(), std::size_t{2});
}

// ===========================================================================
// Validation (§5.1)
// ===========================================================================

TEST(t23_zero_quantity_rejected) {
    OrderBook bk;
    auto r = bk.submit(lim(1, B, 100, 0));
    VALID(bk);
    REQUIRE_EQ(r.status, Status::Rejected);
    REQUIRE_EQ(r.reason, RejectReason::ZeroQuantity);
    REQUIRE_EQ(bk.live_order_count(), std::size_t{0});
}

TEST(t24_duplicate_live_id_rejected) {
    OrderBook bk;
    bk.submit(lim(1, B, 100, 10));
    auto r = bk.submit(lim(1, B, 101, 10));
    VALID(bk);
    REQUIRE_EQ(r.status, Status::Rejected);
    REQUIRE_EQ(r.reason, RejectReason::DuplicateOrderId);
    REQUIRE_EQ(bk.live_order_count(), std::size_t{1});

    // Once the order is gone the ID is free again — only LIVE ids are indexed.
    bk.cancel(1);
    auto r2 = bk.submit(lim(1, B, 101, 10));
    VALID(bk);
    REQUIRE_EQ(r2.status, Status::Accepted);
}

// These require aggregate init: the NewOrder factories make this
// unrepresentable, which is the point (§2.3). The check still exists for the
// pybind11 boundary, where Python can hand the engine anything.
TEST(t25_invalid_price_rejected) {
    OrderBook bk;
    NewOrder no_price{};
    no_price.id = 1; no_price.side = B; no_price.type = OrdType::Limit;
    no_price.price = PRICE_INVALID; no_price.qty = 10;
    auto a = bk.submit(no_price);
    REQUIRE_EQ(a.reason, RejectReason::InvalidPrice);

    NewOrder priced_market = mkt(2, B, 10);
    priced_market.price = 50;
    auto b = bk.submit(priced_market);
    VALID(bk);
    REQUIRE_EQ(b.reason, RejectReason::InvalidPrice);
}

TEST(t26_rejected_order_consumes_no_seq) {
    OrderBook bk;
    bk.submit(lim(1, B, 100, 10));
    const Seq before = bk.last_seq();
    bk.submit(lim(2, B, 100, 0));       // ZeroQuantity
    bk.submit(lim(1, B, 100, 10));      // DuplicateOrderId
    bk.cancel(12345);                   // UnknownOrder
    VALID(bk);
    REQUIRE_EQ(bk.last_seq(), before);
}

// ===========================================================================
// Edge cases
// ===========================================================================

// §2.2 — negative prices are real (WTI, April 2020) and are not special-cased.
TEST(t27_negative_prices) {
    OrderBook bk;
    bk.submit(lim(1, S, -5, 10));
    bk.submit(lim(2, B, -10, 10));      // rests, does not cross
    VALID(bk);
    REQUIRE_EQ(bk.best_bid(), std::optional<Price>{-10});
    REQUIRE_EQ(bk.best_ask(), std::optional<Price>{-5});
    REQUIRE_EQ(bk.spread(), std::optional<Price>{5});

    auto r = bk.submit(lim(3, B, -3, 10));
    VALID(bk);
    REQUIRE_EQ(r.trades.size(), std::size_t{1});
    REQUIRE_EQ(r.trades[0].price, Price{-5});
}

// §5.12 — must terminate, and must leave consistent state.
TEST(t28_sweep_entire_book_terminates) {
    OrderBook bk;
    Qty total = 0;
    for (Price p = 100; p < 150; ++p) {
        bk.submit(lim(static_cast<OrderId>(p), S, p, 7));
        total += 7;
    }
    VALID(bk);
    auto r = bk.submit(mkt(9999, B, 1'000'000));
    VALID(bk);
    REQUIRE_EQ(r.status, Status::Cancelled);
    REQUIRE_EQ(r.filled_qty, total);
    REQUIRE_EQ(r.trades.size(), std::size_t{50});
    REQUIRE_EQ(bk.best_ask(), std::optional<Price>{});
    REQUIRE_EQ(bk.live_order_count(), std::size_t{0});
}

// §5.7 — the engine has no concept of an account, so it cannot detect a
// self-trade and does not try. Real venues bolt STP on above this layer.
TEST(t29_self_trade_permitted) {
    OrderBook bk;
    bk.submit(lim(1, S, 50, 10));
    auto r = bk.submit(lim(2, B, 50, 10));
    VALID(bk);
    REQUIRE_EQ(r.trades.size(), std::size_t{1});
    REQUIRE_EQ(r.filled_qty, Qty{10});
}

TEST(t30_empty_book_queries) {
    OrderBook bk;
    VALID(bk);
    REQUIRE_EQ(bk.best_bid(), std::optional<Price>{});
    REQUIRE_EQ(bk.best_ask(), std::optional<Price>{});
    REQUIRE_EQ(bk.spread(), std::optional<Price>{});
    REQUIRE_EQ(bk.qty_at(B, 100), Qty{0});
    REQUIRE_EQ(bk.live_order_count(), std::size_t{0});
    REQUIRE(bk.depth(B, 5).empty());
    REQUIRE(bk.depth(S, 5).empty());
}

// ===========================================================================
// §8.2 Properties
// ===========================================================================

TEST(p01_depth_is_ordered_from_the_touch) {
    OrderBook bk;
    bk.submit(lim(1, B, 98, 10));
    bk.submit(lim(2, B, 100, 20));
    bk.submit(lim(3, B, 99, 30));
    VALID(bk);
    auto d = bk.depth(B, 10);
    REQUIRE_EQ(d.size(), std::size_t{3});
    REQUIRE_EQ(d[0].price, Price{100});   // best first, descending for bids
    REQUIRE_EQ(d[1].price, Price{99});
    REQUIRE_EQ(d[2].price, Price{98});
    REQUIRE_EQ(d[0].qty, Qty{20});
}

TEST(p02_quantity_is_conserved) {
    OrderBook bk;
    Qty submitted = 0, traded = 0, cancelled = 0;

    auto go = [&](const NewOrder& o) {
        submitted += o.qty;
        auto r = bk.submit(o);
        for (const Trade& t : r.trades) traded += t.qty;
        if (r.status == Status::Cancelled) cancelled += r.remaining_qty;
        VALID(bk);
    };

    go(lim(1, S, 50, 100));
    go(lim(2, S, 51, 50));
    go(lim(3, B, 50, 40));
    go(lim(4, B, 51, 200, TimeInForce::IOC));
    go(mkt(5, S, 30));

    auto c = bk.cancel(1);
    if (c.status == Status::Cancelled) cancelled += c.remaining_qty;
    VALID(bk);

    Qty resting = 0;
    for (const auto& l : bk.depth(B, 1000)) resting += l.qty;
    for (const auto& l : bk.depth(S, 1000)) resting += l.qty;

    // Each trade consumes qty from BOTH an aggressor and a resting order.
    REQUIRE_EQ(submitted, traded * 2 + resting + cancelled);
}

TEST(p03_no_trade_worse_than_aggressor_limit) {
    OrderBook bk;
    bk.submit(lim(1, S, 50, 10));
    bk.submit(lim(2, S, 55, 10));
    bk.submit(lim(3, S, 60, 10));
    auto r = bk.submit(lim(4, B, 55, 100));
    VALID(bk);
    for (const Trade& t : r.trades) REQUIRE(t.price <= 55);
    REQUIRE_EQ(r.filled_qty, Qty{20});
}

// ===========================================================================

int main() {
    int failed_cases = 0;
    for (auto& [name, fn] : registry()) {
        g_case        = name.c_str();
        g_case_failed = false;
        fn();
        if (g_case_failed) ++failed_cases;
    }
    std::printf("\n%d checks, %d failures across %zu tests (%d cases failed)\n",
                g_checks, g_failures, registry().size(), failed_cases);
    return g_failures == 0 ? 0 : 1;
}
