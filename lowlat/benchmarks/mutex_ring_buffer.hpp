#pragma once

#include <cstddef>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>

namespace lowlat::benchmark_support {

// Benchmark reference with fixed inline storage and no explicit heap allocation.
// Operations may wait to acquire the mutex, and contention may enter the OS.
// Push and pop return false when the protected queue is full or empty,
// respectively. Element operations may impose their own costs. Callers must
// stop and synchronize all workers before destroying the queue.
template <typename T, std::size_t N>
class MutexRingBuffer {
    static_assert(N != 0 && (N & (N - 1)) == 0, "Capacity must be a nonzero power of two");
    static_assert(std::is_nothrow_destructible_v<T>, "Element destruction must be noexcept");

public:
    MutexRingBuffer() = default;
    MutexRingBuffer(const MutexRingBuffer&) = delete;
    MutexRingBuffer& operator=(const MutexRingBuffer&) = delete;
    MutexRingBuffer(MutexRingBuffer&&) = delete;
    MutexRingBuffer& operator=(MutexRingBuffer&&) = delete;

    ~MutexRingBuffer() noexcept {
        for (; head_ != tail_; ++head_) {
            element_at(head_)->~T();
        }
    }

    bool try_push(const T& value) {
        return push(value);
    }

    // A throwing move constructor can modify its source before throwing.
    bool try_push(T&& value) {
        return push(std::move(value));
    }

    bool try_pop(T& out) {
        static_assert(std::is_nothrow_move_assignable_v<T>,
                      "Pop requires nonthrowing move assignment");
        const std::lock_guard<std::mutex> lock(mutex_);
        if (tail_ == head_) {
            return false;
        }

        T* element = element_at(head_);
        out = std::move(*element);
        element->~T();
        ++head_;
        return true;
    }

    // These snapshots are consistent while locked and can become stale on return.
    std::size_t size_approx() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return tail_ - head_;
    }

    bool empty() const {
        return size_approx() == 0;
    }

private:
    struct Slot {
        alignas(T) std::byte storage[sizeof(T)];
    };

    template <typename U>
    bool push(U&& value) {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (tail_ - head_ == N) {
            return false;
        }

        ::new (slots_[tail_ & (N - 1)].storage) T(std::forward<U>(value));
        ++tail_;
        return true;
    }

    T* element_at(std::size_t index) noexcept {
        return std::launder(reinterpret_cast<T*>(slots_[index & (N - 1)].storage));
    }

    // Use a valid array bound so N == 0 is diagnosed by the capacity assertion.
    Slot slots_[N == 0 ? 1 : N];
    mutable std::mutex mutex_;
    std::size_t head_ = 0;
    std::size_t tail_ = 0;
};

}  // namespace lowlat::benchmark_support
