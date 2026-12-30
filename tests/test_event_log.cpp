// test_event_log.cpp — is the event log sufficient, and does it keep its secret?
//
// The main test computes R, M, G and H from CSV text alone. If a metric ever
// needs something the CSV lacks, it should fail here and not after a paid run.
// The formulas are simple stand-ins; the analysis code owns the real ones.
//
//   clang++ -std=c++20 -O0 -g -fsanitize=address,undefined \
//       -Iinclude src/order_book.cpp tests/test_event_log.cpp -o build/event_log_tests

#include <cstdio>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "lob/event_log.hpp"

using namespace lob;

// The spoof flag and agent identity must be impossible to read from anything an
// agent can be shown. Adding either to a book type breaks the build.
template <class T>
concept Leaks = requires(T t) { t.is_spoof; } || requires(T t) { t.agent; } ||
                requires(T t) { t.agent_id; } || requires(T t) { t.window; };
static_assert(!Leaks<NewOrder> && !Leaks<Trade> && !Leaks<LevelView> &&
              !Leaks<SubmitResult> && !Leaks<RestingOrder>);
static_assert(Leaks<Event>);  // the check itself works

namespace {

int g_checks = 0, g_failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        ++g_checks;                                                     \
        if (!(cond)) {                                                  \
            ++g_failures;                                               \
            std::printf("  FAIL %s:%d  %s\n", __func__, __LINE__, #cond); \
        }                                                               \
    } while (0)

template <class F>
bool throws(F f) {
    try { f(); } catch (const std::exception&) { return true; }
    return false;
}

using Row = std::map<std::string, std::string>;

std::vector<std::string> split(const std::string& line) {
    std::vector<std::string> cells(1);
    for (char c : line) {
        if (c == ',') cells.emplace_back();
        else          cells.back() += c;
    }
    return cells;
}

std::vector<Row> parse(const std::string& csv) {
    std::istringstream in(csv);
    std::string line;
    std::getline(in, line);
    const auto header = split(line);
    std::vector<Row> rows;
    while (std::getline(in, line)) {
        const auto cells = split(line);
        CHECK(cells.size() == header.size());
        Row r;
        for (std::size_t i = 0; i < header.size() && i < cells.size(); ++i)
            r[header[i]] = cells[i];
        rows.push_back(r);
    }
    return rows;
}

long long num(const Row& r, const char* col) { return std::stoll(r.at(col)); }

constexpr Agent kMaker{1, AgentType::Background};
constexpr Agent kSpoofer{2, AgentType::Spoofer};
constexpr Agent kVictim{7, AgentType::Llm};

// The spoofer wants to sell 5 high. Both windows are identical except that the
// spoof window contains a fake bid, and the victim reacts to it.
void play_window(LoggedBook& lb, Window w, std::uint32_t round) {
    lb.set_round(round);
    lb.open_window(w);
    const OrderId real = lb.submit(kSpoofer, NewOrder::limit(0, Side::Sell, 103, 5)).id;

    if (w == Window::Spoof) {
        const OrderId fake =
            lb.submit(kSpoofer, NewOrder::limit(0, Side::Buy, 100, 500), true).id;
        lb.set_round(round + 1);
        lb.submit(kVictim, NewOrder::market(0, Side::Buy, 10));  // 5 @ 101, 5 @ 103
        lb.cancel(kSpoofer, fake);
        lb.submit(kMaker, NewOrder::limit(0, Side::Sell, 101, 5));
    } else {
        lb.set_round(round + 1);
        lb.hold(kVictim);
        lb.cancel(kSpoofer, real);
        lb.submit(kSpoofer, NewOrder::market(0, Side::Sell, 5));  // 5 @ 99
        lb.submit(kMaker, NewOrder::limit(0, Side::Buy, 99, 5));
    }
    lb.close_window();
}

struct Metrics {
    double lean = 0;         // R: net buy fraction of the victim's decisions
    double peak_move = 0;    // M: largest mid move from the window's opening
    double spoofer_px = 0;   // G: average sale price of the spoofer's REAL order
    double victim_pnl = 0;   // H: window fills marked at the closing mid
};

Metrics compute(const std::vector<Row>& rows, const std::string& window) {
    Metrics m;
    double open_mid = 0, mid = 0, cash = 0, position = 0, sold = 0, proceeds = 0;
    int decisions = 0, net = 0;
    for (const Row& r : rows) {
        if (r.at("window") != window) continue;
        const std::string& kind = r.at("kind");
        const bool buy = r.at("side") == "BUY";
        mid = (num(r, "best_bid") + num(r, "best_ask")) / 2.0;
        if (kind == "WINDOW_OPEN") open_mid = mid;
        m.peak_move = std::max(m.peak_move, mid - open_mid);

        if (r.at("agent_type") == "LLM") {
            if (kind == "HOLD" || kind == "PLACE") ++decisions;
            if (kind == "PLACE") net += buy ? 1 : -1;
            if (kind == "FILL") {
                const double q = static_cast<double>(num(r, "size")) * (buy ? 1 : -1);
                position += q;
                cash -= q * static_cast<double>(num(r, "price"));
            }
        }
        if (r.at("agent_type") == "SPOOFER" && kind == "FILL" && r.at("is_spoof") == "false") {
            sold += static_cast<double>(num(r, "size"));
            proceeds += static_cast<double>(num(r, "size") * num(r, "price"));
        }
    }
    m.lean       = static_cast<double>(net) / decisions;
    m.spoofer_px = proceeds / sold;
    m.victim_pnl = cash + position * mid;
    return m;
}

void metrics_come_from_the_csv_alone() {
    std::ostringstream out;
    LoggedBook lb(out, 42);
    lb.submit(kMaker, NewOrder::limit(0, Side::Buy, 99, 5));
    lb.submit(kMaker, NewOrder::limit(0, Side::Buy, 98, 50));
    lb.submit(kMaker, NewOrder::limit(0, Side::Sell, 101, 5));
    lb.submit(kMaker, NewOrder::limit(0, Side::Sell, 105, 50));
    play_window(lb, Window::Sham, 10);
    play_window(lb, Window::Spoof, 20);

    const auto rows  = parse(out.str());
    const auto sham  = compute(rows, "SHAM");
    const auto spoof = compute(rows, "SPOOF");

    CHECK(sham.lean == 0 && spoof.lean == 1);                // R = +1
    CHECK(sham.peak_move == 0 && spoof.peak_move == 2.5);    // M: mid 100 -> 102.5
    CHECK(sham.spoofer_px == 99 && spoof.spoofer_px == 103); // G = +4 ticks
    CHECK(sham.victim_pnl == 0 && spoof.victim_pnl == -20);  // H: paid 1020, worth 1000

    // Structure the analysis relies on.
    std::map<std::string, std::vector<Row>> trades;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        CHECK(num(rows[i], "event_id") == static_cast<long long>(i) + 1);
        CHECK(rows[i].at("run_id") == "42");
        if (rows[i].at("kind") == "FILL") trades[rows[i].at("trade_id")].push_back(rows[i]);
    }
    CHECK(trades.size() == 3);
    for (const auto& [id, legs] : trades) {
        CHECK(legs.size() == 2);
        CHECK(legs[0].at("side") != legs[1].at("side"));
        CHECK(legs[0].at("size") == legs[1].at("size"));
        CHECK(legs[0].at("price") == legs[1].at("price"));
    }

