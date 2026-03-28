#pragma once

/**
 * LockFreeQueue.h — Single-Producer / Single-Consumer ring buffer
 * ────────────────────────────────────────────────────────────────
 * Based on Dmitry Vyukov's classic SPSC design.
 *
 * Properties:
 *   • Wait-free push and pop (no CAS loops)
 *   • Cache-line padded head/tail to eliminate false sharing
 *   • Power-of-two capacity for branchless index masking
 *   • All atomic operations use acquire/release — no seq_cst overhead
 *
 * Usage:
 *   LockFreeQueue<MyMsg, 4096> q;
 *   q.push(msg);       // producer thread
 *   MyMsg m; q.pop(m); // consumer thread
 */

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <new>          // std::hardware_destructive_interference_size
#include <optional>

namespace lob {

// Fallback if the compiler doesn't define this
#ifdef __cpp_lib_hardware_interference_size
    static constexpr std::size_t CACHE_LINE =
        std::hardware_destructive_interference_size;
#else
    static constexpr std::size_t CACHE_LINE = 64;
#endif

template <typename T, std::size_t Capacity>
class LockFreeQueue {
    static_assert((Capacity & (Capacity - 1)) == 0,
                  "Capacity must be a power of two");

public:
    LockFreeQueue()  = default;
    ~LockFreeQueue() = default;

    // Non-copyable, non-movable
    LockFreeQueue(const LockFreeQueue&)            = delete;
    LockFreeQueue& operator=(const LockFreeQueue&) = delete;

    // ── Producer: push one item ────────────────────────────────────────
    // Returns false if queue is full (non-blocking).
    [[nodiscard]] bool push(const T& val) noexcept {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        const std::size_t next = (head + 1) & MASK;

        // Full?
        if (__builtin_expect(next == tail_.load(std::memory_order_acquire), 0)) {
            return false;
        }

        buffer_[head] = val;
        head_.store(next, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool push(T&& val) noexcept {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        const std::size_t next = (head + 1) & MASK;

        if (__builtin_expect(next == tail_.load(std::memory_order_acquire), 0)) {
            return false;
        }

        buffer_[head] = std::move(val);
        head_.store(next, std::memory_order_release);
        return true;
    }

    // ── Consumer: pop one item ─────────────────────────────────────────
    // Returns false if queue is empty (non-blocking).
    [[nodiscard]] bool pop(T& out) noexcept {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);

        // Empty?
        if (__builtin_expect(tail == head_.load(std::memory_order_acquire), 0)) {
            return false;
        }

        out = std::move(buffer_[tail]);
        tail_.store((tail + 1) & MASK, std::memory_order_release);
        return true;
    }

    [[nodiscard]] std::optional<T> pop() noexcept {
        T val{};
        if (pop(val)) return val;
        return std::nullopt;
    }

    // ── Introspection (approximate — races are benign for monitoring) ──
    [[nodiscard]] bool   empty()    const noexcept {
        return head_.load(std::memory_order_acquire) ==
               tail_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::size_t size() const noexcept {
        const std::size_t h = head_.load(std::memory_order_acquire);
        const std::size_t t = tail_.load(std::memory_order_acquire);
        return (h - t + Capacity) & MASK;
    }
    [[nodiscard]] static constexpr std::size_t capacity() noexcept {
        return Capacity - 1; // one slot always reserved to distinguish full/empty
    }

private:
    static constexpr std::size_t MASK = Capacity - 1;

    // Pad head and tail to separate cache lines → no false sharing
    alignas(CACHE_LINE) std::atomic<std::size_t> head_{0};
    alignas(CACHE_LINE) std::atomic<std::size_t> tail_{0};

    // Ring buffer — placed after atomics to avoid padding issues
    alignas(CACHE_LINE) T buffer_[Capacity];
};

} // namespace lob
