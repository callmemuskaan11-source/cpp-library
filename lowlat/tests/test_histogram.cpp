#include <lowlat/latency_histogram.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <sstream>
#include <streambuf>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using lowlat::LatencyHistogram;

static_assert(noexcept(std::declval<LatencyHistogram&>().record(std::uint64_t{})));
static_assert(noexcept(std::declval<const LatencyHistogram&>().min()));
static_assert(noexcept(std::declval<const LatencyHistogram&>().max()));
static_assert(noexcept(std::declval<const LatencyHistogram&>().mean()));
static_assert(noexcept(std::declval<const LatencyHistogram&>().count()));
static_assert(noexcept(std::declval<const LatencyHistogram&>().percentile(50.0)));
static_assert(noexcept(std::declval<LatencyHistogram&>().merge(
    std::declval<const LatencyHistogram&>())));
static_assert(noexcept(std::declval<LatencyHistogram&>().reset()));
static_assert(std::is_same_v<decltype(std::declval<const LatencyHistogram&>().print_summary(
                                 std::declval<std::ostream&>())), void>);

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

TEST(LatencyHistogramTest, PercentileOfEmptyHistogramIsZero) {
    const LatencyHistogram histogram;
    EXPECT_EQ(histogram.percentile(0), 0u);
    EXPECT_EQ(histogram.percentile(50), 0u);
    EXPECT_EQ(histogram.percentile(100), 0u);
}

TEST(LatencyHistogramTest, PercentileOfSingleOrIdenticalSamplesIsExact) {
    LatencyHistogram histogram;
    histogram.record(515);
    EXPECT_EQ(histogram.percentile(50), 515u);
    for (int i = 0; i < 9; ++i) {
        histogram.record(515);
    }
    EXPECT_EQ(histogram.percentile(0.1), 515u);
    EXPECT_EQ(histogram.percentile(99.9), 515u);
}

TEST(LatencyHistogramTest, PercentilePreservesZeroSamples) {
    LatencyHistogram histogram;
    histogram.record(0);
    histogram.record(0);
    EXPECT_EQ(histogram.percentile(0), 0u);
    EXPECT_EQ(histogram.percentile(50), 0u);
    EXPECT_EQ(histogram.percentile(100), 0u);

    histogram.record(1);
    histogram.record(10);
    EXPECT_EQ(histogram.percentile(50), 0u);
    EXPECT_EQ(histogram.percentile(50.01), 1u);
    EXPECT_EQ(histogram.percentile(75), 1u);
    EXPECT_EQ(histogram.percentile(99), 10u);
}

TEST(LatencyHistogramTest, PercentileUsesCumulativeCountsAndNearestRank) {
    LatencyHistogram histogram;
    histogram.record(11);
    histogram.record(3);
    histogram.record(7);
    histogram.record(3);
    histogram.record(3);
    EXPECT_EQ(histogram.percentile(60), 3u);
    EXPECT_EQ(histogram.percentile(60.01), 7u);
    EXPECT_EQ(histogram.percentile(80), 7u);
    EXPECT_EQ(histogram.percentile(90), 11u);
}

TEST(LatencyHistogramTest, PercentileClampsBoundsAndHandlesSpecialInputs) {
    LatencyHistogram histogram;
    histogram.record(513);
    histogram.record(515);
    const auto infinity = std::numeric_limits<double>::infinity();
    EXPECT_EQ(histogram.percentile(-infinity), 513u);
    EXPECT_EQ(histogram.percentile(-5), 513u);
    EXPECT_EQ(histogram.percentile(0), 513u);
    EXPECT_EQ(histogram.percentile(std::numeric_limits<double>::denorm_min()), 513u);
    EXPECT_EQ(histogram.percentile(50), 513u);
    EXPECT_EQ(histogram.percentile(99.9), 513u);
    EXPECT_EQ(histogram.percentile(100), 515u);
    EXPECT_EQ(histogram.percentile(101), 515u);
    EXPECT_EQ(histogram.percentile(infinity), 515u);
    EXPECT_EQ(histogram.percentile(std::numeric_limits<double>::quiet_NaN()), 0u);
}

