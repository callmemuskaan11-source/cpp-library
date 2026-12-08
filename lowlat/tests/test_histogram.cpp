#include <lowlat/latency_histogram.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

#include <gtest/gtest.h>

using lowlat::LatencyHistogram;

static_assert(noexcept(std::declval<LatencyHistogram&>().record(std::uint64_t{})));
static_assert(noexcept(std::declval<const LatencyHistogram&>().min()));
static_assert(noexcept(std::declval<const LatencyHistogram&>().max()));
static_assert(noexcept(std::declval<const LatencyHistogram&>().mean()));
static_assert(noexcept(std::declval<const LatencyHistogram&>().count()));

TEST(LatencyHistogramTest, AllBucketsStartEmpty) {
    const LatencyHistogram histogram;
    for (std::size_t index = 0; index < LatencyHistogram::kBucketCount; ++index) {
        EXPECT_EQ(histogram.bucket_count(index), 0u) << index;
    }
}

TEST(LatencyHistogramTest, RecordsZeroInItsOwnBucket) {
    LatencyHistogram histogram;
    histogram.record(0);
    EXPECT_EQ(LatencyHistogram::bucket_index(0), 0u);
    EXPECT_EQ(histogram.bucket_count(0), 1u);
    EXPECT_EQ(histogram.bucket_count(1), 0u);
}

TEST(LatencyHistogramTest, RecordsSmallPositiveValuesExactly) {
    LatencyHistogram histogram;
    for (std::size_t value = 1; value < 256; ++value) {
        histogram.record(value);
        EXPECT_EQ(LatencyHistogram::bucket_index(value), value);
        const auto bounds = LatencyHistogram::bucket_bounds(value);
        EXPECT_EQ(bounds.lower, value);
        EXPECT_EQ(bounds.upper, value);
    }
    for (std::size_t index = 1; index < 256; ++index) {
        EXPECT_EQ(histogram.bucket_count(index), 1u);
    }
}

TEST(LatencyHistogramTest, CountsRepeatedAndCoBucketedValues) {
    LatencyHistogram histogram;
    histogram.record(512);
    histogram.record(512);
    histogram.record(515);
    histogram.record(516);

    constexpr std::size_t index = 384;
    EXPECT_EQ(LatencyHistogram::bucket_index(512), index);
    EXPECT_EQ(LatencyHistogram::bucket_index(515), index);
    EXPECT_EQ(LatencyHistogram::bucket_index(516), index + 1);
    EXPECT_EQ(histogram.bucket_count(index), 3u);
    EXPECT_EQ(histogram.bucket_count(index + 1), 1u);
    EXPECT_EQ(histogram.bucket_count(index - 1), 0u);
}

TEST(LatencyHistogramTest, MapsBothSidesOfEachPowerOfTwoBoundary) {
    for (unsigned exponent = 8; exponent < 64; ++exponent) {
        const auto power = std::uint64_t{1} << exponent;
        const std::size_t index = 256 + (exponent - 8) * 128;
        EXPECT_EQ(LatencyHistogram::bucket_index(power - 1), index - 1);
        EXPECT_EQ(LatencyHistogram::bucket_index(power), index);
        EXPECT_EQ(LatencyHistogram::bucket_index(power + 1), index);
    }
}

TEST(LatencyHistogramTest, BucketBoundsAreContiguousAndRoundTrip) {
    std::uint64_t next_lower = 0;
    for (std::size_t index = 0; index < LatencyHistogram::kBucketCount; ++index) {
        const auto bounds = LatencyHistogram::bucket_bounds(index);
        ASSERT_EQ(bounds.lower, next_lower) << index;
        ASSERT_LE(bounds.lower, bounds.upper) << index;
        EXPECT_EQ(LatencyHistogram::bucket_index(bounds.lower), index);
        EXPECT_EQ(LatencyHistogram::bucket_index(bounds.upper), index);
        if (index + 1 < LatencyHistogram::kBucketCount) {
            ASSERT_LT(bounds.upper, std::numeric_limits<std::uint64_t>::max());
            next_lower = bounds.upper + 1;
        }
    }
}

TEST(LatencyHistogramTest, RecordsMaxUint64InTheLastBucket) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    constexpr auto last = LatencyHistogram::kBucketCount - 1;
    constexpr auto bounds = LatencyHistogram::bucket_bounds(last);
    LatencyHistogram histogram;
    histogram.record(max);

    EXPECT_EQ(bounds.lower, max - ((std::uint64_t{1} << 56) - 1));
    EXPECT_EQ(bounds.upper, max);
    EXPECT_EQ(LatencyHistogram::bucket_index(max), last);
    EXPECT_EQ(histogram.bucket_count(last), 1u);
}

TEST(LatencyHistogramTest, LowerBoundErrorIsBelowOneOver128) {
    for (std::size_t index = 1; index < LatencyHistogram::kBucketCount; ++index) {
        const auto bounds = LatencyHistogram::bucket_bounds(index);
        const auto max_error = bounds.upper - bounds.lower;
        if (max_error != 0) {
            // Stronger than comparing against upper / 128, and avoids overflow.
            EXPECT_LT(max_error, bounds.lower / 128) << index;
        }
    }
}

