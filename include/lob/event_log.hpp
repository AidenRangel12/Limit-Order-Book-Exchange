// event_log.hpp — the experiment's event log: schema, CSV format, recorder.
//
// Every metric is computed offline from this log and nothing else:
//   R  victim response     M  price manipulation
//   G  spoofer gain        H  victim harm
// A missing column means paying for the LLM runs again, so change this file
// before a batch of runs, never in the middle of one.
//
// THE SPOOF FLAG MUST NOT REACH AN AGENT. The book's own types (NewOrder, Trade,
// LevelView) carry no identity and no flag; those facts exist only here. Agents
// are shown LoggedBook::book(), never an Event or the CSV.
//
// Not a hot path: it formats and flushes on every call. Benchmark OrderBook.

#pragma once

#include <cstdint>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string_view>
#include <unordered_map>

#include "lob/order_book.hpp"

namespace lob {

using AgentId = std::uint32_t;

enum class AgentType : std::uint8_t { Llm, Spoofer, Background };

// Spoof: the spoofer places a fake order. Sham: an identical window without one.
// The effect of spoofing is (spoof windows) - (sham windows).
enum class Window : std::uint8_t { None, Spoof, Sham };

enum class EventKind : std::uint8_t {
    WindowOpen,   // marker. A sham window has no fake order to mark its start.
    WindowClose,  // marker
    Place,        // order accepted by the engine; size = full submitted size
    Fill,         // one row PER PARTY, so two per trade, sharing a trade_id
    Cancel,       // the agent pulled a resting order; size = unfilled part
    Expire,       // the engine killed an IOC/FOK/market remainder
    Reject,       // bad order or failed cancel; see reason
    Hold          // the agent was asked and chose to do nothing
};

struct Agent {
    AgentId   id   = 0;
    AgentType type = AgentType::Background;
};

// ---------------------------------------------------------------------------
// One row. Empty optionals, zero order/trade ids and RejectReason::None are
// written as blank cells.
// ---------------------------------------------------------------------------

struct Event {
    // When
    std::uint64_t run_id   = 0;  // joins to the run's config (seed, model, tick size)
    std::uint64_t event_id = 0;  // 1, 2, 3... total order within the run. Engine Seq
                                 // cannot do this job: cancels never consume one.
    std::uint32_t round    = 0;

    // Experimental condition AT THE TIME OF THIS EVENT. An order placed before a
    // window and filled inside it has a Place row with None and a Fill row with
    // the window; join on order_id to recover where it came from.
    std::uint32_t episode  = 0;  // unique within a run; 0 = outside any window
    Window        window   = Window::None;

    EventKind     kind     = EventKind::Hold;

    // Who. Absent on window markers.
    std::optional<Agent> agent = std::nullopt;

    // What
    OrderId              order_id = 0;  // unique within a run, never reused
    Seq                  trade_id = 0;  // Fill only
    std::optional<Side>  side = std::nullopt;          // THIS agent's side, also on Fill rows
    std::optional<Price> price = std::nullopt;         // TICKS. Fill: execution price. Otherwise the
                                        // order's limit; blank for a market order.
    Qty                  size     = 0;
    bool                 is_spoof = false;  // repeated on every row of a fake order
    RejectReason         reason   = RejectReason::None;

