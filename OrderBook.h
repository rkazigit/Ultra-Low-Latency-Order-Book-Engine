#pragma once

/**
 * OrderBook.h — Ultra-Low Latency Limit Order Book
 * ──────────────────────────────────────────────────
 * Data structures:
 *
 *   Price levels  : std::map<Price, PriceLevel>
 *                   • Bids: descending  (max → best bid)
 *                   • Asks: ascending   (min → best ask)
 *                   • O(log N) insertion of NEW price levels (rare)
 *                   • O(1) access to best bid/ask via begin()
 *
 *   Order lookup  : std::unordered_map<OrderId, Order*>
 *                   • O(1) average cancel / modify by order ID
 *
 *   Per price lvl : intrusive doubly-linked list of Orders
 *                   • O(1) insertion (append) and removal (pointer swap)
 *                   • Time priority maintained by append order
 *
 *   Memory        : MemoryPool<Order> — no heap fragmentation
 */

#include "MemoryPool.h"
#include "Types.h"

#include <cstdint>
#include <functional>
#include <map>
#include <unordered_map>
#include <vector>

namespace lob {

// ─── Price Level ──────────────────────────────────────────────────────────
// Intrusive doubly-linked list head + aggregate quantity.
struct PriceLevel {
    Price    price{INVALID_PRICE};
    Quantity total_qty{0};

    Order* head{nullptr};  // front of queue (oldest = highest priority)
    Order* tail{nullptr};  // back  of queue (newest)

    // ── O(1) append at tail (preserves time priority) ─────────────────
    void push_back(Order* o) noexcept {
        o->prev = tail;
        o->next = nullptr;
        if (tail) tail->next = o; else head = o;
        tail = o;
        total_qty += o->qty;
    }

    // ── O(1) remove any node via pointer swap ─────────────────────────
    void remove(Order* o) noexcept {
        if (o->prev) o->prev->next = o->next; else head = o->next;
        if (o->next) o->next->prev = o->prev; else tail = o->prev;
        o->prev = o->next = nullptr;
        total_qty -= o->leaves_qty();
    }

    // ── Partially fill the front order ────────────────────────────────
    // Returns true if the order is now fully filled and should be removed.
    bool fill_front(Quantity qty) noexcept {
        Order* o = head;
        o->filled_qty += qty;
        total_qty     -= qty;
        if (o->filled_qty >= o->qty) {
            o->status = OrderStatus::Filled;
            return true;
        }
        o->status = OrderStatus::PartialFill;
        return false;
    }

    [[nodiscard]] bool empty() const noexcept { return head == nullptr; }
};

// ─── Limit Order Book ─────────────────────────────────────────────────────
template <std::size_t MaxOrders = 1'000'000>
class LimitOrderBook {
public:
    using TradeCallback = std::function<void(const Trade&)>;

    explicit LimitOrderBook(TradeCallback cb = nullptr)
        : on_trade_(std::move(cb)) {}

    // ─── Public interface ──────────────────────────────────────────────

    // Add a new limit order.  Returns false if rejected.
    bool add_order(const NewOrderMsg& msg) {
        if (__builtin_expect(msg.qty == 0, 0)) return false;
        if (__builtin_expect(pool_.available() == 0, 0)) return false;

        // Allocate from pool (no heap allocation)
        Order* o = pool_.alloc();
        o->id         = msg.id;
        o->price      = msg.price;
        o->qty        = msg.qty;
        o->filled_qty = 0;
        o->timestamp  = msg.timestamp;
        o->side       = msg.side;
        o->type       = msg.type;
        o->tif        = msg.tif;
        o->status     = OrderStatus::New;
        o->prev = o->next = nullptr;

        // Register for O(1) cancel
        order_map_[msg.id] = o;

        if (msg.type == OrderType::Market) {
            match_market(o);
            if (o->is_active()) cancel_order_internal(o); // IOC semantics
        } else {
            match_limit(o);
            if (o->is_active() && msg.tif == TimeInForce::IOC) {
                cancel_order_internal(o);
            } else if (o->is_active()) {
                insert_into_book(o);
            }
        }
        return true;
    }

