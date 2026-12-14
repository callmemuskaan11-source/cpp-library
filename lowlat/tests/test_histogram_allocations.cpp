#include <lowlat/latency_histogram.hpp>
#include <lowlat/memory_pool.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>

#include <gtest/gtest.h>

namespace {

struct Requests {
    std::size_t allocations = 0;
    std::size_t deallocations = 0;
};

// Observe calls to the replacement C++ operators on the current thread.
// This does not intercept direct malloc/free calls, other allocator APIs,
// or operations on untracked threads.
thread_local Requests* active_requests = nullptr;

class TrackingScope {
public:
    explicit TrackingScope(Requests& requests) noexcept : previous_(active_requests) {
        active_requests = &requests;
    }
    TrackingScope(const TrackingScope&) = delete;
    TrackingScope& operator=(const TrackingScope&) = delete;
    ~TrackingScope() { active_requests = previous_; }

private:
    Requests* previous_;
};

void* allocate(std::size_t size, std::size_t alignment = __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
    if (active_requests != nullptr) {
        ++active_requests->allocations;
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

void deallocate(void* ptr) noexcept {
    if (active_requests != nullptr) {
        ++active_requests->deallocations;
    }
    std::free(ptr);
}

template <typename Operation>
Requests measure_requests(Operation operation) noexcept(noexcept(operation())) {
    Requests requests;
    const TrackingScope tracking(requests);
    operation();
    return requests;
}

template <typename Operation>
std::size_t count_requests(Operation operation) noexcept {
    static_assert(noexcept(operation()));
    return measure_requests(operation).allocations;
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

void operator delete(void* ptr) noexcept { deallocate(ptr); }
void operator delete[](void* ptr) noexcept { deallocate(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { deallocate(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { deallocate(ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept { deallocate(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { deallocate(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { deallocate(ptr); }
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept { deallocate(ptr); }
void operator delete(void* ptr, const std::nothrow_t&) noexcept { deallocate(ptr); }
void operator delete[](void* ptr, const std::nothrow_t&) noexcept { deallocate(ptr); }
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { deallocate(ptr); }
void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { deallocate(ptr); }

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

namespace {

using lowlat::MemoryPool;

void expect_requests(const char* name, Requests actual, std::size_t allocations = 0,
                     std::size_t deallocations = 0) {
    std::printf("%s: allocations=%zu deallocations=%zu\n", name, actual.allocations,
                actual.deallocations);
    EXPECT_EQ(actual.allocations, allocations) << name;
    EXPECT_EQ(actual.deallocations, deallocations) << name;
}

template <typename Allocate, typename Deallocate, typename... Args>
void check_replacement(const char* name, std::size_t alignment,
                       Allocate allocate_request, Deallocate deallocate_request, Args... args) {
    // Direct calls through volatile function pointers are observable, unlike
    // matching new/delete expressions whose allocations may be elided.
    Allocate volatile alloc = allocate_request;
    Deallocate volatile dealloc = deallocate_request;
    void* ptr = nullptr;
    const auto allocation = measure_requests([&] { ptr = alloc(37, args...); });
    ASSERT_NE(ptr, nullptr) << name;
    const bool aligned = reinterpret_cast<std::uintptr_t>(ptr) % alignment == 0;
    const auto deallocation = measure_requests([&]() noexcept { dealloc(ptr, args...); });
    EXPECT_TRUE(aligned) << name;
    expect_requests(name, allocation, 1, 0);
    expect_requests(name, deallocation, 0, 1);
}

void observe_address(const void*) noexcept {}
using ObserveAddress = void (*)(const void*) noexcept;
ObserveAddress volatile escape_address = &observe_address;

std::uint64_t read_value(const std::uint64_t* value) noexcept { return *value; }
using ReadValue = std::uint64_t (*)(const std::uint64_t*) noexcept;
ReadValue volatile observe_value = &read_value;

}  // namespace

TEST(AllocationTrackerTest, DetectsScalarArrayAlignedAndNothrowRequests) {
    using New = void* (*)(std::size_t);
    using Delete = void (*)(void*) noexcept;
    using AlignedNew = void* (*)(std::size_t, std::align_val_t);
    using AlignedDelete = void (*)(void*, std::align_val_t) noexcept;
    using NothrowNew = void* (*)(std::size_t, const std::nothrow_t&) noexcept;
    using NothrowDelete = void (*)(void*, const std::nothrow_t&) noexcept;
    using AlignedNothrowNew = void* (*)(std::size_t, std::align_val_t, const std::nothrow_t&) noexcept;
    using AlignedNothrowDelete = void (*)(void*, std::align_val_t, const std::nothrow_t&) noexcept;

    constexpr auto ordinary = __STDCPP_DEFAULT_NEW_ALIGNMENT__;
    constexpr auto alignment = std::align_val_t{128};
    check_replacement<New, Delete>("scalar", ordinary, &::operator new, &::operator delete);
    check_replacement<New, Delete>("array", ordinary, &::operator new[], &::operator delete[]);
    check_replacement<AlignedNew, AlignedDelete>(
        "aligned scalar", 128, &::operator new, &::operator delete, alignment);
    check_replacement<AlignedNew, AlignedDelete>(
        "aligned array", 128, &::operator new[], &::operator delete[], alignment);
    check_replacement<NothrowNew, NothrowDelete>(
        "nothrow scalar", ordinary, &::operator new, &::operator delete, std::nothrow);
    check_replacement<NothrowNew, NothrowDelete>(
        "nothrow array", ordinary, &::operator new[], &::operator delete[], std::nothrow);
    check_replacement<AlignedNothrowNew, AlignedNothrowDelete>(
        "aligned nothrow scalar", 128, &::operator new, &::operator delete, alignment, std::nothrow);
    check_replacement<AlignedNothrowNew, AlignedNothrowDelete>(
        "aligned nothrow array", 128, &::operator new[], &::operator delete[], alignment, std::nothrow);
}

TEST(MemoryPoolAllocationTest, InitializesAndDestroysEmptyPoolWithoutRequests) {
    constexpr std::size_t capacity = 1024;
    using Pool = MemoryPool<std::uint64_t, capacity>;
    alignas(Pool) std::byte storage[sizeof(Pool)];
    Pool* pool = nullptr;
    std::size_t available = 0;
    const auto construction = measure_requests([&]() noexcept {
        pool = ::new (static_cast<void*>(storage)) Pool;
        escape_address(pool);
        available = pool->available();
    });
    const auto destruction = measure_requests([&]() noexcept { pool->~Pool(); });
    EXPECT_EQ(available, capacity);
    expect_requests("empty pool construction and initialization", construction);
    expect_requests("empty pool destruction", destruction);
}

TEST(MemoryPoolAllocationTest, CompletesOneMillionCyclesWithoutRequests) {
    constexpr std::size_t capacity = 1024;
    constexpr std::uint64_t cycles = 1'000'000;
    std::uint64_t completed = 0;
    std::uint64_t checksum = 0;
    std::size_t available = 0;
    const auto actual = measure_requests([&]() noexcept {
        MemoryPool<std::uint64_t, capacity> pool;
        for (std::uint64_t i = 1; i <= cycles; ++i) {
            auto* value = pool.create(i);
            if (value == nullptr) {
                break;
            }

            // An opaque read makes the constructed value and slot address
            // observable even in an optimized build.
            const auto observed = observe_value(value);
            const auto used_one_slot = pool.available() == capacity - 1;
            pool.destroy(value);
            available = pool.available();
            if (observed != i || !used_one_slot || available != capacity) {
                break;
            }
            checksum += observed;
            ++completed;
        }
    });
    std::printf("cycles=%llu checksum=%llu final_available=%zu\n",
                static_cast<unsigned long long>(completed), static_cast<unsigned long long>(checksum),
                available);
    EXPECT_EQ(completed, cycles);
    EXPECT_EQ(checksum, cycles * (cycles + 1) / 2);
    EXPECT_EQ(available, capacity);
    expect_requests("one million create/destroy cycles", actual);
}

namespace {

template <std::size_t Alignment>
struct alignas(Alignment) ReuseValue {
    std::uint64_t value;
};

template <typename T>
void verify_full_capacity_reuse(const char* name, std::size_t rounds) {
    constexpr std::size_t capacity = 17;
    std::array<T*, capacity> values{};
    std::array<std::uintptr_t, capacity> first_addresses{};
    std::array<std::uintptr_t, capacity> addresses{};
    std::size_t completed = 0;
    std::size_t created = 0;
    std::size_t destroyed = 0;
    std::size_t exhausted = 0;
    const auto actual = measure_requests([&]() noexcept {
        MemoryPool<T, capacity> pool;
        for (std::size_t round = 0; round < rounds; ++round) {
            const auto first_value = static_cast<std::uint64_t>(round * capacity);
            for (std::size_t i = 0; i < capacity; ++i) {
                auto* value = pool.create(T{first_value + i});
                if (value == nullptr) {
                    return;
                }
                ++created;
                values[i] = value;
                addresses[i] = reinterpret_cast<std::uintptr_t>(value);
                if (addresses[i] % alignof(T) != 0) {
                    return;
                }
            }
            std::sort(addresses.begin(), addresses.end());
            if (std::adjacent_find(addresses.begin(), addresses.end()) != addresses.end()) {
                return;
            }
            if (round == 0) {
                first_addresses = addresses;
            }
            if (addresses != first_addresses || pool.available() != 0 ||
                pool.create(T{0}) != nullptr) {
                return;
            }
            ++exhausted;

            for (std::size_t i = 0; i < capacity; ++i) {
                const auto index = (5 * i + 3) % capacity;
                if (observe_value(&values[index]->value) != first_value + index) {
                    return;
                }
                pool.destroy(values[index]);
                ++destroyed;
            }
            if (pool.available() != capacity) {
                return;
            }
            ++completed;
        }
    });
    std::printf("%s: alignment=%zu slots=%zu rounds=%zu created=%zu destroyed=%zu exhausted=%zu\n",
                name, alignof(T), capacity, completed, created, destroyed, exhausted);
    EXPECT_EQ(completed, rounds);
    EXPECT_EQ(created, rounds * capacity);
    EXPECT_EQ(destroyed, created);
    EXPECT_EQ(exhausted, rounds);
    expect_requests(name, actual);
}

struct Lifetimes {
    std::size_t constructed = 0;
    std::size_t destroyed = 0;
    std::size_t live = 0;
};

struct CountedValue {
    explicit CountedValue(Lifetimes& counts) noexcept : counts(counts) {
        ++counts.constructed;
        ++counts.live;
    }

    ~CountedValue() noexcept {
        ++counts.destroyed;
        --counts.live;
    }

    Lifetimes& counts;
};

struct ResourceOwner {
    explicit ResourceOwner(std::uint64_t value) : resource(std::make_unique<std::uint64_t>(value)) {
        escape_address(resource.get());
    }

    std::unique_ptr<std::uint64_t> resource;
};

}  // namespace

TEST(MemoryPoolAllocationTest, ReusesAllSlotsAfterOutOfOrderDestruction) {
    verify_full_capacity_reuse<ReuseValue<alignof(std::uint64_t)>>("ordinary full-capacity reuse", 64);
}

TEST(MemoryPoolAllocationTest, CleansUpNonTrivialObjectsWithoutRequests) {
    constexpr std::size_t cycles = 4096;
    constexpr std::size_t remaining = 3;
    Lifetimes counts;
    std::size_t live_before_cleanup = 0;
    std::size_t destroyed_before_cleanup = 0;
    const auto actual = measure_requests([&]() noexcept {
        MemoryPool<CountedValue, remaining> pool;
        for (std::size_t i = 0; i < cycles; ++i) {
            auto* object = pool.create(counts);
            if (object == nullptr) {
                return;
            }
            escape_address(object);
            pool.destroy(object);
        }
        for (std::size_t i = 0; i < remaining; ++i) {
            auto* object = pool.create(counts);
            if (object == nullptr) {
                return;
            }
            escape_address(object);
        }
        live_before_cleanup = counts.live;
        destroyed_before_cleanup = counts.destroyed;
    });
    std::printf("non-trivial lifetimes: constructed=%zu destroyed_before_cleanup=%zu "
                "live_before_cleanup=%zu destroyed=%zu live=%zu\n",
                counts.constructed, destroyed_before_cleanup, live_before_cleanup,
                counts.destroyed, counts.live);
    EXPECT_EQ(destroyed_before_cleanup, cycles);
    EXPECT_EQ(live_before_cleanup, remaining);
    EXPECT_EQ(counts.constructed, cycles + remaining);
    EXPECT_EQ(counts.destroyed, counts.constructed);
    EXPECT_EQ(counts.live, 0u);
    expect_requests("non-trivial cycles and automatic cleanup", actual);
}

TEST(MemoryPoolAllocationTest, ReusesOverAlignedSlotsWithoutRequests) {
    static_assert(alignof(ReuseValue<256>) == 256);
    verify_full_capacity_reuse<ReuseValue<256>>("over-aligned full-capacity reuse", 32);
}

TEST(MemoryPoolAllocationTest, ObservesOnlyElementOwnedAllocationAndRelease) {
    MemoryPool<ResourceOwner, 1> pool;
    ResourceOwner* owner = nullptr;
    const auto construction = measure_requests([&] { owner = pool.create(42); });
    ASSERT_NE(owner, nullptr);
    EXPECT_EQ(pool.available(), 0u);
    ASSERT_NE(owner->resource, nullptr);
    EXPECT_EQ(*owner->resource, 42u);
    const auto destruction = measure_requests([&]() noexcept { pool.destroy(owner); });
    EXPECT_EQ(pool.available(), 1u);
    expect_requests("element-owned allocation", construction, 1, 0);
    expect_requests("element-owned release", destruction, 0, 1);
}