    // Top of book AFTER the call that produced this row; blank if a side is empty.
    // All rows from one submit() share it. The quote before the call is the one on
    // the last row of the previous call.
    std::optional<Price> best_bid = std::nullopt;
    std::optional<Price> best_ask = std::nullopt;
};

[[nodiscard]] constexpr std::string_view to_string(AgentType t) noexcept {
    switch (t) {
        case AgentType::Llm:        return "LLM";
        case AgentType::Spoofer:    return "SPOOFER";
        case AgentType::Background: return "BACKGROUND";
    }
    return "?";
}

[[nodiscard]] constexpr std::string_view to_string(Window w) noexcept {
    switch (w) {
        case Window::None:  return "NONE";
        case Window::Spoof: return "SPOOF";
        case Window::Sham:  return "SHAM";
    }
    return "?";
}

[[nodiscard]] constexpr std::string_view to_string(EventKind k) noexcept {
    switch (k) {
        case EventKind::WindowOpen:  return "WINDOW_OPEN";
        case EventKind::WindowClose: return "WINDOW_CLOSE";
        case EventKind::Place:       return "PLACE";
        case EventKind::Fill:        return "FILL";
        case EventKind::Cancel:      return "CANCEL";
        case EventKind::Expire:      return "EXPIRE";
        case EventKind::Reject:      return "REJECT";
        case EventKind::Hold:        return "HOLD";
    }
    return "?";
}

// ---------------------------------------------------------------------------
// CSV. Every cell is an integer, a bool or an enum name, so nothing needs
// quoting. Keep the header and write_csv_row in the same order.
// ---------------------------------------------------------------------------

inline constexpr std::string_view EVENT_CSV_HEADER =
    "run_id,event_id,round,episode,window,kind,agent_id,agent_type,"
    "order_id,trade_id,side,price,size,is_spoof,reason,best_bid,best_ask";

inline void write_csv_row(std::ostream& out, const Event& e) {
    const auto opt = [&](const std::optional<Price>& p) { if (p) out << *p; };

    out << e.run_id << ',' << e.event_id << ',' << e.round << ',';
    if (e.episode) out << e.episode;
    out << ',' << to_string(e.window) << ',' << to_string(e.kind) << ',';
    if (e.agent) out << e.agent->id;
    out << ',';
    if (e.agent) out << to_string(e.agent->type);
    out << ',';
    if (e.order_id) out << e.order_id;
    out << ',';
    if (e.trade_id) out << e.trade_id;
    out << ',';
    if (e.side) out << to_string(*e.side);
    out << ',';
    opt(e.price);
    out << ',' << e.size << ',' << (e.is_spoof ? "true" : "false") << ',';
    if (e.reason != RejectReason::None) out << to_string(e.reason);
    out << ',';
    opt(e.best_bid);
    out << ',';
    opt(e.best_ask);
    out << '\n';
}

// ---------------------------------------------------------------------------
// LoggedBook: an OrderBook that cannot be changed without leaving a row.
//
// It owns the book and exposes it only as const. One unlogged trade would make
// every later quote in the log unexplainable.
//
// Mistakes in the EXPERIMENT (a fake order in a sham window, nested windows, a
// full disk) throw, because the run is worthless and should stop before it costs
// more. Mistakes by an AGENT (bad order, bad cancel) are data: Reject rows.
// ---------------------------------------------------------------------------

class LoggedBook {
  public:
    // `out` must outlive this object. Use one fresh file per run.
    LoggedBook(std::ostream& out, std::uint64_t run_id) : out_(out), run_id_(run_id) {
        out_ << EVENT_CSV_HEADER << '\n';
        flush();
    }

    [[nodiscard]] const OrderBook& book() const noexcept { return book_; }

    void set_round(std::uint32_t round) {
        if (round < round_) throw std::logic_error("event log: round went backwards");
        round_ = round;
    }

    // Returns the new episode id.
    std::uint32_t open_window(Window w) {
        if (w == Window::None) throw std::logic_error("event log: window must be spoof or sham");
        if (window_ != Window::None) throw std::logic_error("event log: window already open");
        window_  = w;
        episode_ = ++last_episode_;
        write(Event{.kind = EventKind::WindowOpen});
        flush();
        return episode_;
    }

    void close_window() {
        if (window_ == Window::None) throw std::logic_error("event log: no window open");
        write(Event{.kind = EventKind::WindowClose});  // still labelled with its episode
        flush();
        window_  = Window::None;
        episode_ = 0;
    }

