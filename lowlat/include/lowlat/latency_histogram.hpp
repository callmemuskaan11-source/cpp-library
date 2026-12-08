#pragma once

#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <locale>
#include <ostream>
#include <sstream>

namespace lowlat {

namespace detail {

// Requires 0 < p < 100 and count > 0. Multiplying before dividing avoids
// premature underflow for tiny p. Rounding can shift the rank across an
// integer boundary, especially when count is large.
inline std::uint64_t percentile_rank(double p, std::uint64_t count) noexcept {
    const auto rounded = std::ceil(p * static_cast<double>(count) / 100.0);
    if (rounded <= 1.0) {
        return 1;
    }
    // Comparing with a floating-point UINT64_MAX is insufficient because
    // that conversion can itself round to 2^64.
    if (rounded >= 0x1p64) {
        return count;
    }
    const auto rank = static_cast<std::uint64_t>(rounded);
    return rank < count ? rank : count;
}

}  // namespace detail

// Fixed-size histogram. Concurrent access requires external synchronization
// whenever any caller records a sample.
class LatencyHistogram {
    static constexpr unsigned kSubBucketBits = 7;
    static constexpr std::size_t kSubBuckets = std::size_t{1} << kSubBucketBits;
    static constexpr unsigned kFirstGroupedExponent = kSubBucketBits + 1;
    static constexpr std::size_t kExactBuckets = 2 * kSubBuckets;
    static constexpr auto kCounterMax = std::numeric_limits<std::uint64_t>::max();

public:
    // 7,424 counters, or 59,392 bytes of bucket storage.
    static constexpr std::size_t kBucketCount =
        kExactBuckets + (64 - kFirstGroupedExponent) * kSubBuckets;

    struct BucketBounds {
        std::uint64_t lower;
        std::uint64_t upper;  // Inclusive, so the final bound fits in uint64_t.
    };

    // Once the total reaches UINT64_MAX, reject further samples entirely.
    // Each bucket count is bounded by the total, so no bucket can wrap.
    void record(std::uint64_t value_ns) noexcept {
        if (count_ == kCounterMax) {
            return;
        }
        ++buckets_[bucket_index(value_ns)];
        ++count_;
        if (value_ns < min_) {
            min_ = value_ns;
        }
        if (value_ns > max_) {
            max_ = value_ns;
        }

        // Unsigned wrap in the low word produces a carry into the high word.
        // At most UINT64_MAX samples of UINT64_MAX fit in the two words.
        const auto previous_low = sum_low_;
        sum_low_ += value_ns;
        sum_high_ += sum_low_ < previous_low;
    }

    std::uint64_t min() const noexcept {
        return count_ == 0 ? 0 : min_;
    }

    std::uint64_t max() const noexcept {
        return max_;
    }

    // The integer sum is exact. Conversion and division can round, and the
    // precision of the long double intermediate varies by platform.
    double mean() const noexcept {
        if (count_ == 0) {
            return 0.0;
        }
        const auto sum = static_cast<long double>(sum_high_) * 0x1p64L
                       + static_cast<long double>(sum_low_);
        return static_cast<double>(sum / static_cast<long double>(count_));
    }

    std::uint64_t count() const noexcept {
        return count_;
    }

    // O(kBucketCount) time and O(1) auxiliary space. Callers must prevent
    // concurrent access to the destination and concurrent writes to the source.
    // Reject the entire merge if the combined count would exceed UINT64_MAX.
    void merge(const LatencyHistogram& other) noexcept {
        if (other.count_ == 0 || other.count_ > kCounterMax - count_) {
            return;
        }

        // Compute both words before writing either one, including on self-merge.
        const auto combined_low = sum_low_ + other.sum_low_;
        const auto carry = combined_low < sum_low_;
        const auto combined_high = sum_high_ + other.sum_high_ + carry;

        // Every combined bucket count is bounded by the combined total.
        for (std::size_t index = 0; index < kBucketCount; ++index) {
            buckets_[index] += other.buckets_[index];
        }
        count_ += other.count_;
        if (other.min_ < min_) {
            min_ = other.min_;
        }
        if (other.max_ > max_) {
            max_ = other.max_;
        }
        sum_low_ = combined_low;
        sum_high_ = combined_high;
    }

    // Restore the empty state in O(kBucketCount) time and O(1) auxiliary space.
    void reset() noexcept {
        buckets_.fill(0);
        count_ = 0;
        min_ = kCounterMax;
        max_ = 0;
        sum_low_ = 0;
        sum_high_ = 0;
    }