TEST(LatencyHistogramTest, PercentileOfOneThroughOneThousand) {
    LatencyHistogram histogram;
    for (std::uint64_t value = 1; value <= 1000; ++value) {
        histogram.record(value);
    }

    // Independently derived ranks: ceil(p * 10). Each exact value equals its rank.
    EXPECT_EQ(histogram.percentile(50), 500u);
    EXPECT_EQ(histogram.percentile(90), 900u);
    EXPECT_EQ(histogram.percentile(99), 988u);     // Bucket containing rank 990.
    EXPECT_EQ(histogram.percentile(99.9), 996u);   // Bucket containing rank 999.

    std::uint64_t previous = histogram.percentile(0);
    for (std::uint64_t rank = 1; rank <= 1000; ++rank) {
        // A quarter rank below the boundary ensures ceil selects rank.
        const auto p = (static_cast<double>(rank) - 0.25) / 10.0;
        const auto result = histogram.percentile(p);
        ASSERT_LE(result, rank);
        EXPECT_LT((rank - result) * 128, rank);
        EXPECT_GE(result, previous);
        previous = result;
    }
    EXPECT_GE(histogram.percentile(100), previous);
}

TEST(LatencyHistogramTest, PercentileNearMaxUint64) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    LatencyHistogram histogram;
    histogram.record(0);
    histogram.record(max - 1);
    histogram.record(max);
    EXPECT_EQ(histogram.percentile(25), 0u);
    EXPECT_EQ(histogram.percentile(50), 0xff00000000000000ULL);
    EXPECT_EQ(histogram.percentile(99.9), 0xff00000000000000ULL);
    EXPECT_EQ(histogram.percentile(100), max);
}

TEST(LatencyHistogramTest, PercentileRankIsBoundedForMaxSampleCount) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    const auto tiny = std::numeric_limits<double>::denorm_min();
    EXPECT_EQ(lowlat::detail::percentile_rank(tiny, max), 1u);
    EXPECT_EQ(lowlat::detail::percentile_rank(50, max), std::uint64_t{1} << 63);

    const auto near_top = lowlat::detail::percentile_rank(std::nextafter(100.0, 0.0), max);
    EXPECT_GE(near_top, max - 8192);
    EXPECT_LE(near_top, max);
}

namespace {

void expect_same_histogram(const LatencyHistogram& actual, const LatencyHistogram& expected) {
    EXPECT_EQ(actual.count(), expected.count());
    EXPECT_EQ(actual.min(), expected.min());
    EXPECT_EQ(actual.max(), expected.max());
    EXPECT_DOUBLE_EQ(actual.mean(), expected.mean());
    for (double p : {0.0, 25.0, 50.0, 75.0, 90.0, 99.0, 99.9, 100.0}) {
        EXPECT_EQ(actual.percentile(p), expected.percentile(p)) << p;
    }
    for (std::size_t index = 0; index < LatencyHistogram::kBucketCount; ++index) {
        EXPECT_EQ(actual.bucket_count(index), expected.bucket_count(index)) << index;
    }
}

}  // namespace

TEST(LatencyHistogramTest, MergesEmptyHistograms) {
    LatencyHistogram destination;
    const LatencyHistogram empty;
    destination.merge(empty);
    expect_same_histogram(destination, empty);

    destination.record(515);
    const auto original = destination;
    destination.merge(empty);
    expect_same_histogram(destination, original);
}

TEST(LatencyHistogramTest, MergesPopulatedSourceIntoEmptyDestination) {
    LatencyHistogram source;
    source.record(0);
    source.record(515);
    source.record(std::numeric_limits<std::uint64_t>::max());
    const auto original = source;

    LatencyHistogram destination;
    destination.merge(source);
    expect_same_histogram(destination, original);
    expect_same_histogram(source, original);
}

TEST(LatencyHistogramTest, RepeatedMergesMatchDirectRecording) {
    LatencyHistogram destination;
    destination.record(513);
    destination.record(900);

    LatencyHistogram source;
    source.record(0);
    source.record(515);  // Shares a bucket with 513.
    source.record(1025);
    const auto original = source;

    auto reference = destination;
    for (int i = 0; i < 2; ++i) {
        destination.merge(source);
        reference.record(0);
        reference.record(515);
        reference.record(1025);
        expect_same_histogram(destination, reference);
        expect_same_histogram(source, original);
    }
}

TEST(LatencyHistogramTest, MergeCarriesBetweenSumWords) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    constexpr auto remainder = std::uint64_t{1} << 60;
    LatencyHistogram destination;
    destination.record(max);
    destination.record(max);
    LatencyHistogram source;
    source.record(remainder + 2);
    source.record(0);

    auto reference = destination;
    reference.record(remainder + 2);
    reference.record(0);
    destination.merge(source);

    // The combined sum is 2^65 + 2^60, including a carry into a nonzero high word.
    EXPECT_DOUBLE_EQ(destination.mean(), 0x1.08p63);
    expect_same_histogram(destination, reference);
}

