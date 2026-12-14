#include <lowlat/async_logger.hpp>
#include <lowlat/latency_histogram.hpp>
#include <lowlat/memory_pool.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <thread>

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

namespace {

using lowlat::AsyncLogger;
using lowlat::LogLevel;
using lowlat::LogSubmission;
using Clock = std::chrono::steady_clock;

class AllocationLogDirectory {
public:
    AllocationLogDirectory() {
        const auto base = std::filesystem::temp_directory_path();
        const auto tick = std::to_string(lowlat::Timer::now_ns());
        for (unsigned i = 0; i < 128; ++i) {
            auto path = base / ("lowlat-alloc-" + tick + "-" + std::to_string(i));
            if (std::filesystem::create_directory(path)) {
                directory = std::move(path);
                return;
            }
        }
        throw std::runtime_error("Cannot reserve an allocation-test directory");
    }

    ~AllocationLogDirectory() {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }

    std::filesystem::path directory;
};

void ordinary_control() {
    void* (*volatile alloc)(std::size_t) = &::operator new;
    void (*volatile release)(void*) noexcept = &::operator delete;
    release(alloc(37));
}

void aligned_control() {
    void* (*volatile alloc)(std::size_t, std::align_val_t) = &::operator new;
    void (*volatile release)(void*, std::align_val_t) noexcept = &::operator delete;
    release(alloc(128, std::align_val_t{128}), std::align_val_t{128});
}

struct LoggerCounts {
    bool prepared = false;
    std::size_t accepted = 0;
    std::size_t full = 0;
    std::size_t other = 0;
    Requests before;
    Requests workload;
    Requests after;
};

LoggerCounts measured_submissions(AsyncLogger<>& logger, unsigned producer, std::size_t target,
                                  bool prepared) {
    LoggerCounts result;
    result.prepared = prepared;
    result.before = measure_requests(ordinary_control);
    // Check the test deadline and back off outside each tracked logger call.
    const auto deadline = Clock::now() + std::chrono::seconds(90);
    while (result.prepared && result.accepted < target && Clock::now() < deadline) {
        LogSubmission submission;
        {
            const TrackingScope tracking(result.workload);
            submission = logger.log_result(LogLevel::Info, "{} {} {} {}", producer,
                                           result.accepted, result.accepted * 31 + producer * 17,
                                           result.accepted % 2 == 0);
        }
        if (submission == LogSubmission::Accepted) {
            ++result.accepted;
        } else if (submission == LogSubmission::Full) {
            ++result.full;
            std::this_thread::sleep_for(std::chrono::microseconds(10));
        } else {
            ++result.other;
            break;
        }
    }
    result.after = measure_requests(aligned_control);
    return result;
}

std::string_view record_body(std::string_view line) {
    const auto end = line.find("] [");
    return end == std::string_view::npos ? std::string_view{} : line.substr(end + 2);
}

bool read_number(std::string_view& text, std::size_t& value) {
    const auto space = text.find(' ');
    if (space == std::string_view::npos) {
        return false;
    }
    const auto end = text.data() + space;
    const auto result = std::from_chars(text.data(), end, value);
    text.remove_prefix(space + 1);
    return result.ec == std::errc{} && result.ptr == end;
}

template <std::size_t Producers>
void verify_workload(const std::filesystem::path& file, const AsyncLogger<>& logger,
                     const std::array<LoggerCounts, Producers>& counts, std::size_t target) {
    std::size_t full = 0;
    std::size_t accepted = 0;
    std::size_t other = 0;
    for (std::size_t i = 0; i < Producers; ++i) {
        const auto& count = counts[i];
        SCOPED_TRACE(i);
        std::printf("producer=%zu attempts=%zu accepted=%zu full=%zu other=%zu\n", i,
                    count.accepted + count.full + count.other, count.accepted, count.full,
                    count.other);
        EXPECT_TRUE(count.prepared);
        EXPECT_EQ(count.accepted, target);
        EXPECT_EQ(count.other, 0u);
        expect_requests("ordinary before", count.before, 1, 1);
        expect_requests("submissions", count.workload);
        expect_requests("aligned after", count.after, 1, 1);
        full += count.full;
        accepted += count.accepted;
        other += count.other;
    }
    EXPECT_EQ(logger.registered_producers(), Producers);
    EXPECT_EQ(logger.dropped_count(), full);
    std::printf("total attempts=%zu accepted=%zu full=%zu other=%zu\n", accepted + full + other,
                accepted, full, other);

    std::ifstream input(file);
    ASSERT_TRUE(input.is_open());
    std::array<std::size_t, Producers> next{};
    std::string line;
    while (std::getline(input, line)) {
        auto body = record_body(line);
        ASSERT_EQ(body.substr(0, 7), "[INFO] ");
        body.remove_prefix(7);
        std::size_t producer = 0;
        std::size_t sequence = 0;
        std::size_t payload = 0;
        ASSERT_TRUE(read_number(body, producer));
        ASSERT_TRUE(read_number(body, sequence));
        ASSERT_TRUE(read_number(body, payload));
        ASSERT_LT(producer, Producers);
        ASSERT_LT(sequence, target);
        ASSERT_EQ(sequence, next[producer]++);
        ASSERT_EQ(payload, sequence * 31 + producer * 17);
        ASSERT_EQ(body, sequence % 2 == 0 ? "true" : "false");
    }
    EXPECT_TRUE(input.eof());
    EXPECT_FALSE(input.bad());
    for (auto seen : next) {
        EXPECT_EQ(seen, target);
    }
}

void expect_bodies(const std::filesystem::path& file,
                   std::initializer_list<std::string_view> expected) {
    std::ifstream input(file);
    ASSERT_TRUE(input.is_open());
    std::string line;
    for (auto body : expected) {
        ASSERT_TRUE(std::getline(input, line));
        EXPECT_EQ(record_body(line), body);
    }
    EXPECT_FALSE(std::getline(input, line));
    EXPECT_TRUE(input.eof());
    EXPECT_FALSE(input.bad());
}

struct PausedAllocationConsumer {
    static inline std::atomic<bool> paused{false};
    static inline std::atomic<bool> resume{false};