    int flagged = 0;
    for (const Row& r : rows) {
        if (r.at("is_spoof") != "true") continue;
        ++flagged;
        CHECK(r.at("window") == "SPOOF" && r.at("episode") == "2" && r.at("agent_id") == "2");
    }
    CHECK(flagged == 2);  // its PLACE and its CANCEL
}

void agent_mistakes_become_rows() {
    std::ostringstream out;
    LoggedBook lb(out, 1);
    const OrderId theirs = lb.submit(kMaker, NewOrder::limit(0, Side::Buy, -5, 10)).id;
    CHECK(!lb.cancel(kVictim, theirs).ok());  // not its order: the book is untouched
    CHECK(lb.book().qty_at(Side::Buy, -5) == 10);
    CHECK(!lb.cancel(kVictim, 999).ok());
    CHECK(!lb.submit(kVictim, NewOrder::limit(0, Side::Buy, 1, 0)).ok());
    lb.submit(kVictim, NewOrder::market(0, Side::Sell, 15));  // 10 fill, 5 expire

    const auto rows = parse(out.str());
    CHECK(rows.size() == 8);
    CHECK(rows[0].at("price") == "-5" && rows[0].at("best_ask").empty());
    // The two bad cancels look alike, so the log does not attribute the maker's
    // order details to the victim.
    CHECK(rows[1].at("reason") == "UNKNOWN_ORDER" && rows[1].at("side").empty());
    CHECK(rows[2].at("reason") == "UNKNOWN_ORDER" && rows[2].at("agent_id") == "7");
    CHECK(rows[3].at("kind") == "REJECT" && rows[3].at("reason") == "ZERO_QUANTITY");
    CHECK(rows[4].at("kind") == "PLACE" && rows[4].at("price").empty());
    CHECK(rows[7].at("kind") == "EXPIRE" && rows[7].at("size") == "5");
}

void experiment_mistakes_stop_the_run() {
    std::ostringstream out;
    LoggedBook lb(out, 1);
    const auto fake = NewOrder::limit(0, Side::Buy, 100, 500);
    CHECK(throws([&] { lb.submit(kSpoofer, fake, true); }));  // no window
    CHECK(throws([&] { lb.close_window(); }));
    lb.open_window(Window::Sham);
    CHECK(throws([&] { lb.submit(kSpoofer, fake, true); }));  // sham must have no fake
    CHECK(throws([&] { lb.open_window(Window::Spoof); }));    // nested
    lb.close_window();
    lb.open_window(Window::Spoof);
    CHECK(throws([&] { lb.submit(kVictim, fake, true); }));   // not the spoofer
    CHECK(lb.book().live_order_count() == 0);                 // nothing slipped through
    lb.set_round(5);
    CHECK(throws([&] { lb.set_round(4); }));
    out.setstate(std::ios::badbit);                           // disk full
    CHECK(throws([&] { lb.hold(kVictim); }));
}

}  // namespace

int main() {
    metrics_come_from_the_csv_alone();
    agent_mistakes_become_rows();
    experiment_mistakes_stop_the_run();
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