TEST(LatencyHistogramTest, SelfMergeMatchesRecordingEachSampleTwice) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    LatencyHistogram histogram;
    histogram.record(0);
    histogram.record(515);
    histogram.record(max);
    histogram.record(max);

    auto reference = histogram;
    reference.record(0);
    reference.record(515);
    reference.record(max);
    reference.record(max);
    histogram.merge(histogram);
    expect_same_histogram(histogram, reference);
}

TEST(LatencyHistogramTest, RejectsOverflowingMergesAndRecordsAtCapacity) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    LatencyHistogram power;
    power.record(8);
    LatencyHistogram destination;
    for (unsigned exponent = 1; exponent < 64; ++exponent) {
        power.merge(power);
        ASSERT_EQ(power.count(), std::uint64_t{1} << exponent);
        destination.merge(power);
    }

    // The sum of powers from 2^1 through 2^63 leaves one slot.
    ASSERT_EQ(destination.count(), max - 1);
    EXPECT_EQ(destination.bucket_count(8), max - 1);
    EXPECT_DOUBLE_EQ(destination.mean(), 8.0);
    const auto almost_full = destination;

    LatencyHistogram too_large;
    too_large.record(0);
    too_large.record(max);
    const auto original_source = too_large;
    destination.merge(too_large);
    expect_same_histogram(destination, almost_full);
    expect_same_histogram(too_large, original_source);

    destination.merge(destination);
    expect_same_histogram(destination, almost_full);

    LatencyHistogram last_sample;
    last_sample.record(0);
    destination.merge(last_sample);
    ASSERT_EQ(destination.count(), max);
    EXPECT_EQ(destination.bucket_count(8), max - 1);
    EXPECT_EQ(destination.bucket_count(0), 1u);
    EXPECT_EQ(destination.min(), 0u);
    EXPECT_EQ(destination.max(), 8u);
    EXPECT_DOUBLE_EQ(destination.mean(), 8.0);

    const auto full = destination;
    destination.merge(last_sample);
    expect_same_histogram(destination, full);
    destination.record(max);
    expect_same_histogram(destination, full);
    destination.record(8);
    expect_same_histogram(destination, full);
}

TEST(LatencyHistogramTest, ResetsEmptyHistogram) {
    LatencyHistogram histogram;
    histogram.reset();
    expect_same_histogram(histogram, LatencyHistogram{});
}

TEST(LatencyHistogramTest, ClearsEveryBucketAndStatisticAndCanBeReused) {
    LatencyHistogram histogram;
    for (std::size_t index = 0; index < LatencyHistogram::kBucketCount; ++index) {
        histogram.record(LatencyHistogram::bucket_bounds(index).lower);
    }
    histogram.reset();
    expect_same_histogram(histogram, LatencyHistogram{});

    histogram.record(35);
    histogram.record(515);
    LatencyHistogram reference;
    reference.record(35);
    reference.record(515);
    expect_same_histogram(histogram, reference);
}

namespace {

constexpr char kEmptySummary[] =
    "Samples: 0\n"
    "Min: 0 ns\n"
    "Mean: 0.00 ns\n"
    "p50 (approx): 0 ns\n"
    "p90 (approx): 0 ns\n"
    "p99 (approx): 0 ns\n"
    "p99.9 (approx): 0 ns\n"
    "Max: 0 ns\n";

}  // namespace

TEST(LatencyHistogramTest, PrintsEmptySummary) {
    const LatencyHistogram histogram;
    std::ostringstream out;
    histogram.print_summary(out);
    EXPECT_EQ(out.str(), kEmptySummary);
}

TEST(LatencyHistogramTest, PrintsSingleSampleSummary) {
    LatencyHistogram histogram;
    histogram.record(515);
    std::ostringstream out;
    histogram.print_summary(out);
    EXPECT_EQ(out.str(),
              "Samples: 1\n"
              "Min: 515 ns\n"
              "Mean: 515.00 ns\n"
              "p50 (approx): 515 ns\n"
              "p90 (approx): 515 ns\n"
              "p99 (approx): 515 ns\n"
              "p99.9 (approx): 515 ns\n"
              "Max: 515 ns\n");
}