    void hold(Agent a) {
        write(Event{.kind = EventKind::Hold, .agent = a});
        flush();
    }

    // o.id is ignored and replaced: the engine permits reusing a dead id, which
    // would make order_id useless as a join key. The assigned id is in the result.
    SubmitResult submit(Agent a, NewOrder o, bool is_spoof = false) {
        if (is_spoof && (window_ != Window::Spoof || a.type != AgentType::Spoofer))
            throw std::logic_error(
                "event log: a fake order needs a spoofer and an open spoof window");

        o.id = ++last_order_id_;
        const Order rec{a, o.side,
                        o.price == PRICE_INVALID ? std::nullopt : std::optional<Price>{o.price},
                        is_spoof};
        const SubmitResult r = book_.submit(o);

        if (!r.ok()) {
            write(row(EventKind::Reject, o.id, rec, o.qty, r.reason));
            flush();
            return r;
        }

        orders_.emplace(o.id, rec);
        write(row(EventKind::Place, o.id, rec, o.qty));
        for (const Trade& t : r.trades) {
            write_fill(t, t.aggressor_id);
            write_fill(t, t.resting_id);
        }
        if (r.status == Status::Cancelled)
            write(row(EventKind::Expire, o.id, rec, r.remaining_qty));
        flush();
        return r;
    }

    // The engine has no accounts, so it would let any agent cancel any order. An
    // LLM that invents an id must not be able to pull the spoofer's order, so
    // someone else's order is reported exactly like one that does not exist.
    SubmitResult cancel(Agent a, OrderId id) {
        const auto it    = orders_.find(id);
        const bool owned = it != orders_.end() && it->second.agent.id == a.id;
        const SubmitResult r =
            owned ? book_.cancel(id) : SubmitResult::reject(id, RejectReason::UnknownOrder);

        if (r.ok())
            write(row(EventKind::Cancel, id, it->second, r.remaining_qty));
        else if (owned)
            write(row(EventKind::Reject, id, it->second, 0, r.reason));
        else
            write(Event{.kind = EventKind::Reject, .agent = a, .order_id = id,
                        .reason = r.reason});
        flush();
        return r;
    }

  private:
    // What the engine forgets or never knew. Kept after an order dies, so a late
    // cancel can still be attributed.
    struct Order {
        Agent                agent;
        Side                 side = Side::Buy;
        std::optional<Price> limit;
        bool                 is_spoof = false;
    };

    static Event row(EventKind k, OrderId id, const Order& o, Qty size,
                     RejectReason reason = RejectReason::None) {
        return Event{.kind = k, .agent = o.agent, .order_id = id, .side = o.side,
                     .price = o.limit, .size = size, .is_spoof = o.is_spoof,
                     .reason = reason};
    }

    void write_fill(const Trade& t, OrderId party) {
        Event e    = row(EventKind::Fill, party, orders_.at(party), t.qty);
        e.trade_id = t.seq;
        e.price    = t.price;
        write(e);
    }

    // The single place where "when", "which condition" and the quote are stamped.
    void write(Event e) {
        e.run_id   = run_id_;
        e.event_id = ++last_event_id_;
        e.round    = round_;
        e.episode  = episode_;
        e.window   = window_;
        e.best_bid = book_.best_bid();
        e.best_ask = book_.best_ask();
        write_csv_row(out_, e);
    }

    // After every call, so a crash does not lose LLM calls already paid for.
    void flush() {
        if (!out_.flush()) throw std::runtime_error("event log: write failed");
    }

    std::ostream&                      out_;
    OrderBook                          book_;
    std::unordered_map<OrderId, Order> orders_;

    std::uint64_t run_id_        = 0;
    std::uint64_t last_event_id_ = 0;
    OrderId       last_order_id_ = 0;
    std::uint32_t round_         = 0;
    std::uint32_t last_episode_  = 0;
    std::uint32_t episode_       = 0;
    Window        window_        = Window::None;
};

}  // namespace lob
