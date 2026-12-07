#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <type_traits>
#include <utility>

namespace lowlat {

class Timer {
public:
    // The epoch is unspecified. Use differences to measure elapsed time.
    // Nanosecond units do not guarantee nanosecond resolution or accuracy.
    static std::uint64_t now_ns() noexcept {
        const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
        const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed);
        return static_cast<std::uint64_t>(nanoseconds.count());
    }
};

// Owns the callback and invokes it once on scope exit. Any objects the
// callback refers to must remain valid through that invocation.
template <typename Callback>
class ScopedTimer {
    static_assert(std::is_same_v<Callback, std::decay_t<Callback>>,
                  "ScopedTimer stores its callback by value");
    static_assert(std::is_nothrow_invocable_v<Callback&, std::uint64_t>,
                  "ScopedTimer requires a noexcept callback accepting elapsed nanoseconds");

public:
    template <typename F, std::enable_if_t<std::is_constructible_v<Callback, F&&>, int> = 0>
    explicit ScopedTimer(F&& callback) noexcept(std::is_nothrow_constructible_v<Callback, F&&>)
        : callback_(std::forward<F>(callback)), start_ns_(Timer::now_ns()) {}

    ~ScopedTimer() noexcept {
        std::invoke(callback_, Timer::now_ns() - start_ns_);
    }

    ScopedTimer(const ScopedTimer&) = delete;
    ScopedTimer& operator=(const ScopedTimer&) = delete;
    ScopedTimer(ScopedTimer&&) = delete;
    ScopedTimer& operator=(ScopedTimer&&) = delete;

private:
    // Member order keeps callback construction outside the measured interval.
    Callback callback_;
    std::uint64_t start_ns_;
};

template <typename F>
ScopedTimer(F&&) -> ScopedTimer<std::decay_t<F>>;

}  // namespace lowlat
