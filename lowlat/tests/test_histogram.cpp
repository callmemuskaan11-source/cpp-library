#include <lowlat/latency_histogram.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

#include <gtest/gtest.h>

using lowlat::LatencyHistogram;

static_assert(noexcept(std::declval<LatencyHistogram&>().record(std::uint64_t{})));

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