    // Cancel an existing resting order.  Returns false if not found.
    bool cancel_order(OrderId id) noexcept {
        auto it = order_map_.find(id);
        if (it == order_map_.end()) return false;
        Order* o = it->second;
        if (!o->is_active()) return false;
        cancel_order_internal(o);
        return true;
    }

    // Modify price and/or quantity (cancel-and-reinsert preserves time priority rules).
    bool modify_order(const ModifyOrderMsg& msg) {
        auto it = order_map_.find(msg.id);
        if (it == order_map_.end()) return false;
        Order* o = it->second;
        if (!o->is_active()) return false;

        // Save attributes
        const Side      side = o->side;
        const OrderType type = o->type;
        const TimeInForce tif = o->tif;

        cancel_order_internal(o); // removes from book, frees order
        order_map_.erase(msg.id);

        // Re-submit as a new order with same ID but new price/qty
        NewOrderMsg new_msg{
            .id        = msg.id,
            .price     = msg.new_price,
            .qty       = msg.new_qty,
            .side      = side,
            .type      = type,
            .tif       = tif,
            .timestamp = msg.timestamp,
        };
        return add_order(new_msg);
    }

    // ─── Queries ───────────────────────────────────────────────────────

    [[nodiscard]] BBO best_bbo() const noexcept {
        BBO bbo;
        if (!bids_.empty()) {
            const auto& [price, lvl] = *bids_.begin();
            bbo.bid_price = price;
            bbo.bid_qty   = lvl.total_qty;
        }
        if (!asks_.empty()) {
            const auto& [price, lvl] = *asks_.begin();
            bbo.ask_price = price;
            bbo.ask_qty   = lvl.total_qty;
        }
        return bbo;
    }

    [[nodiscard]] std::size_t order_count()  const noexcept { return order_map_.size(); }
    [[nodiscard]] std::size_t bid_levels()   const noexcept { return bids_.size(); }
    [[nodiscard]] std::size_t ask_levels()   const noexcept { return asks_.size(); }
    [[nodiscard]] uint64_t    total_trades() const noexcept { return total_trades_; }
    [[nodiscard]] Quantity    total_volume() const noexcept { return total_volume_; }

    // Depth snapshot: up to N levels
    [[nodiscard]] std::vector<std::pair<Price, Quantity>>
    bid_depth(std::size_t n = 5) const {
        std::vector<std::pair<Price, Quantity>> out;
        out.reserve(n);
        for (auto it = bids_.begin(); it != bids_.end() && out.size() < n; ++it) {
            out.emplace_back(it->first, it->second.total_qty);
        }
        return out;
    }

    [[nodiscard]] std::vector<std::pair<Price, Quantity>>
    ask_depth(std::size_t n = 5) const {
        std::vector<std::pair<Price, Quantity>> out;
        out.reserve(n);
        for (auto it = asks_.begin(); it != asks_.end() && out.size() < n; ++it) {
            out.emplace_back(it->first, it->second.total_qty);
        }
        return out;
    }

private:
    // ─── Internal matching ─────────────────────────────────────────────

    // Limit order: match against opposite side at crossing prices.
    void match_limit(Order* aggressor) noexcept {
        if (aggressor->side == Side::Buy) {
            // Aggressor buys → match against asks (ascending: cheapest first)
            while (aggressor->leaves_qty() > 0 && !asks_.empty()) {
                auto it = asks_.begin();
                if (it->first > aggressor->price) break; // No more crossing prices
                execute_against_level(aggressor, it->second, it);
                if (it->second.empty()) asks_.erase(it);
            }
        } else {
            // Aggressor sells → match against bids (descending: highest first)
            while (aggressor->leaves_qty() > 0 && !bids_.empty()) {
                auto it = bids_.begin();
                if (it->first < aggressor->price) break;
                execute_against_level(aggressor, it->second, it);
                if (it->second.empty()) bids_.erase(it);
            }
        }
    }

