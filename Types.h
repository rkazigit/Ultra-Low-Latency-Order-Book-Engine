#pragma once

#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>

namespace lob {

// ─── Fundamental types ────────────────────────────────────────────────────
using OrderId    = uint64_t;
using Price      = int64_t;   // Fixed-point: actual price * PRICE_SCALE
using Quantity   = uint64_t;
using Timestamp  = uint64_t;  // nanoseconds since epoch

static constexpr Price    PRICE_SCALE     = 10'000;       // 4 decimal places
static constexpr Price    INVALID_PRICE   = std::numeric_limits<Price>::min();
static constexpr OrderId  INVALID_ORDER   = 0;
static constexpr Quantity INVALID_QTY     = 0;

// ─── Enumerations ─────────────────────────────────────────────────────────
enum class Side : uint8_t { Buy = 0, Sell = 1 };
enum class OrderType : uint8_t { Limit = 0, Market = 1 };
enum class TimeInForce : uint8_t { GTC = 0, IOC = 1, FOK = 2 };

enum class EventType : uint8_t {
    NewOrder    = 0,
    CancelOrder = 1,
    ModifyOrder = 2,
    Trade       = 3,
    BookUpdate  = 4,
};

enum class OrderStatus : uint8_t {
    New         = 0,
    PartialFill = 1,
    Filled      = 2,
    Cancelled   = 3,
    Rejected    = 4,
};

// ─── Core data structures ─────────────────────────────────────────────────

// Packed to fit more orders in a cache line (64 bytes)
struct alignas(64) Order {
    OrderId     id;            // 8 bytes
    Price       price;         // 8 bytes
    Quantity    qty;           // 8 bytes
    Quantity    filled_qty;    // 8 bytes
    Timestamp   timestamp;     // 8 bytes  (nanosecond priority)
    Side        side;          // 1 byte
    OrderType   type;          // 1 byte
    TimeInForce tif;           // 1 byte
    OrderStatus status;        // 1 byte
    uint32_t    _pad;          // 4 bytes padding → total 48 bytes

    // Intrusive doubly-linked list pointers for O(1) price-level traversal
    Order* prev{nullptr};      // 8 bytes
    Order* next{nullptr};      // 8 bytes
    // Total: 64 bytes — exactly one cache line

    [[nodiscard]] Quantity leaves_qty() const noexcept {
        return qty - filled_qty;
    }
    [[nodiscard]] bool is_active() const noexcept {
        return status == OrderStatus::New || status == OrderStatus::PartialFill;
    }
};
static_assert(sizeof(Order) == 64, "Order must be exactly one cache line");

// ─── Message types ────────────────────────────────────────────────────────
struct NewOrderMsg {
    OrderId     id;
    Price       price;
    Quantity    qty;
    Side        side;
    OrderType   type;
    TimeInForce tif;
    Timestamp   timestamp;
};

struct CancelOrderMsg {
    OrderId   id;
    Timestamp timestamp;
};

struct ModifyOrderMsg {
    OrderId   id;
    Price     new_price;
    Quantity  new_qty;
    Timestamp timestamp;
};

// ─── Execution report ─────────────────────────────────────────────────────
struct Trade {
    OrderId   aggressor_id;
    OrderId   passive_id;
    Price     price;
    Quantity  qty;
    Side      aggressor_side;
    Timestamp timestamp;
};

// ─── Top-of-book snapshot ─────────────────────────────────────────────────
struct BBO {
    Price    bid_price{INVALID_PRICE};
    Quantity bid_qty{0};
    Price    ask_price{INVALID_PRICE};
    Quantity ask_qty{0};
};

// ─── Helper: price to double ──────────────────────────────────────────────
[[nodiscard]] inline double to_double(Price p) noexcept {
    return static_cast<double>(p) / static_cast<double>(PRICE_SCALE);
}
[[nodiscard]] inline Price from_double(double p) noexcept {
    return static_cast<Price>(p * PRICE_SCALE + 0.5);
}

} // namespace lob
