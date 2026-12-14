#include <lowlat/latency_histogram.hpp>
#include <lowlat/memory_pool.hpp>
#include <lowlat/timer.hpp>

#include <benchmark/benchmark.h>

#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>

#if defined(__linux__)
#include <sched.h>
#endif

namespace {

constexpr std::size_t kCapacity = 1024;
constexpr std::size_t kWarmupPairs = 100'000;
constexpr std::size_t kMeasuredPairs = 1'000'000;
constexpr std::size_t kRepetitions = 5;

struct Payload64 {
    explicit Payload64(std::uint64_t value) noexcept {
        for (std::size_t i = 0; i < words.size(); ++i) {
            words[i] = value + i;
        }
    }

    ~Payload64() noexcept { benchmark::DoNotOptimize(words.back()); }

    std::array<std::uint64_t, 8> words;
};

static_assert(sizeof(Payload64) == 64);

template <typename T>
struct PoolStrategy {
    using Value = T;
    lowlat::MemoryPool<T, kCapacity> pool;

    T* create(std::uint64_t value) { return pool.create(value); }
    void destroy(T* value) noexcept { pool.destroy(value); }
    bool ready() const noexcept { return pool.available() == kCapacity; }
};

template <typename T>
struct NewDeleteStrategy {
    using Value = T;

    T* create(std::uint64_t value) { return new T(value); }
    void destroy(T* value) noexcept { delete value; }
    bool ready() const noexcept { return true; }
};

template <typename T>
struct AllocatorStrategy {
    using Value = T;
    using Allocator = std::allocator<T>;
    using Traits = std::allocator_traits<Allocator>;
    Allocator allocator;

    T* create(std::uint64_t value) {
        T* object = Traits::allocate(allocator, 1);
        // Both benchmark payload constructors are nonthrowing.
        static_assert(std::is_nothrow_constructible_v<T, std::uint64_t&>);
        Traits::construct(allocator, object, value);
        return object;
    }

    void destroy(T* value) noexcept {
        Traits::destroy(allocator, value);
        Traits::deallocate(allocator, value, 1);
    }

