#include <lowlat/latency_histogram.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <new>

#include <gtest/gtest.h>

namespace {

thread_local bool tracking = false;
thread_local std::size_t requests = 0;

void* allocate(std::size_t size, std::size_t alignment = __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
    if (tracking) {
        ++requests;
    }
    if (size == 0) {
        size = 1;
    }

    // aligned_alloc requires a size that is a multiple of the alignment.
    const bool over_aligned = alignment > alignof(std::max_align_t);
    const auto remainder = size % alignment;
    const auto padding = over_aligned && remainder != 0 ? alignment - remainder : 0;
    const bool fits = size <= std::numeric_limits<std::size_t>::max() - padding;

    for (;;) {
        if (fits) {
            void* result = over_aligned ? std::aligned_alloc(alignment, size + padding)
                                        : std::malloc(size);
            if (result != nullptr) {
                return result;
            }
        }
        const auto handler = std::get_new_handler();
        if (handler == nullptr) {
            throw std::bad_alloc{};
        }
        handler();
    }
}

template <typename Operation>
std::size_t count_requests(Operation operation) noexcept {
    static_assert(noexcept(operation()));
    requests = 0;
    tracking = true;
    operation();
    tracking = false;
    return requests;
}

}  // namespace

void* operator new(std::size_t size) { return allocate(size); }
void* operator new[](std::size_t size) { return allocate(size); }
void* operator new(std::size_t size, std::align_val_t alignment) {
    return allocate(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
    return allocate(size, static_cast<std::size_t>(alignment));
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return ::operator new(size);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return ::operator new[](size);
    } catch (...) {
        return nullptr;
    }
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try {
        return ::operator new(size, alignment);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try {
        return ::operator new[](size, alignment);
    } catch (...) {
        return nullptr;
    }
}

void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }

TEST(LatencyHistogramAllocationTest, DetectsIntentionalAllocation) {
    // Volatile dispatch and a direct function call keep the request observable.
    using Allocate = void* (*)(std::size_t, std::align_val_t, const std::nothrow_t&) noexcept;
    Allocate volatile request = &::operator new[];
    void* ptr = nullptr;
    const auto actual = count_requests([&]() noexcept {
        ptr = request(0, std::align_val_t{64}, std::nothrow);
    });
    const bool aligned = ptr != nullptr && reinterpret_cast<std::uintptr_t>(ptr) % 64 == 0;
    ::operator delete[](ptr, std::align_val_t{64});
    std::printf("Positive control: %zu allocation request(s)\n", actual);
    EXPECT_TRUE(aligned);
    EXPECT_EQ(actual, 1u);
}

TEST(LatencyHistogramAllocationTest, RecordsOneMillionSamplesWithoutAllocations) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    constexpr std::array<std::uint64_t, 8> values{0, 1, 255, 256, 515, 1025, max - 1, max};
    constexpr std::size_t sample_count = 1'000'000;
    lowlat::LatencyHistogram histogram;
    const auto actual = count_requests([&]() noexcept {
        for (std::size_t index = 0; index < sample_count; ++index) {
            histogram.record(values[index % values.size()]);
        }
    });
    std::printf("record(): %zu requests, %llu samples, sizeof=%zu bytes\n", actual,
                static_cast<unsigned long long>(histogram.count()), sizeof(histogram));
    EXPECT_EQ(actual, 0u);
    EXPECT_EQ(histogram.count(), sample_count);
    EXPECT_EQ(histogram.min(), 0u);
    EXPECT_EQ(histogram.max(), max);
    EXPECT_EQ(histogram.bucket_count(lowlat::LatencyHistogram::bucket_index(max)), 250'000u);
}

TEST(LatencyHistogramAllocationTest, QueriesMergeAndResetDoNotAllocate) {
    lowlat::LatencyHistogram histogram;
    histogram.record(3);
    histogram.record(9);
    const auto& view = histogram;
    lowlat::LatencyHistogram source;
    source.record(12);

    std::uint64_t percentile = 0;
    std::uint64_t min = 0;
    std::uint64_t max = 0;
    std::uint64_t count = 0;
    double mean = 0;
    const auto percentile_requests = count_requests([&]() noexcept { percentile = view.percentile(90); });
    const auto min_requests = count_requests([&]() noexcept { min = view.min(); });
    const auto max_requests = count_requests([&]() noexcept { max = view.max(); });
    const auto mean_requests = count_requests([&]() noexcept { mean = view.mean(); });
    const auto count_query_requests = count_requests([&]() noexcept { count = view.count(); });
    const auto merge_requests = count_requests([&]() noexcept { histogram.merge(source); });
    const auto merged_count = histogram.count();
    const auto reset_requests = count_requests([&]() noexcept { histogram.reset(); });

    std::printf("Allocation requests: percentile=%zu min=%zu max=%zu mean=%zu count=%zu merge=%zu reset=%zu\n",
                percentile_requests, min_requests, max_requests, mean_requests,
                count_query_requests, merge_requests, reset_requests);
    EXPECT_EQ(percentile_requests, 0u);
    EXPECT_EQ(min_requests, 0u);
    EXPECT_EQ(max_requests, 0u);
    EXPECT_EQ(mean_requests, 0u);
    EXPECT_EQ(count_query_requests, 0u);
    EXPECT_EQ(merge_requests, 0u);
    EXPECT_EQ(reset_requests, 0u);
    EXPECT_EQ(percentile, 9u);
    EXPECT_EQ(min, 3u);
    EXPECT_EQ(max, 9u);
    EXPECT_DOUBLE_EQ(mean, 6.0);
    EXPECT_EQ(count, 2u);
    EXPECT_EQ(merged_count, 3u);
    EXPECT_EQ(histogram.count(), 0u);
}