    // Nearest rank on the 0..100 scale. Empty histograms and NaN return zero.
    // Infinities clamp to the exact endpoints. Interior results use the
    // bucket's lower bound, with < 0.78125% value error at the selected
    // positive rank, apart from floating-point rank rounding.
    // O(kBucketCount) time and O(1) extra space. record() remains O(1).
    std::uint64_t percentile(double p) const noexcept {
        if (count_ == 0 || std::isnan(p)) {
            return 0;
        }
        if (p <= 0.0) {
            return min_;
        }
        if (p >= 100.0) {
            return max_;
        }

        const auto rank = detail::percentile_rank(p, count_);
        std::uint64_t cumulative = 0;
        for (std::size_t index = 0; index < kBucketCount; ++index) {
            cumulative += buckets_[index];  // Bounded by count_.
            if (cumulative >= rank) {
                const auto lower = bucket_bounds(index).lower;
                return lower < min_ ? min_ : lower;
            }
        }
        // The bucket counts sum to count_, so the scan always finds the rank.
        return max_;
    }

    // Cold path: formatting and I/O may allocate, lock, or make system calls.
    // Interior percentiles are approximate bucket-based results.
    void print_summary(std::ostream& out = std::cout) const {
        std::ostringstream summary;
        summary.imbue(std::locale::classic());
        summary.exceptions(std::ios::failbit | std::ios::badbit);
        summary << "Samples: " << count() << '\n'
                << "Min: " << min() << " ns\n"
                << "Mean: " << std::fixed << std::setprecision(2) << mean() << " ns\n"
                << "p50 (approx): " << percentile(50) << " ns\n"
                << "p90 (approx): " << percentile(90) << " ns\n"
                << "p99 (approx): " << percentile(99) << " ns\n"
                << "p99.9 (approx): " << percentile(99.9) << " ns\n"
                << "Max: " << max() << " ns\n";

        // Unformatted output leaves the destination's flags, precision, fill,
        // and pending width untouched, even if writing throws.
        const auto text = summary.str();
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }

    // Values 0..255 map directly to singleton buckets, including zero.
    // For e = floor(log2(value)), each interval starting at 2^e has 128
    // buckets of width 2^(e-7). The index is the interval's starting index
    // plus the seven bits immediately below the leading one.
    static constexpr std::size_t bucket_index(std::uint64_t value_ns) noexcept {
        if (value_ns < kExactBuckets) {
            return static_cast<std::size_t>(value_ns);
        }
        const unsigned exponent = highest_set_bit(value_ns);
        const unsigned shift = exponent - kSubBucketBits;
        const auto offset = static_cast<std::size_t>((value_ns >> shift) & (kSubBuckets - 1));
        return kExactBuckets + (exponent - kFirstGroupedExponent) * kSubBuckets + offset;
    }

    // Both index-based queries require index < kBucketCount.
    std::uint64_t bucket_count(std::size_t index) const noexcept {
        assert(index < kBucketCount);
        return buckets_[index];
    }

    // The lower bound underestimates positive samples by less than 1/128
    // (0.78125%) because width = 2^e / 128 and every sample is at least 2^e.
    static constexpr BucketBounds bucket_bounds(std::size_t index) noexcept {
        assert(index < kBucketCount);
        if (index < kExactBuckets) {
            return {index, index};
        }
        const std::size_t grouped_index = index - kExactBuckets;
        const auto exponent =
            kFirstGroupedExponent + static_cast<unsigned>(grouped_index / kSubBuckets);
        const unsigned shift = exponent - kSubBucketBits;
        const auto significand = static_cast<std::uint64_t>(kSubBuckets + grouped_index % kSubBuckets);
        const auto lower = significand << shift;
        const auto width = std::uint64_t{1} << shift;
        return {lower, lower | (width - 1)};
    }

private:
    // Six binary-search steps locate the highest set bit in a nonzero input.
    static constexpr unsigned highest_set_bit(std::uint64_t value) noexcept {
        unsigned exponent = 0;
        for (unsigned shift = 32; shift != 0; shift >>= 1) {
            const auto high_bits = value >> shift;
            if (high_bits != 0) {
                value = high_bits;
                exponent += shift;
            }
        }
        return exponent;
    }

    std::array<std::uint64_t, kBucketCount> buckets_{};
    std::uint64_t count_ = 0;
    std::uint64_t min_ = kCounterMax;
    std::uint64_t max_ = 0;
    std::uint64_t sum_low_ = 0;
    std::uint64_t sum_high_ = 0;
};

}  // namespace lowlat
