#pragma once

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace lowlat {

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

    // A full bucket saturates at UINT64_MAX. Further samples in it are ignored.
    void record(std::uint64_t value_ns) noexcept {
        auto& counter = buckets_[bucket_index(value_ns)];
        if (counter != kCounterMax) {
            ++counter;
        }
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
};

}  // namespace lowlat
