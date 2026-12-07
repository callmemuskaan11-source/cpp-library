#include <lowlat/timer.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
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

using ScopedTimerType = lowlat::ScopedTimer<void (*)(std::uint64_t) noexcept>;
static_assert(!std::is_copy_constructible_v<ScopedTimerType>);
static_assert(!std::is_copy_assignable_v<ScopedTimerType>);
static_assert(!std::is_move_constructible_v<ScopedTimerType>);
static_assert(!std::is_move_assignable_v<ScopedTimerType>);
static_assert(std::is_nothrow_destructible_v<ScopedTimerType>);

TEST(ScopedTimerTest, InvokesCallbackOnceAtScopeExit) {
    int calls = 0;
    auto callback = [&calls](std::uint64_t) noexcept { ++calls; };
    {
        lowlat::ScopedTimer timer{callback};
        EXPECT_EQ(calls, 0);
    }
    EXPECT_EQ(calls, 1);
}

TEST(ScopedTimerTest, MeasuresAtLeastTheRequestedSleep) {
    constexpr auto sleep_duration = std::chrono::milliseconds{10};
    constexpr auto minimum_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(sleep_duration).count();
    std::uint64_t elapsed_ns = 0;
    {
        lowlat::ScopedTimer timer{
            [&elapsed_ns](std::uint64_t ns) noexcept { elapsed_ns = ns; }};
        std::this_thread::sleep_for(sleep_duration);
    }
    EXPECT_GE(elapsed_ns, static_cast<std::uint64_t>(minimum_ns));
}

TEST(ScopedTimerTest, InvokesCallbackOnEarlyReturn) {
    int calls = 0;
    const auto run = [&calls](bool early_return) {
        lowlat::ScopedTimer timer{[&calls](std::uint64_t) noexcept { ++calls; }};
        if (early_return) {
            return;
        }
        ADD_FAILURE() << "Expected to return early";
    };
    run(true);
    EXPECT_EQ(calls, 1);
}

TEST(ScopedTimerTest, InvokesCallbackDuringStackUnwinding) {
    struct TestException {};
    int calls = 0;
    const auto run = [&calls] {
        lowlat::ScopedTimer timer{[&calls](std::uint64_t) noexcept { ++calls; }};
        throw TestException{};
    };
    EXPECT_THROW(run(), TestException);
    EXPECT_EQ(calls, 1);
}

TEST(ScopedTimerTest, AcceptsMoveOnlyCallback) {
    int result = 0;
    {
        lowlat::ScopedTimer timer{
            [value = std::make_unique<int>(42), &result](std::uint64_t) noexcept {
                result = *value;
            }};
    }
    EXPECT_EQ(result, 42);
}