    static void at(lowlat::detail::LoggerTestPoint point) noexcept {
        if (point == lowlat::detail::LoggerTestPoint::BeforeVisit) {
            paused.store(true, std::memory_order_release);
            while (!resume.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        }
    }

    ~PausedAllocationConsumer() { resume.store(true, std::memory_order_release); }
};

void expect_rejected(AsyncLogger<>& logger, LogSubmission expected) {
    const auto registered = logger.registered_producers();
    const auto full = logger.dropped_count();
    constexpr std::size_t attempts = 100'000;
    std::size_t matches = 0;
    const auto requests = measure_requests([&] {
        for (std::size_t i = 0; i < attempts; ++i) {
            matches += logger.log_result(LogLevel::Info, "rejected {}", i) == expected;
        }
    });
    expect_requests("lifecycle rejections", requests);
    std::printf("lifecycle attempts=%zu matching=%zu\n", attempts, matches);
    EXPECT_EQ(matches, attempts);
    EXPECT_EQ(logger.registered_producers(), registered);
    EXPECT_EQ(logger.dropped_count(), full);
}

}  // namespace

TEST(AsyncLoggerAllocationTest, SeparatesColdRegistrationFromRepeatedPreparation) {
    const AllocationLogDirectory output;
    const auto explicit_file = output.directory / "explicit";
    const auto automatic_file = output.directory / "automatic";
    AsyncLogger<> explicit_logger(explicit_file);
    AsyncLogger<> automatic_logger(automatic_file);
    bool prepared = false;
    bool logged = false;
    const auto explicit_requests = measure_requests([&] { prepared = explicit_logger.prepare_producer(); });
    const auto automatic_requests =
        measure_requests([&] { logged = automatic_logger.log(LogLevel::Info, "automatic"); });
    bool reused = true;
    const auto repeated = measure_requests([&] {
        for (unsigned i = 0; i < 1000; ++i) {
            reused &= explicit_logger.prepare_producer();
            reused &= automatic_logger.prepare_producer();
        }
    });
    std::printf("explicit cold: allocations=%zu deallocations=%zu\n",
                explicit_requests.allocations, explicit_requests.deallocations);
    std::printf("automatic cold: allocations=%zu deallocations=%zu\n",
                automatic_requests.allocations, automatic_requests.deallocations);
    EXPECT_TRUE(prepared);
    EXPECT_TRUE(logged);
    EXPECT_TRUE(reused);
    EXPECT_GT(explicit_requests.allocations, 0u);
    EXPECT_GT(automatic_requests.allocations, 0u);
    expect_requests("2000 repeated preparations", repeated);
    EXPECT_EQ(explicit_logger.registered_producers(), 1u);
    EXPECT_EQ(automatic_logger.registered_producers(), 1u);
    EXPECT_TRUE(explicit_logger.log(LogLevel::Info, "explicit"));
    explicit_logger.stop();
    automatic_logger.stop();
    expect_bodies(explicit_file, {"[INFO] explicit"});
    expect_bodies(automatic_file, {"[INFO] automatic"});
}

TEST(AsyncLoggerAllocationTest, SubmitsOneMillionRecordsWithoutRequests) {
    const AllocationLogDirectory output;
    const auto file = output.directory / "million";
    AsyncLogger<> logger(file);
    constexpr std::size_t target = 1'000'000;
    const bool prepared = logger.prepare_producer();
    const std::array<LoggerCounts, 1> counts{measured_submissions(logger, 0, target, prepared)};
    logger.stop();
    verify_workload(file, logger, counts, target);
}

TEST(AsyncLoggerAllocationTest, TracksFourProducersIndependently) {
    const AllocationLogDirectory output;
    const auto file = output.directory / "four";
    AsyncLogger<> logger(file);
    constexpr std::size_t target = 100'000;
    std::array<std::promise<void>, 4> ready;
    std::promise<void> begin;
    const auto start = begin.get_future().share();
    std::array<std::future<LoggerCounts>, 4> producers;
    try {
        for (unsigned i = 0; i < producers.size(); ++i) {
            producers[i] = std::async(std::launch::async, [&, i] {
                bool prepared = false;
                try {
                    prepared = logger.prepare_producer();
                    ready[i].set_value();
                } catch (...) {
                    ready[i].set_exception(std::current_exception());
                    throw;
                }
                start.wait();
                return measured_submissions(logger, i, target, prepared);
            });
        }
    } catch (...) {
        begin.set_value();
        throw;
    }
    for (auto& producer : ready) {
        producer.get_future().wait();
    }
    begin.set_value();
    std::array<LoggerCounts, 4> counts{};
    for (unsigned i = 0; i < producers.size(); ++i) {
        counts[i] = producers[i].get();
    }
    logger.stop();
    verify_workload(file, logger, counts, target);
}

TEST(AsyncLoggerAllocationTest, RejectsFullQueueWithoutRequestsAndRecovers) {
    const AllocationLogDirectory output;
    const auto file = output.directory / "full";
    PausedAllocationConsumer::paused.store(false, std::memory_order_relaxed);
    PausedAllocationConsumer::resume.store(false, std::memory_order_relaxed);
    AsyncLogger<2, PausedAllocationConsumer> logger(file);
    const PausedAllocationConsumer release_on_exit;
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (!PausedAllocationConsumer::paused.load(std::memory_order_acquire) &&
           Clock::now() < deadline) {
        std::this_thread::yield();
    }
    ASSERT_TRUE(PausedAllocationConsumer::paused.load(std::memory_order_acquire));
    ASSERT_TRUE(logger.prepare_producer());
    ASSERT_TRUE(logger.log(LogLevel::Info, "first"));
    ASSERT_TRUE(logger.log(LogLevel::Info, "second"));
    constexpr unsigned attempts = 100'000;
    unsigned full = 0;
    const auto requests = measure_requests([&] {
        for (unsigned i = 0; i < attempts; ++i) {
            full += logger.log_result(LogLevel::Info, "discard {}", i) == LogSubmission::Full;
        }
    });
    expect_requests("full rejections", requests);
    std::printf("full attempts=%u rejected=%u\n", attempts, full);
    EXPECT_EQ(full, attempts);
    EXPECT_EQ(logger.dropped_count(), attempts);
    PausedAllocationConsumer::resume.store(true, std::memory_order_release);
    logger.flush();
    bool recovered = false;
    expect_requests("recovery", measure_requests([&] { recovered = logger.log(LogLevel::Info, "recovered"); }));
    EXPECT_TRUE(recovered);
    logger.stop();
    EXPECT_EQ(logger.dropped_count(), attempts);
    expect_bodies(file, {"[INFO] first", "[INFO] second", "[INFO] recovered"});
}

TEST(AsyncLoggerAllocationTest, CapturesMacroArgumentsWithoutRequests) {
    const AllocationLogDirectory output;
    const auto file = output.directory / "macros";
    AsyncLogger<> logger(file);
    ASSERT_TRUE(logger.prepare_producer());
    unsigned accepted = 0;
    const auto requests = measure_requests([&] {
        accepted += LOG_DEBUG(logger, "zero");
        accepted += LOG_INFO(logger, "signed {}", -7);
        accepted += LOG_WARN(logger, "{} {}", 42u, true);
        accepted += LOG_ERROR(logger, "{} {} {}", 1.5f, 2.25, false);
        accepted += LOG_INFO(logger, "{{}} {} {} {} {}", -9, 17u, true, 0.5);
    });
    expect_requests("five macro calls", requests);
    EXPECT_EQ(accepted, 5u);
    logger.stop();
    expect_bodies(file, {"[DEBUG] zero", "[INFO] signed -7", "[WARN] 42 true",
                         "[ERROR] 1.5 2.25 false", "[INFO] {} -9 17 true 0.5"});
}

TEST(AsyncLoggerAllocationTest, AlternatesCachedLoggersWithoutRequests) {
    const AllocationLogDirectory output;
    const auto first_file = output.directory / "first";
    const auto second_file = output.directory / "second";
    AsyncLogger<> first(first_file);
    AsyncLogger<> second(second_file);
    ASSERT_TRUE(first.prepare_producer());
    ASSERT_TRUE(second.prepare_producer());
    unsigned accepted = 0;
    const auto requests = measure_requests([&] {
        for (unsigned i = 0; i < 1024; ++i) {
            accepted += first.log(LogLevel::Info, "first {}", i);
            accepted += second.log(LogLevel::Info, "second {}", i);
        }
    });
    expect_requests("2048 alternating submissions", requests);
    EXPECT_EQ(accepted, 2048u);
    EXPECT_EQ(first.registered_producers(), 1u);
    EXPECT_EQ(second.registered_producers(), 1u);
    first.stop();
    second.stop();
    EXPECT_EQ(first.dropped_count(), 0u);
    EXPECT_EQ(second.dropped_count(), 0u);
    for (const auto* label : {"first", "second"}) {
        std::ifstream input(output.directory / label);
        ASSERT_TRUE(input.is_open());
        std::string line;
        for (unsigned i = 0; i < 1024; ++i) {
            ASSERT_TRUE(std::getline(input, line));
            ASSERT_EQ(record_body(line), std::string("[INFO] ") + label + " " + std::to_string(i));
        }
        EXPECT_FALSE(std::getline(input, line));
        EXPECT_TRUE(input.eof());
        EXPECT_FALSE(input.bad());
    }
}

TEST(AsyncLoggerAllocationTest, RejectsStoppedLoggerWithoutRequests) {
    const AllocationLogDirectory output;
    AsyncLogger<> logger(output.directory / "stopped");
    ASSERT_TRUE(logger.prepare_producer());
    logger.stop();
    expect_rejected(logger, LogSubmission::Stopped);
    auto unregistered = std::async(std::launch::async, [&] { expect_rejected(logger, LogSubmission::Stopped); });
    unregistered.get();
    EXPECT_EQ(logger.registered_producers(), 1u);
}

#if defined(__linux__)
TEST(AsyncLoggerAllocationTest, RejectsFailedLoggerWithoutRequests) {
    ASSERT_TRUE(std::filesystem::exists("/dev/full"));
    AsyncLogger<> logger("/dev/full");
    ASSERT_TRUE(logger.prepare_producer());
    ASSERT_TRUE(logger.log(LogLevel::Info, "trigger output failure"));
    ASSERT_THROW(logger.stop(), std::ios_base::failure);
    expect_rejected(logger, LogSubmission::Failed);
}
#endif

TEST(AsyncLoggerAllocationTest, RestoresNestedTrackingAndIsolatesThreads) {
    std::atomic<bool> begin{false};
    std::atomic<bool> finished{false};
    auto worker = std::async(std::launch::async, [&] {
        while (!begin.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        const auto tracked = measure_requests(aligned_control);
        ordinary_control();
        finished.store(true, std::memory_order_release);
        return tracked;
    });
    Requests inner;
    const auto outer = measure_requests([&] {
        ordinary_control();
        inner = measure_requests(aligned_control);
        begin.store(true, std::memory_order_release);
        while (!finished.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        ordinary_control();
    });
    ordinary_control();
    expect_requests("restored outer tracker", outer, 2, 2);
    expect_requests("nested tracker", inner, 1, 1);
    expect_requests("other thread tracker", worker.get(), 1, 1);
    EXPECT_EQ(active_requests, nullptr);
}
