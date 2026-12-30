// types.hpp — foundation types for the matching engine.
//
// Implements SPEC.md §2 (domain model), §2.5 (results), and the parts of
// §5.1 (validation) that depend on nothing but the incoming order.
//
// Requires C++20 (std::span, designated initializers).
//
// This header has no dependencies on the book itself and is deliberately
// header-only and allocation-free: everything here is a POD or a constexpr
// function, so it costs nothing on the hot path.

#pragma once

#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

namespace lob {

// ---------------------------------------------------------------------------
// §2.1 Fundamental types
// ---------------------------------------------------------------------------

using OrderId = std::uint64_t;  // caller-assigned; must be unique among LIVE orders
using Price   = std::int64_t;   // INTEGER TICKS — see §2.2. Never a float.
using Qty     = std::uint64_t;  // integer units
using Seq     = std::uint64_t;  // engine-assigned arrival sequence, strictly monotonic

enum class Side : std::uint8_t { Buy, Sell };

enum class OrdType : std::uint8_t { Limit, Market };

enum class TimeInForce : std::uint8_t { GTC, IOC, FOK };

[[nodiscard]] constexpr Side opposite(Side s) noexcept {
    return s == Side::Buy ? Side::Sell : Side::Buy;
}

// ---------------------------------------------------------------------------
// §2.2 Price sentinels
//
// PRICE_INVALID is reserved as the "no price" marker carried by market orders.
// It is NOT a valid limit price. Valid limit prices are [PRICE_MIN, PRICE_MAX],
// which deliberately includes negative prices (WTI April 2020, European power).
//
// Market orders are internally represented as a limit at the extreme price so
// that the matching loop stays a single code path. That representation must
// never leak into the public API — see effective_limit() below.
// ---------------------------------------------------------------------------

inline constexpr Price PRICE_INVALID = std::numeric_limits<Price>::min();
inline constexpr Price PRICE_MIN     = std::numeric_limits<Price>::min() + 1;
inline constexpr Price PRICE_MAX     = std::numeric_limits<Price>::max();

[[nodiscard]] constexpr bool is_valid_limit_price(Price p) noexcept {
    return p != PRICE_INVALID;
}

// ---------------------------------------------------------------------------
// §2.3 Incoming order (the submit() input)
//
// Constructed through the factories below rather than by aggregate init, so a
// call site cannot accidentally build a market order carrying a price or a
// limit order without one. That whole class of RejectReason::InvalidPrice
// becomes unrepresentable at the source instead of merely detected.
// ---------------------------------------------------------------------------

struct NewOrder {
    OrderId     id    = 0;
    Side        side  = Side::Buy;
    OrdType     type  = OrdType::Limit;
    TimeInForce tif   = TimeInForce::GTC;
    Price       price = PRICE_INVALID;  // PRICE_INVALID iff type == Market
    Qty         qty   = 0;

    [[nodiscard]] static constexpr NewOrder
    limit(OrderId id, Side side, Price price, Qty qty,
          TimeInForce tif = TimeInForce::GTC) noexcept {
        return NewOrder{id, side, OrdType::Limit, tif, price, qty};
    }

    [[nodiscard]] static constexpr NewOrder
    market(OrderId id, Side side, Qty qty) noexcept {
        return NewOrder{id, side, OrdType::Market, TimeInForce::IOC,
                        PRICE_INVALID, qty};
    }

    [[nodiscard]] constexpr bool is_market() const noexcept {
        return type == OrdType::Market;
    }
};

// §4.4 — the price the matching loop actually uses.
// A market buy is a limit at +inf; a market sell is a limit at -inf.
[[nodiscard]] constexpr Price effective_limit(const NewOrder& o) noexcept {
    if (o.type == OrdType::Limit) return o.price;
    return o.side == Side::Buy ? PRICE_MAX : PRICE_MIN;
}

// §5.1 — GTC on a market order is meaningless; coerce to IOC rather than
// reject. There is no such thing as a resting market order (§4.4).
[[nodiscard]] constexpr TimeInForce effective_tif(const NewOrder& o) noexcept {
    if (o.type == OrdType::Market && o.tif == TimeInForce::GTC)
        return TimeInForce::IOC;
    return o.tif;
}

// §4.3 The crossing condition, in one place so it cannot drift between the
// match loop, the FOK pre-scan, and the tests.
//
// `aggressor_limit` is the effective limit of the incoming order;
// `resting_price` is the price of the book level being considered.
[[nodiscard]] constexpr bool crosses(Side aggressor_side, Price aggressor_limit,
                                     Price resting_price) noexcept {
    return aggressor_side == Side::Buy ? resting_price <= aggressor_limit
                                       : resting_price >= aggressor_limit;
}

// ---------------------------------------------------------------------------
// §6.2 Resting order — what actually lives in a price level's FIFO.
//
// Note what is absent: side and price are implied by which map and which level
// hold it, and type/tif are irrelevant once an order rests (only GTC limits
// ever rest). Storing them would waste 24 bytes per order in the structure the
// match loop walks most.
//
// 24 bytes. A std::list node adds two pointers -> 40, which most allocators
// round to 48. That per-order malloc is the tail-latency story in §9.4 and the
// thing the slab allocator in §10.2 removes.
// ---------------------------------------------------------------------------

struct RestingOrder {
    OrderId id        = 0;
    Seq     seq       = 0;  // arrival order; the time half of price-time priority
    Qty     remaining = 0;  // the ONLY mutable field after acceptance
};

static_assert(sizeof(RestingOrder) == 24, "unexpected padding in RestingOrder");

// ---------------------------------------------------------------------------
// §2.4 Trade
// ---------------------------------------------------------------------------

struct Trade {
    Seq     seq            = 0;
    Price   price          = PRICE_INVALID;  // ALWAYS the resting price (§4.2)
    Qty     qty            = 0;
    OrderId aggressor_id   = 0;              // took liquidity
    OrderId resting_id     = 0;              // provided liquidity
    Side    aggressor_side = Side::Buy;      // the trade sign; Buy == lifted the offer
};

// ---------------------------------------------------------------------------
// §2.5 Results
// ---------------------------------------------------------------------------

enum class Status : std::uint8_t {
    Accepted,        // resting on the book, possibly after a partial fill
    FilledComplete,  // fully filled; nothing rested
    Cancelled,       // remainder killed (IOC/FOK/Market), or an explicit cancel
    Rejected         // never entered the book
};

enum class RejectReason : std::uint8_t {
    None,
    DuplicateOrderId,
    ZeroQuantity,
    InvalidPrice,    // limit with no price, or market carrying one
    UnknownOrder,    // cancel of an ID not currently live (§5.4, §5.6)
    AlreadyComplete  // reserved; v1 never emits this (§5.4)
};

struct SubmitResult {
    Status       status = Status::Rejected;
    RejectReason reason = RejectReason::None;
    OrderId      id     = 0;