    // Market order: sweep opposite side with no price constraint.
    void match_market(Order* aggressor) noexcept {
        if (aggressor->side == Side::Buy) {
            while (aggressor->leaves_qty() > 0 && !asks_.empty()) {
                auto it = asks_.begin();
                execute_against_level(aggressor, it->second, it);
                if (it->second.empty()) asks_.erase(it);
            }
        } else {
            while (aggressor->leaves_qty() > 0 && !bids_.empty()) {
                auto it = bids_.begin();
                execute_against_level(aggressor, it->second, it);
                if (it->second.empty()) bids_.erase(it);
            }
        }
    }

    // Execute aggressor against all resting orders in a price level.
    template <typename MapIt>
    void execute_against_level(Order* aggressor, PriceLevel& lvl,
                                MapIt /*hint*/) noexcept {
        while (!lvl.empty() && aggressor->leaves_qty() > 0) {
            Order* passive = lvl.head;
            const Quantity trade_qty =
                std::min(aggressor->leaves_qty(), passive->leaves_qty());

            // Fill both sides
            aggressor->filled_qty += trade_qty;
            if (aggressor->filled_qty >= aggressor->qty)
                aggressor->status = OrderStatus::Filled;
            else
                aggressor->status = OrderStatus::PartialFill;

            const bool passive_done = lvl.fill_front(trade_qty);

            // Emit trade
            if (on_trade_) {
                on_trade_(Trade{
                    .aggressor_id   = aggressor->id,
                    .passive_id     = passive->id,
                    .price          = passive->price,
                    .qty            = trade_qty,
                    .aggressor_side = aggressor->side,
                    .timestamp      = aggressor->timestamp,
                });
            }

            ++total_trades_;
            total_volume_ += trade_qty;

            if (passive_done) {
                lvl.remove(passive);
                passive->status = OrderStatus::Filled;
                order_map_.erase(passive->id);
                pool_.dealloc(passive);
            }
        }
    }

    // ─── Book management ───────────────────────────────────────────────

    void insert_into_book(Order* o) noexcept {
        if (o->side == Side::Buy) {
            auto& lvl   = bids_[o->price];
            lvl.price   = o->price;
            lvl.push_back(o);
        } else {
            auto& lvl   = asks_[o->price];
            lvl.price   = o->price;
            lvl.push_back(o);
        }
    }

    void cancel_order_internal(Order* o) noexcept {
        o->status = OrderStatus::Cancelled;

        if (o->side == Side::Buy) {
            auto it = bids_.find(o->price);
            if (it != bids_.end()) {
                it->second.remove(o);
                if (it->second.empty()) bids_.erase(it);
            }
        } else {
            auto it = asks_.find(o->price);
            if (it != asks_.end()) {
                it->second.remove(o);
                if (it->second.empty()) asks_.erase(it);
            }
        }

        order_map_.erase(o->id);
        pool_.dealloc(o);
    }

    // ─── Data members ──────────────────────────────────────────────────

    // Bid side: descending price order (std::greater → highest price = begin())
    std::map<Price, PriceLevel, std::greater<Price>> bids_;
    // Ask side: ascending price order (default less → lowest price = begin())
    std::map<Price, PriceLevel>                      asks_;

    // O(1) order lookup by ID
    std::unordered_map<OrderId, Order*> order_map_;

    // Memory pool — all Order objects live here
    MemoryPool<Order, MaxOrders> pool_;

    // Callbacks
    TradeCallback on_trade_;

    // Stats
    uint64_t total_trades_{0};
    Quantity total_volume_{0};
};

} // namespace lob
