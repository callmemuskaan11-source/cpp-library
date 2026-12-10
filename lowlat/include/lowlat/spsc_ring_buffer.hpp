#pragma once

#include <lowlat/common.hpp>

#include <atomic>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

namespace lowlat {

// Use one producer and one consumer. Stop and join (or otherwise synchronize
// with) both threads before destruction. Element operations may impose their
// own costs, including allocation or blocking.
template <typename T, std::size_t N>
class SpscRingBuffer {
    static_assert(N != 0 && (N & (N - 1)) == 0, "Capacity must be a nonzero power of two");
    static_assert(std::atomic<std::size_t>::is_always_lock_free,
                  "Queue indices must be lock-free");
    static_assert(std::is_nothrow_destructible_v<T>, "Element destruction must be noexcept");

public:
    SpscRingBuffer() noexcept = default;
    SpscRingBuffer(const SpscRingBuffer&) = delete;
    SpscRingBuffer& operator=(const SpscRingBuffer&) = delete;
    SpscRingBuffer(SpscRingBuffer&&) = delete;
    SpscRingBuffer& operator=(SpscRingBuffer&&) = delete;

    ~SpscRingBuffer() noexcept {
        // Shutdown synchronization makes both final indices visible.
        auto head = head_.load(std::memory_order_relaxed);
        const auto tail = tail_.load(std::memory_order_relaxed);
        for (; head != tail; ++head) {
            element_at(head)->~T();
        }
    }

    bool try_push(const T& value) noexcept(std::is_nothrow_copy_constructible_v<T>) {
        return push(value);
    }

    bool try_push(T&& value) noexcept(std::is_nothrow_move_constructible_v<T>) {
        return push(std::move(value));
    }