TEST(LatencyHistogramTest, PrintsKnownDistributionWithoutChangingHistogram) {
    LatencyHistogram histogram;
    for (std::uint64_t value = 1; value <= 1000; ++value) {
        histogram.record(value);
    }
    const auto original = histogram;
    std::ostringstream out;
    histogram.print_summary(out);
    EXPECT_EQ(out.str(),
              "Samples: 1000\n"
              "Min: 1 ns\n"
              "Mean: 500.50 ns\n"
              "p50 (approx): 500 ns\n"
              "p90 (approx): 900 ns\n"
              "p99 (approx): 988 ns\n"
              "p99.9 (approx): 996 ns\n"
              "Max: 1000 ns\n");
    expect_same_histogram(histogram, original);
}

TEST(LatencyHistogramTest, PrintsSummaryAfterMergeAndReset) {
    LatencyHistogram histogram;
    histogram.record(10);
    histogram.record(10);
    LatencyHistogram source;
    source.record(12);
    histogram.merge(source);

    std::ostringstream merged;
    histogram.print_summary(merged);
    EXPECT_EQ(merged.str(),
              "Samples: 3\n"
              "Min: 10 ns\n"
              "Mean: 10.67 ns\n"
              "p50 (approx): 10 ns\n"
              "p90 (approx): 12 ns\n"
              "p99 (approx): 12 ns\n"
              "p99.9 (approx): 12 ns\n"
              "Max: 12 ns\n");

    histogram.reset();
    std::ostringstream reset;
    histogram.print_summary(reset);
    EXPECT_EQ(reset.str(), kEmptySummary);
}

TEST(LatencyHistogramTest, PreservesDestinationFormatting) {
    const LatencyHistogram histogram;
    std::ostringstream out;
    out.setf(std::ios::hex, std::ios::basefield);
    out.setf(std::ios::scientific, std::ios::floatfield);
    out.precision(7);
    out.fill('*');
    out.width(42);
    const auto flags = out.flags();

    histogram.print_summary(out);
    EXPECT_EQ(out.str(), kEmptySummary);
    EXPECT_EQ(out.flags(), flags);
    EXPECT_EQ(out.precision(), 7);
    EXPECT_EQ(out.fill(), '*');
    EXPECT_EQ(out.width(), 42);
}

TEST(LatencyHistogramTest, PreservesDestinationFormattingWhenWriteThrows) {
    class FailingBuffer : public std::streambuf {
        std::streamsize xsputn(const char*, std::streamsize) override {
            throw std::ios_base::failure("test write failure");
        }
    } buffer;

    const LatencyHistogram histogram;
    std::ostream out(&buffer);
    out.exceptions(std::ios::badbit);
    out.setf(std::ios::showpos);
    out.precision(7);
    out.fill('*');
    out.width(42);
    const auto flags = out.flags();

    EXPECT_THROW(histogram.print_summary(out), std::ios_base::failure);
    EXPECT_TRUE(out.bad());
    EXPECT_EQ(out.flags(), flags);
    EXPECT_EQ(out.precision(), 7);
    EXPECT_EQ(out.fill(), '*');
    EXPECT_EQ(out.width(), 42);
}

namespace {

void check_percentile_accuracy(const char* name, std::vector<std::uint64_t> reference) {
    SCOPED_TRACE(name);
    LatencyHistogram histogram;
    for (const auto value : reference) {
        histogram.record(value);
    }
    std::sort(reference.begin(), reference.end());
    ASSERT_EQ(histogram.count(), reference.size());
    ASSERT_EQ(histogram.percentile(0), reference.front());

    // Percentiles in tenths of a percent give exact integer reference ranks.
    constexpr std::array<unsigned, 12> positions{
        1, 10, 100, 250, 333, 500, 750, 900, 950, 990, 999, 1000};
    double max_error = 0.0;
    unsigned max_error_position = 0;
    auto previous = reference.front();
    for (const auto position : positions) {
        SCOPED_TRACE(position);
        const auto rank = (reference.size() * position + 999) / 1000;
        const auto expected = reference[rank - 1];
        const auto actual = histogram.percentile(position / 10.0);
        const auto lower = LatencyHistogram::bucket_bounds(
            LatencyHistogram::bucket_index(expected)).lower;
        EXPECT_EQ(actual, position == 1000 ? expected : std::max(lower, reference.front()));
        EXPECT_GE(actual, previous);
        ASSERT_LE(actual, expected);
        if (expected == 0) {
            EXPECT_EQ(actual, 0u);
        } else {
            const auto difference = expected - actual;
            // Equivalent to 128 * difference < expected, without overflow.
            EXPECT_LE(difference, (expected - 1) / 128);
            const auto error = static_cast<double>(difference) / static_cast<double>(expected);
            if (error > max_error) {
                max_error = error;
                max_error_position = position;
            }
        }
        previous = actual;
    }
    EXPECT_EQ(histogram.percentile(100), reference.back());
    std::printf("%s: %zu samples, max error %.9f%% at p%.1f, sizeof=%zu bytes\n",
                name, reference.size(), 100 * max_error, max_error_position / 10.0,
                sizeof(histogram));
}

}  // namespace

