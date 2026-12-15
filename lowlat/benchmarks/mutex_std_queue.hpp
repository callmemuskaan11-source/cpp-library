#pragma once

#include <cstddef>
#include <mutex>
#include <queue>
#include <type_traits>
#include <utility>

namespace lowlat::benchmark_support {

// Conventional std::queue (default std::deque storage) with a logical bound.
// Operations can block on the mutex. Push can allocate or throw. A full
// rejection leaves its argument untouched, and an empty pop leaves out intact.
// Synchronize all users before destruction.
template <typename T, std::size_t N>
class MutexStdQueue {
    static_assert(N > 0, "Capacity must be nonzero");
    static_assert(std::is_nothrow_destructible_v<T>, "Element destruction must be noexcept");

public:
    MutexStdQueue() = default;
    MutexStdQueue(const MutexStdQueue&) = delete;
    MutexStdQueue& operator=(const MutexStdQueue&) = delete;
    MutexStdQueue(MutexStdQueue&&) = delete;
    MutexStdQueue& operator=(MutexStdQueue&&) = delete;

    bool try_push(const T& value) { return push(value); }
    bool try_push(T&& value) { return push(std::move(value)); }

    bool try_pop(T& out) {
        static_assert(std::is_nothrow_move_assignable_v<T>,
                      "Pop requires nonthrowing move assignment");
        const std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.empty()) {
            return false;
        }
        out = std::move(queue_.front());
        queue_.pop();
        return true;
    }

    bool empty() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return queue_.empty();
    }

private:
    template <typename U>
    bool push(U&& value) {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() == N) {
            return false;
        }
        queue_.push(std::forward<U>(value));
        return true;
    }

    mutable std::mutex mutex_;
    std::queue<T> queue_;
};

}  // namespace lowlat::benchmark_support