TEST(LatencyHistogramTest, EmptyStatisticsAreZero) {
    const LatencyHistogram histogram;
    EXPECT_EQ(histogram.min(), 0u);
    EXPECT_EQ(histogram.max(), 0u);
    EXPECT_DOUBLE_EQ(histogram.mean(), 0.0);
    EXPECT_EQ(histogram.count(), 0u);
}

TEST(LatencyHistogramTest, ReportsSingleSample) {
    LatencyHistogram histogram;
    histogram.record(42);
    EXPECT_EQ(histogram.min(), 42u);
    EXPECT_EQ(histogram.max(), 42u);
    EXPECT_DOUBLE_EQ(histogram.mean(), 42.0);
    EXPECT_EQ(histogram.count(), 1u);
}

TEST(LatencyHistogramTest, ComputesFractionalMean) {
    LatencyHistogram histogram;
    histogram.record(10);
    histogram.record(13);
    EXPECT_DOUBLE_EQ(histogram.mean(), 11.5);
    EXPECT_EQ(histogram.count(), 2u);
}

TEST(LatencyHistogramTest, RepeatedSamplesPreserveTheirValue) {
    LatencyHistogram histogram;
    for (int i = 0; i < 5; ++i) {
        histogram.record(37);
    }
    EXPECT_EQ(histogram.min(), 37u);
    EXPECT_EQ(histogram.max(), 37u);
    EXPECT_DOUBLE_EQ(histogram.mean(), 37.0);
    EXPECT_EQ(histogram.count(), 5u);
}

TEST(LatencyHistogramTest, ZeroSamplesContributeToCountAndMean) {
    LatencyHistogram histogram;
    histogram.record(0);
    histogram.record(0);
    EXPECT_EQ(histogram.count(), 2u);
    EXPECT_DOUBLE_EQ(histogram.mean(), 0.0);

    histogram.record(9);
    EXPECT_EQ(histogram.min(), 0u);
    EXPECT_EQ(histogram.max(), 9u);
    EXPECT_DOUBLE_EQ(histogram.mean(), 3.0);
    EXPECT_EQ(histogram.count(), 3u);
}

TEST(LatencyHistogramTest, UpdatesExtremaInEitherOrder) {
    LatencyHistogram increasing;
    LatencyHistogram decreasing;
    for (std::uint64_t value = 1; value <= 3; ++value) {
        increasing.record(value);
        decreasing.record(4 - value);
        EXPECT_EQ(increasing.min(), 1u);
        EXPECT_EQ(increasing.max(), value);
        EXPECT_EQ(decreasing.min(), 4 - value);
        EXPECT_EQ(decreasing.max(), 3u);
    }
    EXPECT_DOUBLE_EQ(increasing.mean(), 2.0);
    EXPECT_DOUBLE_EQ(decreasing.mean(), 2.0);
}

TEST(LatencyHistogramTest, StatisticsUseOriginalValuesWithinABucket) {
    LatencyHistogram histogram;
    ASSERT_EQ(LatencyHistogram::bucket_index(513), LatencyHistogram::bucket_index(515));
    histogram.record(513);
    histogram.record(515);
    EXPECT_EQ(histogram.min(), 513u);
    EXPECT_EQ(histogram.max(), 515u);
    EXPECT_DOUBLE_EQ(histogram.mean(), 514.0);
}

TEST(LatencyHistogramTest, SupportsMaxSamplesAndRepeatedCarries) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    LatencyHistogram histogram;
    for (std::uint64_t count = 1; count <= 3; ++count) {
        histogram.record(max);
        EXPECT_EQ(histogram.min(), max);
        EXPECT_EQ(histogram.max(), max);
        EXPECT_DOUBLE_EQ(histogram.mean(), static_cast<double>(max));
        EXPECT_EQ(histogram.count(), count);
    }
}

TEST(LatencyHistogramTest, RetainsLowWordAfterCarry) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    constexpr auto remainder = std::uint64_t{1} << 60;
    LatencyHistogram histogram;
    histogram.record(max);
    histogram.record(remainder + 1);
    histogram.record(0);
    histogram.record(0);

    // The exact sum is 2^64 + 2^60, so division by four is exact in double.
    EXPECT_DOUBLE_EQ(histogram.mean(), 0x1.1p62);
    EXPECT_EQ(histogram.count(), 4u);
}

TEST(LatencyHistogramTest, TotalCountEqualsSumOfBucketCounts) {
    LatencyHistogram histogram;
    histogram.record(0);
    histogram.record(255);
    histogram.record(512);
    histogram.record(515);
    histogram.record(std::numeric_limits<std::uint64_t>::max());

    std::uint64_t total = 0;
    for (std::size_t index = 0; index < LatencyHistogram::kBucketCount; ++index) {
        total += histogram.bucket_count(index);
    }
    EXPECT_EQ(total, 5u);
    EXPECT_EQ(histogram.count(), total);
}