TEST(LatencyHistogramTest, PercentileAccuracyAcrossDistributions) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    {
        std::vector<std::uint64_t> increasing(2'000'000);
        for (std::size_t index = 0; index < increasing.size(); ++index) {
            increasing[index] = index + 1;
        }
        check_percentile_accuracy("Uniformly increasing", std::move(increasing));
    }
    check_percentile_accuracy("Identical", std::vector<std::uint64_t>(1024, 515));
    check_percentile_accuracy("Same bucket", {512, 513, 514, 515, 515, 515, 515, 515});

    std::vector<std::uint64_t> skewed(1024, 17);
    for (unsigned exponent = 8; exponent < 64; ++exponent) {
        skewed[exponent] = (std::uint64_t{1} << exponent) + 7;
    }
    check_percentile_accuracy("Highly skewed", std::move(skewed));

    std::vector<std::uint64_t> bimodal(1024);
    for (std::size_t index = 0; index < bimodal.size(); ++index) {
        bimodal[index] = (index < 512 ? 40 : 65'536) + index % 19;
    }
    check_percentile_accuracy("Bimodal", std::move(bimodal));

    std::vector<std::uint64_t> outliers(1024, 5);
    outliers[0] = max;
    outliers[1] = max - 1;
    outliers[2] = std::uint64_t{1} << 63;
    check_percentile_accuracy("Rare extreme outliers", std::move(outliers));

    std::vector<std::uint64_t> zero_heavy(1024, 0);
    for (std::size_t index = 0; index < 100; ++index) {
        zero_heavy[index] = 510 + index;
    }
    check_percentile_accuracy("Zero-heavy", std::move(zero_heavy));

    std::vector<std::uint64_t> boundaries;
    for (unsigned exponent = 0; exponent < 64; ++exponent) {
        const auto boundary = std::uint64_t{1} << exponent;
        boundaries.insert(boundaries.end(), {boundary - 1, boundary, boundary + 1});
    }
    check_percentile_accuracy("Power-of-two boundaries", std::move(boundaries));

    std::vector<std::uint64_t> near_max(1024);
    for (std::size_t index = 0; index < near_max.size(); ++index) {
        near_max[index] = max - (static_cast<std::uint64_t>(index) << 49);
    }
    check_percentile_accuracy("Near UINT64_MAX", std::move(near_max));

    std::mt19937_64 random(0x4c6f774c6174ULL);
    std::vector<std::uint64_t> wide_random(4096);
    for (std::size_t index = 0; index < wide_random.size(); ++index) {
        wide_random[index] = random() >> (index % 64);
    }
    check_percentile_accuracy("Seeded wide-range random", std::move(wide_random));
}

TEST(LatencyHistogramTest, PercentileRankTransitionsAcrossLargeGaps) {
    constexpr auto high = std::uint64_t{1} << 63;
    LatencyHistogram histogram;
    histogram.record(1);
    histogram.record(1);
    histogram.record(high);
    histogram.record(high);

    EXPECT_EQ(histogram.percentile(std::nextafter(50.0, 0.0)), 1u);
    EXPECT_EQ(histogram.percentile(50.0), 1u);
    EXPECT_EQ(histogram.percentile(std::nextafter(50.0, 100.0)), high);

    // On binary64, the exact stored 0.1 is above 1/10, but scaling it
    // in double rounds to rank 1. Rank 2 would select the high bucket.
    if constexpr (std::numeric_limits<double>::is_iec559 &&
                  std::numeric_limits<double>::digits == 53) {
        constexpr auto significand = 0x1999999999999aULL;
        static_assert(significand * 10 > (std::uint64_t{1} << 56));
        histogram.reset();
        histogram.record(1);
        for (int index = 1; index < 1000; ++index) {
            histogram.record(high);
        }
        EXPECT_EQ(histogram.percentile(0.1), 1u);
        EXPECT_EQ(histogram.percentile(std::nextafter(0.1, 100.0)), high);
    }
}
