#include "tsc_clock.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <limits>
#include <thread>

namespace {

using namespace lowlat::benchmark_support;

TEST(TscClockTest, RejectsInvalidFrequenciesAndSamples) {
    for (auto hz : {0.0L, -1.0L, std::numeric_limits<long double>::infinity(),
                    -std::numeric_limits<long double>::infinity(),
                    std::numeric_limits<long double>::quiet_NaN()}) {
        EXPECT_FALSE(ticks_to_ns(1, hz));
    }
    EXPECT_FALSE(sample_frequency(0, 100));
    EXPECT_FALSE(sample_frequency(100, 0));
    EXPECT_EQ(sample_frequency(260, 100), 2.6e9L);
}

TEST(TscClockTest, ConvertsAndRoundsKnownDurations) {
    EXPECT_EQ(ticks_to_ns(0, 2e9L), 0U);
    EXPECT_EQ(ticks_to_ns(2, 2e9L), 1U);
    EXPECT_EQ(ticks_to_ns(1, 2e9L), 1U);
    EXPECT_EQ(ticks_to_ns(1, 3e9L), 0U);
    EXPECT_EQ(ticks_to_ns(260, 2.6e9L), 100U);
}

TEST(TscClockTest, HandlesDifferenceAndConversionBoundaries) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    EXPECT_EQ(elapsed_ticks(10, 10), 0U);
    EXPECT_EQ(elapsed_ticks(0, max), max);
    EXPECT_FALSE(elapsed_ticks(max, 0));
    EXPECT_EQ(ticks_to_ns(std::uint64_t{1} << 63, 1e9L), std::uint64_t{1} << 63);
    EXPECT_FALSE(ticks_to_ns(std::uint64_t{1} << 63, 5e8L));
    EXPECT_FALSE(ticks_to_ns(max, 1.0L));
}

TEST(TscClockTest, ReportsSafeAvailabilityWithoutExecutingInstructions) {
    TscCapabilities absent;
    EXPECT_FALSE(absent.can_read());
    EXPECT_FALSE(absent.can_order());
    EXPECT_FALSE(absent.can_read_aux());
    const auto actual = tsc_capabilities();
    EXPECT_EQ(actual.x86, LOWLAT_BENCH_X86_TSC != 0);
    if (actual.can_read_aux()) {
        EXPECT_TRUE(actual.can_order() && actual.rdtscp);
    }
    if (actual.can_order()) {
        EXPECT_TRUE(actual.can_read() && actual.sse2 && actual.intel);
    }
}

TEST(TscClockTest, ChecksPinnedReadingsWhenAvailable) {
    auto worker = std::async(std::launch::async, [] {
#if LOWLAT_BENCH_X86_TSC && defined(__linux__)
        const int cpu = pin_to_first_cpu();
#endif
        const auto caps = tsc_capabilities();
#if LOWLAT_BENCH_X86_TSC && defined(__linux__)
        if (caps.can_order() && cpu >= 0) {
            const auto first = ordered_start();
            auto previous = first;
            for (int i = 0; i < 1024; ++i) {
                const auto current = ordered_rdtsc();
                ASSERT_GE(current, previous);
                previous = current;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            const auto last = caps.can_read_aux() ? ordered_end().ticks : ordered_rdtsc();
            EXPECT_GE(raw_rdtsc(), last);
            ASSERT_GT(last, first);
            EXPECT_EQ(elapsed_ticks(first, last), last - first);
            return;
        }
#endif
        EXPECT_FALSE(caps.can_read_aux() && !caps.can_order());
        EXPECT_FALSE(caps.can_order() && !caps.can_read());
        // A permission or affinity restriction must leave the test on this
        // portable path, without executing any TSC instruction.
        EXPECT_EQ(elapsed_ticks(1, 2), 1U);
    });
    worker.get();
}

}  // namespace