    Qty   filled_qty     = 0;
    Qty   remaining_qty  = 0;  // rested (Accepted) or killed (Cancelled)
    Price avg_fill_price = PRICE_INVALID;  // rounded; informational only

    // View into the engine's per-call trade buffer.
    //
    // INVALIDATED BY THE NEXT CALL to submit() or cancel(). Copy if you need to
    // retain. This is what keeps submit() allocation-free on the hot path; the
    // pybind11 layer copies at the boundary (§11.1).
    std::span<const Trade> trades{};

    [[nodiscard]] constexpr bool ok() const noexcept {
        return status != Status::Rejected;
    }

    [[nodiscard]] static constexpr SubmitResult reject(OrderId id,
                                                       RejectReason r) noexcept {
        return SubmitResult{.status = Status::Rejected, .reason = r, .id = id};
    }
};

// §5.1 — the validation that depends only on the order itself. The duplicate-ID
// check needs the live index and therefore lives in OrderBook::submit.
//
// A rejected order never consumes a Seq (test 26).
[[nodiscard]] constexpr RejectReason validate_new_order(const NewOrder& o) noexcept {
    if (o.qty == 0) return RejectReason::ZeroQuantity;
    if (o.type == OrdType::Limit && !is_valid_limit_price(o.price))
        return RejectReason::InvalidPrice;
    if (o.type == OrdType::Market && o.price != PRICE_INVALID)
        return RejectReason::InvalidPrice;
    return RejectReason::None;
}

// ---------------------------------------------------------------------------
// §11 Market data view
// ---------------------------------------------------------------------------

struct LevelView {
    Price         price       = PRICE_INVALID;
    Qty           qty         = 0;
    std::uint32_t order_count = 0;
};

// ---------------------------------------------------------------------------
// Debug / logging. Not on any hot path — used by test failure messages and the
// fuzzer's replay log (§8.3), where a readable trace is worth far more than the
// nanoseconds it costs.
// ---------------------------------------------------------------------------

[[nodiscard]] constexpr std::string_view to_string(Side s) noexcept {
    return s == Side::Buy ? "BUY" : "SELL";
}

[[nodiscard]] constexpr std::string_view to_string(OrdType t) noexcept {
    return t == OrdType::Limit ? "LIMIT" : "MARKET";
}

[[nodiscard]] constexpr std::string_view to_string(TimeInForce t) noexcept {
    switch (t) {
        case TimeInForce::GTC: return "GTC";
        case TimeInForce::IOC: return "IOC";
        case TimeInForce::FOK: return "FOK";
    }
    return "?";
}

[[nodiscard]] constexpr std::string_view to_string(Status s) noexcept {
    switch (s) {
        case Status::Accepted:       return "ACCEPTED";
        case Status::FilledComplete: return "FILLED";
        case Status::Cancelled:      return "CANCELLED";
        case Status::Rejected:       return "REJECTED";
    }
    return "?";
}

[[nodiscard]] constexpr std::string_view to_string(RejectReason r) noexcept {
    switch (r) {
        case RejectReason::None:             return "NONE";
        case RejectReason::DuplicateOrderId: return "DUPLICATE_ORDER_ID";
        case RejectReason::ZeroQuantity:     return "ZERO_QUANTITY";
        case RejectReason::InvalidPrice:     return "INVALID_PRICE";
        case RejectReason::UnknownOrder:     return "UNKNOWN_ORDER";
        case RejectReason::AlreadyComplete:  return "ALREADY_COMPLETE";
    }
    return "?";
}

}  // namespace lob
