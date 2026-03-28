#pragma once

/**
 * MatchingEngine.h — Asynchronous Order Processing Engine
 * ─────────────────────────────────────────────────────────
 * Architecture:
 *
 *   External threads (producers) → LockFreeQueue<OrderEvent>
 *                                          ↓
 *                           MatchingEngine::run() [single consumer thread]
 *                                          ↓
 *                               LimitOrderBook (single-threaded core)
 *                                          ↓
 *                        TradeCallback / execution reports
 *
 * Why single-threaded core + lock-free queue?
 *   • The order book itself has NO locks — all contention is eliminated
 *     by funnelling messages through a wait-free SPSC queue.
 *   • This is the same approach used by LMAX Disruptor and most exchange
 *     matching engines: serialise at the queue boundary, not inside the book.
 *
 * For MPSC (multiple producer threads), swap LockFreeQueue for a
 * multi-producer variant or use a sequencer pattern.
 */

#include "LockFreeQueue.h"
#include "OrderBook.h"
#include "Types.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <thread>
#include <variant>

namespace lob {

// ─── Tagged variant for all inbound order messages ────────────────────────
using OrderEvent = std::variant<NewOrderMsg, CancelOrderMsg, ModifyOrderMsg>;

// ─── Execution report sent back to external listeners ─────────────────────
struct ExecReport {
    OrderId     id;
    OrderStatus status;
    Quantity    filled_qty;
    Timestamp   timestamp;
};

// ─── MatchingEngine ───────────────────────────────────────────────────────
template <std::size_t MaxOrders   = 1'000'000,
          std::size_t QueueDepth  = 1 << 17>   // 131072 slots
class MatchingEngine {
public:
    using ExecCallback = std::function<void(const ExecReport&)>;

    explicit MatchingEngine(
            LimitOrderBook<MaxOrders>::TradeCallback trade_cb  = nullptr,
            ExecCallback                             exec_cb   = nullptr)
        : book_(std::move(trade_cb))
        , on_exec_(std::move(exec_cb))
    {}

    ~MatchingEngine() { stop(); }

    // Non-copyable
    MatchingEngine(const MatchingEngine&)            = delete;
    MatchingEngine& operator=(const MatchingEngine&) = delete;

    // ── Start the consumer loop in a dedicated thread ─────────────────
    void start() {
        running_.store(true, std::memory_order_release);
        worker_ = std::thread([this] { run(); });
    }

    // ── Stop gracefully: drain queue then join ─────────────────────────
    void stop() {
        running_.store(false, std::memory_order_release);
        if (worker_.joinable()) worker_.join();
    }

    // ── Producer API (thread-safe via lock-free queue) ─────────────────
    bool submit(const NewOrderMsg& msg) noexcept {
        ++submitted_;
        return queue_.push(OrderEvent{msg});
    }
    bool submit(const CancelOrderMsg& msg) noexcept {
        ++submitted_;
        return queue_.push(OrderEvent{msg});
    }
    bool submit(const ModifyOrderMsg& msg) noexcept {
        ++submitted_;
        return queue_.push(OrderEvent{msg});
    }

    // Busy-wait until the queue is empty (useful for benchmarks / shutdown)
    void flush() noexcept {
        while (!queue_.empty()) {
            std::this_thread::yield();
        }
        // Give the consumer one more spin to process the last batch
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    // ── Stats (approximate, relaxed atomics) ──────────────────────────
    [[nodiscard]] uint64_t submitted()     const noexcept { return submitted_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t processed()     const noexcept { return processed_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t total_trades()  const noexcept { return book_.total_trades(); }
    [[nodiscard]] uint64_t total_volume()  const noexcept { return book_.total_volume(); }
    [[nodiscard]] BBO      bbo()           const noexcept { return book_.best_bbo(); }

    // Direct book access (only safe from consumer thread or after stop())
    [[nodiscard]] LimitOrderBook<MaxOrders>& book() noexcept { return book_; }

private:
    // ── Consumer loop: runs in worker_ thread ─────────────────────────
    void run() noexcept {
        OrderEvent ev;

        while (running_.load(std::memory_order_acquire)) {
            // Spin until we get an event (busy-wait → lowest latency)
            if (!queue_.pop(ev)) {
                // Yield to prevent 100% CPU when idle
                std::this_thread::yield();
                continue;
            }
            dispatch(ev);
            ++processed_;
        }

        // Drain remaining events after stop()
        while (queue_.pop(ev)) {
            dispatch(ev);
            ++processed_;
        }
    }

    void dispatch(const OrderEvent& ev) noexcept {
        std::visit([this](const auto& msg) { handle(msg); }, ev);
    }

    void handle(const NewOrderMsg& msg) noexcept {
        book_.add_order(msg);
    }
    void handle(const CancelOrderMsg& msg) noexcept {
        book_.cancel_order(msg.id);
    }
    void handle(const ModifyOrderMsg& msg) noexcept {
        book_.modify_order(msg);
    }

    // ─── Members ───────────────────────────────────────────────────────
    LimitOrderBook<MaxOrders>              book_;
    LockFreeQueue<OrderEvent, QueueDepth>  queue_;
    ExecCallback                           on_exec_;
    std::thread                            worker_;

    alignas(CACHE_LINE) std::atomic<bool>     running_{false};
    alignas(CACHE_LINE) std::atomic<uint64_t> submitted_{0};
    alignas(CACHE_LINE) std::atomic<uint64_t> processed_{0};
};

// ─── Convenience typedef for typical use ─────────────────────────────────
using DefaultMatchingEngine = MatchingEngine<1'000'000, 1 << 17>;

} // namespace lob
