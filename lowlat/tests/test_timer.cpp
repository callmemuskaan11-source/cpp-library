#include <lowlat/timer.hpp>

#include <chrono>
#include <cstdint>
#include <thread>
#include <type_traits>

#include <gtest/gtest.h>

static_assert(std::is_same_v<decltype(lowlat::Timer::now_ns()), std::uint64_t>);
static_assert(noexcept(lowlat::Timer::now_ns()));

TEST(TimerTest, TimestampsNeverDecrease) {
    auto previous = lowlat::Timer::now_ns();
    for (int read = 1; read < 100'000; ++read) {
        const auto current = lowlat::Timer::now_ns();
        ASSERT_GE(current, previous) << "Timer read " << read + 1;
        previous = current;
    }
}

TEST(TimerTest, MeasuresAtLeastTheRequestedSleep) {
    constexpr auto sleep_duration = std::chrono::milliseconds{10};
    constexpr auto minimum_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(sleep_duration).count();

    const auto start = lowlat::Timer::now_ns();
    std::this_thread::sleep_for(sleep_duration);
    const auto end = lowlat::Timer::now_ns();

    ASSERT_GE(end, start);
    EXPECT_GE(end - start, static_cast<std::uint64_t>(minimum_ns));
}