    bool ready() const noexcept { return true; }
};

// Use the same call boundary and optimizer barriers for all three strategies.
// The separate calls keep the compiler from seeing a matched new/delete pair
// in one function. Verify the generated heap operator calls in the binary.
#if defined(__GNUC__) || defined(__clang__)
#define LOWLAT_BENCH_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define LOWLAT_BENCH_NOINLINE __declspec(noinline)
#else
#define LOWLAT_BENCH_NOINLINE
#endif

template <typename Strategy>
LOWLAT_BENCH_NOINLINE typename Strategy::Value* create_object(Strategy& strategy,
                                                              std::uint64_t value) {
    auto* object = strategy.create(value);
    const auto* observed = object;
    benchmark::DoNotOptimize(observed);
    benchmark::ClobberMemory();
    return object;
}

template <typename Strategy>
LOWLAT_BENCH_NOINLINE void destroy_object(Strategy& strategy,
                                         typename Strategy::Value* object) noexcept {
    const auto* observed = object;
    benchmark::DoNotOptimize(observed);
    benchmark::ClobberMemory();
    strategy.destroy(object);
}

#undef LOWLAT_BENCH_NOINLINE

struct Work {
    std::size_t created = 0;
    std::size_t destroyed = 0;
    std::uint64_t checksum = 0;
    bool valid_payloads = true;
};

template <typename T>
void validate(Work& work, const T* value, std::uint64_t expected) noexcept {
    work.valid_payloads &= reinterpret_cast<std::uintptr_t>(value) % alignof(T) == 0;
    if constexpr (std::is_same_v<T, std::uint64_t>) {
        work.valid_payloads &= *value == expected;
        work.checksum += *value;
    } else {
        for (std::size_t i = 0; i < value->words.size(); ++i) {
            work.valid_payloads &= value->words[i] == expected + i;
        }
        work.checksum += value->words.front();
    }
}

enum class Mode { throughput, split_latency, pair_latency };

struct Histograms {
    lowlat::LatencyHistogram first;
    lowlat::LatencyHistogram second;
};

std::uint64_t difference(std::uint64_t begin, std::uint64_t end) {
    if (end < begin) {
        throw std::runtime_error("Timer moved backward");
    }
    return end - begin;
}

template <Mode Measurement, typename Strategy>
Work run_immediate(Strategy& strategy, std::size_t count, Histograms* histograms = nullptr) {
    Work work;
    for (std::size_t i = 1; i <= count; ++i) {
        std::uint64_t start = 0;
        if constexpr (Measurement != Mode::throughput) {
            start = lowlat::Timer::now_ns();
        }
        auto* value = create_object(strategy, i);
        std::uint64_t constructed = 0;
        if constexpr (Measurement == Mode::split_latency) {
            constructed = lowlat::Timer::now_ns();
        }
        if (value == nullptr) {
            throw std::runtime_error("Unexpected exhaustion");
        }
        validate(work, value, i);
        std::uint64_t before_destroy = 0;
        if constexpr (Measurement == Mode::split_latency) {
            before_destroy = lowlat::Timer::now_ns();
        }
        destroy_object(strategy, value);
        if constexpr (Measurement != Mode::throughput) {
            const auto end = lowlat::Timer::now_ns();
            if constexpr (Measurement == Mode::split_latency) {
                histograms->first.record(difference(start, constructed));
                histograms->second.record(difference(before_destroy, end));
            } else {
                histograms->first.record(difference(start, end));
            }
        }
        ++work.created;
        ++work.destroyed;
    }
    return work;
}

template <typename Strategy>
Work run_batch(Strategy& strategy, std::size_t count, std::size_t batch,
               std::array<typename Strategy::Value*, kCapacity>& live,
               const std::array<std::size_t, kCapacity>& release_order) {
    Work work;
    for (std::size_t first = 1; first <= count; first += batch) {
        std::size_t filled = 0;
        try {
            for (; filled < batch; ++filled) {
                live[filled] = create_object(strategy, first + filled);
                if (live[filled] == nullptr) {
                    throw std::runtime_error("Unexpected exhaustion");
                }
            }
        } catch (...) {
            while (filled != 0) {
                destroy_object(strategy, live[--filled]);
            }
            throw;
        }
        work.created += filled;
        for (std::size_t i = 0; i < batch; ++i) {
            validate(work, live[i], first + i);
        }
        for (std::size_t i = 0; i < batch; ++i) {
            destroy_object(strategy, live[release_order[i]]);
        }
        work.destroyed += batch;
    }
    return work;
}

template <typename Strategy>
void verify_work(const Strategy& strategy, const Work& work, std::size_t expected) {
    const auto count = static_cast<std::uint64_t>(expected);
    if (work.created != expected || work.destroyed != expected || !work.valid_payloads ||
        work.checksum != count * (count + 1) / 2 || !strategy.ready()) {
        throw std::runtime_error("Invalid operation count, payload, checksum, or final capacity");
    }
}

void report_histogram(benchmark::State& state, const lowlat::LatencyHistogram& histogram,
                      const std::string& prefix, std::size_t expected) {
    if (histogram.count() != expected) {
        throw std::runtime_error("Incorrect latency sample count");
    }
    state.counters[prefix + "samples"] = static_cast<double>(histogram.count());
    state.counters[prefix + "min_ns"] = static_cast<double>(histogram.min());
    state.counters[prefix + "mean_ns"] = histogram.mean();
    state.counters[prefix + "p50_ns"] = static_cast<double>(histogram.percentile(50));
    state.counters[prefix + "p90_ns"] = static_cast<double>(histogram.percentile(90));
    state.counters[prefix + "p99_ns"] = static_cast<double>(histogram.percentile(99));
    state.counters[prefix + "p999_ns"] = static_cast<double>(histogram.percentile(99.9));
    state.counters[prefix + "max_ns"] = static_cast<double>(histogram.max());
}

bool benchmark_failed = false;

template <typename Strategy, Mode Measurement>
void measure(benchmark::State& state, std::size_t batch) {
    for (auto iteration : state) {
        static_cast<void>(iteration);
        try {
            using Value = typename Strategy::Value;
            Strategy strategy;
            const auto warmup = ((kWarmupPairs + batch - 1) / batch) * batch;
            const auto count = (kMeasuredPairs / batch) * batch;
            std::array<Value*, kCapacity> live{};
            std::array<std::size_t, kCapacity> release_order{};
            Histograms histograms;
            for (std::size_t i = 0; i < batch; ++i) {
                // Multiplication by five permutes each power-of-two batch.
                release_order[i] = (5 * i + 3) % batch;
            }
            const auto warm = batch == 1
                                  ? run_immediate<Mode::throughput>(strategy, warmup)
                                  : run_batch(strategy, warmup, batch, live, release_order);
            verify_work(strategy, warm, warmup);

            const auto start = lowlat::Timer::now_ns();
            Work work;
            if constexpr (Measurement == Mode::throughput) {
                work = batch == 1 ? run_immediate<Measurement>(strategy, count)
                                  : run_batch(strategy, count, batch, live, release_order);
            } else {
                work = run_immediate<Measurement>(strategy, count, &histograms);
            }
            const auto nanoseconds = difference(start, lowlat::Timer::now_ns());
            verify_work(strategy, work, count);
            if (nanoseconds == 0) {
                throw std::runtime_error("Measured interval is zero");
            }

            const auto seconds = static_cast<double>(nanoseconds) / 1e9;
            state.SetIterationTime(seconds);
            state.SetItemsProcessed(static_cast<std::int64_t>(count));
            state.counters["elapsed_s"] = seconds;
            state.counters["created"] = static_cast<double>(work.created);
            state.counters["destroyed"] = static_cast<double>(work.destroyed);
            state.counters["checksum"] = static_cast<double>(work.checksum);
            state.counters["warmup_pairs"] = static_cast<double>(warmup);
            state.counters["measured_pairs"] = static_cast<double>(count);
            state.counters["batch"] = static_cast<double>(batch);
            state.counters["payload_bytes"] = sizeof(Value);
            state.counters["payload_alignment"] = alignof(Value);
            if constexpr (Measurement == Mode::throughput) {
                state.counters["pairs_per_s"] = count / seconds;
                state.counters["amortized_ns"] = static_cast<double>(nanoseconds) / count;
            } else if constexpr (Measurement == Mode::split_latency) {
                report_histogram(state, histograms.first, "allocate_", count);
                report_histogram(state, histograms.second, "deallocate_", count);
            } else {
                report_histogram(state, histograms.first, "pair_", count);
            }
        } catch (const std::exception& error) {
            benchmark_failed = true;
            state.SkipWithError(error.what());
            break;
        }
    }
}

std::string pin_benchmark_thread() {
    const char* input = std::getenv("LOWLAT_POOL_CPU");
    const std::string_view selection = input ? input : "auto";
    if (selection == "off") {
        return "disabled";
    }
#if defined(__linux__)
    cpu_set_t mask;
    CPU_ZERO(&mask);
    if (sched_getaffinity(0, sizeof(mask), &mask) != 0) {
        if (selection != "auto") {
            throw std::system_error(errno, std::generic_category(), "sched_getaffinity");
        }
        return "unavailable (sched_getaffinity failed)";
    }
    int cpu = 0;
    if (selection == "auto") {
        while (cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &mask)) {
            ++cpu;
        }
    } else {
        const auto end = selection.data() + selection.size();
        const auto response = std::from_chars(selection.data(), end, cpu);
        if (response.ec != std::errc{} || response.ptr != end) {
            throw std::invalid_argument("LOWLAT_POOL_CPU must be auto, off, or a CPU number");
        }
    }
    if (cpu < 0 || cpu >= CPU_SETSIZE || !CPU_ISSET(cpu, &mask)) {
        throw std::invalid_argument("Selected CPU is outside the available affinity mask");
    }
    CPU_ZERO(&mask);
    CPU_SET(cpu, &mask);
    if (sched_setaffinity(0, sizeof(mask), &mask) != 0 ||
        sched_getaffinity(0, sizeof(mask), &mask) != 0) {
        throw std::system_error(errno, std::generic_category(), "Cannot set or verify affinity");
    }
    if (CPU_COUNT(&mask) != 1 || !CPU_ISSET(cpu, &mask)) {
        throw std::runtime_error("Benchmark affinity differs from the selected CPU");
    }
    return "verified CPU " + std::to_string(cpu);
#else
    if (selection != "auto") {
        throw std::runtime_error("Explicit CPU pinning is unavailable on this platform");
    }
    return "unavailable on this platform";
#endif
}

