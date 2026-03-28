#pragma once

/**
 * MemoryPool.h — Cache-friendly slab allocator
 * ─────────────────────────────────────────────
 * Pre-allocates a contiguous block of T objects so that:
 *   1. malloc()/new overhead is paid once at startup
 *   2. Objects live in adjacent cache lines → prefetcher-friendly
 *   3. alloc() / dealloc() are O(1) via a free-list stack
 *
 * Template parameter Alignment ensures objects start on cache-line
 * boundaries (typically 64 bytes).
 */

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <stdexcept>
#include <vector>

namespace lob {

template <typename T, std::size_t Capacity,
          std::size_t Alignment = alignof(T)>
class MemoryPool {
public:
    static_assert(Capacity > 0, "Capacity must be positive");
    static_assert((Alignment & (Alignment - 1)) == 0,
                  "Alignment must be a power of two");

    MemoryPool() {
        // Allocate the slab with correct alignment
        slab_ = static_cast<T*>(
            ::operator new(Capacity * sizeof(T),
                           std::align_val_t{Alignment}));

        // Initialise free-list (push all indices in reverse)
        free_list_.reserve(Capacity);
        for (std::size_t i = Capacity; i-- > 0;) {
            free_list_.push_back(i);
        }
    }

    ~MemoryPool() noexcept {
        // Destroy any live objects — we track them via alive_
        for (std::size_t i = 0; i < Capacity; ++i) {
            if (alive_[i]) {
                slab_[i].~T();
            }
        }
        ::operator delete(slab_, std::align_val_t{Alignment});
    }

    // Non-copyable, non-movable (pointers into slab must remain stable)
    MemoryPool(const MemoryPool&)            = delete;
    MemoryPool& operator=(const MemoryPool&) = delete;
    MemoryPool(MemoryPool&&)                 = delete;
    MemoryPool& operator=(MemoryPool&&)      = delete;

    // ── Allocate and construct ─────────────────────────────────────────
    template <typename... Args>
    [[nodiscard]] T* alloc(Args&&... args) {
        if (__builtin_expect(free_list_.empty(), 0)) {
            throw std::bad_alloc{};
        }
        const std::size_t idx = free_list_.back();
        free_list_.pop_back();

        T* obj = ::new (static_cast<void*>(&slab_[idx]))
                     T(std::forward<Args>(args)...);
        alive_[idx] = true;
        return obj;
    }

    // ── Destroy and return to pool ─────────────────────────────────────
    void dealloc(T* obj) noexcept {
        assert(obj != nullptr);
        const std::size_t idx =
            static_cast<std::size_t>(obj - slab_);
        assert(idx < Capacity && alive_[idx]);

        obj->~T();
        alive_[idx] = false;
        free_list_.push_back(idx);
    }

    // ── Introspection ──────────────────────────────────────────────────
    [[nodiscard]] std::size_t capacity()  const noexcept { return Capacity; }
    [[nodiscard]] std::size_t available() const noexcept { return free_list_.size(); }
    [[nodiscard]] std::size_t in_use()    const noexcept { return Capacity - free_list_.size(); }

private:
    T*                     slab_{nullptr};
    std::vector<std::size_t> free_list_;
    std::array<bool, Capacity> alive_{};
};

} // namespace lob