    bool try_pop(T& out) noexcept {
        static_assert(std::is_nothrow_move_assignable_v<T>,
                      "Pop requires nonthrowing move assignment");
        // Only the consumer writes head.
        const auto head = head_.load(std::memory_order_relaxed);
        // Acquire the producer's publication before accessing the element.
        const auto tail = tail_.load(std::memory_order_acquire);
        if (tail == head) {
            return false;
        }

        T* element = element_at(head);
        out = std::move(*element);
        element->~T();
        // Release the slot only after the consumer finishes destroying it.
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    // Both observers are approximate and must not be used for synchronization.
    std::size_t size_approx() const noexcept {
        // Relaxed loads suffice because the observer never accesses slots.
        const auto head = head_.load(std::memory_order_relaxed);
        const auto tail = tail_.load(std::memory_order_relaxed);
        // Unsigned subtraction handles wraparound. Mixed snapshots can exceed N.
        const auto size = tail - head;
        return size <= N ? size : N;
    }

    bool empty() const noexcept {
        return size_approx() == 0;
    }

private:
    struct Slot {
        alignas(T) std::byte storage[sizeof(T)];
    };

    template <typename U>
    bool push(U&& value) noexcept(std::is_nothrow_constructible_v<T, U&&>) {
        // Only the producer writes tail.
        const auto tail = tail_.load(std::memory_order_relaxed);
        // Acquire the consumer's release before reusing a slot.
        const auto head = head_.load(std::memory_order_acquire);
        if (tail - head == N) {
            return false;
        }

        ::new (slots_[tail & (N - 1)].storage) T(std::forward<U>(value));
        // Publish only after successful construction.
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    T* element_at(std::size_t index) noexcept {
        return std::launder(reinterpret_cast<T*>(slots_[index & (N - 1)].storage));
    }

    // The fallback array bound lets the capacity assertion diagnose N == 0.
    Slot slots_[N == 0 ? 1 : N];
    std::atomic<std::size_t> head_{0};
    std::atomic<std::size_t> tail_{0};
};

namespace detail {

// Reserve a full region per index using the project's assumed 64-byte line
// size. Hardware with a larger coherence line may still share these regions.
struct alignas(kCacheLine) SpscPaddedIndex {
    std::atomic<std::size_t> value{0};
};

static_assert(alignof(SpscPaddedIndex) == kCacheLine);
static_assert(sizeof(SpscPaddedIndex) == kCacheLine);
static_assert(std::is_standard_layout_v<SpscPaddedIndex>);
static_assert(offsetof(SpscPaddedIndex, value) == 0);

struct SpscPaddedIndices {
    SpscPaddedIndex head;
    SpscPaddedIndex tail;
};

static_assert(std::is_standard_layout_v<SpscPaddedIndices>);
static_assert(alignof(SpscPaddedIndices) == kCacheLine);
static_assert(sizeof(SpscPaddedIndices) == 2 * kCacheLine);
static_assert(offsetof(SpscPaddedIndices, head) == 0);
static_assert(offsetof(SpscPaddedIndices, tail) == kCacheLine);

}  // namespace detail

// Use one producer and one consumer. Stop and join (or otherwise synchronize
// with) both threads before destruction. Element operations may impose their
// own costs, including allocation or blocking.
template <typename T, std::size_t N>
class SpscRingBufferPadded {
    static_assert(N != 0 && (N & (N - 1)) == 0, "Capacity must be a nonzero power of two");
    static_assert(std::atomic<std::size_t>::is_always_lock_free,
                  "Queue indices must be lock-free");
    static_assert(std::is_nothrow_destructible_v<T>, "Element destruction must be noexcept");

public:
    SpscRingBufferPadded() noexcept = default;
    SpscRingBufferPadded(const SpscRingBufferPadded&) = delete;
    SpscRingBufferPadded& operator=(const SpscRingBufferPadded&) = delete;
    SpscRingBufferPadded(SpscRingBufferPadded&&) = delete;
    SpscRingBufferPadded& operator=(SpscRingBufferPadded&&) = delete;

    ~SpscRingBufferPadded() noexcept {
        // Shutdown synchronization makes both final indices visible.
        auto head = indices_.head.value.load(std::memory_order_relaxed);
        const auto tail = indices_.tail.value.load(std::memory_order_relaxed);
        for (; head != tail; ++head) {
            element_at(head)->~T();
        }
    }

    bool try_push(const T& value) noexcept(std::is_nothrow_copy_constructible_v<T>) {
        return push(value);
    }

    bool try_push(T&& value) noexcept(std::is_nothrow_move_constructible_v<T>) {
        return push(std::move(value));
    }

    bool try_pop(T& out) noexcept {
        static_assert(std::is_nothrow_move_assignable_v<T>,
                      "Pop requires nonthrowing move assignment");
        // Only the consumer writes head.
        const auto head = indices_.head.value.load(std::memory_order_relaxed);
        // Acquire the producer's publication before accessing the element.
        const auto tail = indices_.tail.value.load(std::memory_order_acquire);
        if (tail == head) {
            return false;
        }

        T* element = element_at(head);
        out = std::move(*element);
        element->~T();
        // Release the slot only after the consumer finishes destroying it.
        indices_.head.value.store(head + 1, std::memory_order_release);
        return true;
    }

    // Both observers are approximate and must not be used for synchronization.
    std::size_t size_approx() const noexcept {
        // Relaxed loads suffice because the observer never accesses slots.
        const auto head = indices_.head.value.load(std::memory_order_relaxed);
        const auto tail = indices_.tail.value.load(std::memory_order_relaxed);
        // Unsigned subtraction handles wraparound. Mixed snapshots can exceed N.
        const auto size = tail - head;
        return size <= N ? size : N;
    }

    bool empty() const noexcept {
        return size_approx() == 0;
    }

private:
    struct Slot {
        alignas(T) std::byte storage[sizeof(T)];
    };

    template <typename U>
    bool push(U&& value) noexcept(std::is_nothrow_constructible_v<T, U&&>) {
        // Only the producer writes tail.
        const auto tail = indices_.tail.value.load(std::memory_order_relaxed);
        // Acquire the consumer's release before reusing a slot.
        const auto head = indices_.head.value.load(std::memory_order_acquire);
        if (tail - head == N) {
            return false;
        }

        ::new (slots_[tail & (N - 1)].storage) T(std::forward<U>(value));
        // Publish only after successful construction.
        indices_.tail.value.store(tail + 1, std::memory_order_release);
        return true;
    }

    T* element_at(std::size_t index) noexcept {
        return std::launder(reinterpret_cast<T*>(slots_[index & (N - 1)].storage));
    }

    // The fallback array bound lets the capacity assertion diagnose N == 0.
    Slot slots_[N == 0 ? 1 : N];
    detail::SpscPaddedIndices indices_;
};

}  // namespace lowlat