template <typename T, Mode Measurement>
void register_rotation(const std::string& workload, std::size_t batch, std::size_t round) {
    using Function = void (*)(benchmark::State&, std::size_t);
    constexpr std::array<Function, 3> functions{
        measure<PoolStrategy<T>, Measurement>, measure<NewDeleteStrategy<T>, Measurement>,
        measure<AllocatorStrategy<T>, Measurement>};
    constexpr std::array<const char*, 3> names{"Pool", "NewDelete", "StdAllocator"};

    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto index = (i + round) % names.size();
        const auto name = workload + "/" + names[index] + "/run_" + std::to_string(round + 1);
        benchmark::RegisterBenchmark(name.c_str(), functions[index], batch)
            ->UseManualTime()
            ->Iterations(1)
            ->Repetitions(1)
            ->Unit(benchmark::kMillisecond);
    }
}

void register_runs() {
    for (std::size_t round = 0; round < kRepetitions; ++round) {
        register_rotation<std::uint64_t, Mode::throughput>("Throughput/immediate_u64", 1, round);
        for (const std::size_t batch : {16, 128, 1024}) {
            register_rotation<std::uint64_t, Mode::throughput>(
                "Throughput/batch" + std::to_string(batch) + "_u64", batch, round);
        }
        register_rotation<Payload64, Mode::throughput>("Throughput/immediate_64byte", 1, round);
        register_rotation<std::uint64_t, Mode::split_latency>("Latency/split_u64", 1, round);
        register_rotation<std::uint64_t, Mode::pair_latency>("Latency/pair_u64", 1, round);
    }
}

}  // namespace

int main(int argc, char** argv) {
    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv)) {
        return EXIT_FAILURE;
    }
    try {
        benchmark::AddCustomContext("pool_capacity", std::to_string(kCapacity));
        benchmark::AddCustomContext("u64_pool_bytes", std::to_string(sizeof(PoolStrategy<std::uint64_t>)));
        benchmark::AddCustomContext("payload64_pool_bytes", std::to_string(sizeof(PoolStrategy<Payload64>)));
        benchmark::AddCustomContext("benchmark_affinity", pin_benchmark_thread());
        benchmark::AddCustomContext("named_runs_per_strategy_and_workload", std::to_string(kRepetitions));
        register_runs();
        benchmark::RunSpecifiedBenchmarks();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        benchmark::Shutdown();
        return EXIT_FAILURE;
    }
    benchmark::Shutdown();
    return benchmark_failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
