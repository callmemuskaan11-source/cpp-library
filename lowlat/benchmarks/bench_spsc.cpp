#include "mutex_ring_buffer.hpp"

#include <lowlat/latency_histogram.hpp>
#include <lowlat/spsc_ring_buffer.hpp>
#include <lowlat/timer.hpp>

#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
using Sequence = std::uint64_t;
constexpr std::size_t kCapacity = 1024;
constexpr Sequence kWarmup = 100'000;
constexpr Sequence kThroughputCount = 10'000'000;
constexpr Sequence kLatencyCount = 1'000'000;
constexpr std::size_t kRepetitions = 5;
constexpr auto kTimeout = std::chrono::seconds(90);

struct Timestamped {
    Sequence sequence;
    std::uint64_t sent_ns;
};

struct Pinning {
    int producer = -1;
    int consumer = -1;
    std::string description;
};

int parse_cpu(std::string_view value) {
    int cpu = -1;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), cpu);
    if (result.ec != std::errc{} || result.ptr != value.data() + value.size() || cpu < 0) {
        throw std::invalid_argument("CPU selections must be nonnegative integers");
    }
    return cpu;
}

#if defined(__linux__)
std::optional<std::pair<int, int>> physical_core(int cpu) {
    const auto prefix = "/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/topology/";
    std::ifstream package_file(prefix + "physical_package_id");
    std::ifstream core_file(prefix + "core_id");
    int package = -1;
    int core = -1;
    if (package_file >> package && core_file >> core && package >= 0 && core >= 0) {
        return std::pair{package, core};
    }
    return std::nullopt;
}
#endif

Pinning select_pinning() {
    const char* policy = std::getenv("LOWLAT_PIN");
    const char* producer = std::getenv("LOWLAT_PRODUCER_CPU");
    const char* consumer = std::getenv("LOWLAT_CONSUMER_CPU");
    if (policy && std::string_view(policy) != "auto" && std::string_view(policy) != "off") {
        throw std::invalid_argument("LOWLAT_PIN must be auto or off");
    }
    if (policy && std::string_view(policy) == "off") {
        if (producer || consumer) {
            throw std::invalid_argument("Explicit CPU selections conflict with LOWLAT_PIN=off");
        }
        return {-1, -1, "disabled by LOWLAT_PIN=off"};
    }
    if (static_cast<bool>(producer) != static_cast<bool>(consumer)) {
        throw std::invalid_argument("Set both LOWLAT_PRODUCER_CPU and LOWLAT_CONSUMER_CPU");
    }

#if defined(__linux__)
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
        if (producer) {
            throw std::runtime_error("Cannot verify explicit CPUs against the process affinity mask");
        }
        return {-1, -1, "unavailable (sched_getaffinity failed)"};
    }

    if (producer) {
        const auto available = [&](int cpu) { return cpu < CPU_SETSIZE && CPU_ISSET(cpu, &allowed); };
        const int p = parse_cpu(producer);
        const int c = parse_cpu(consumer);
        if (!available(p) || !available(c)) {
            throw std::invalid_argument("Requested CPUs are outside the available affinity mask");
        }
        return {p, c, "explicit CPU selection"};
    }

    std::vector<int> cpus;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &allowed)) {
            cpus.push_back(cpu);
        }
    }
    if (cpus.size() < 2) {
        return {-1, -1, "unavailable (fewer than two eligible CPUs)"};
    }
    const int first = cpus.front();
    const auto first_core = physical_core(first);
    if (first_core) {
        for (const int cpu : cpus) {
            const auto core = physical_core(cpu);
            if (core && core != first_core) {
                return {first, cpu, "distinct cores according to guest topology"};
            }
        }
    }
    return {first, cpus[1], "distinct logical CPUs (distinct cores unavailable or unverified)"};
#else
    if (producer) {
        // Validate both settings consistently before reporting unsupported pinning.
        static_cast<void>(parse_cpu(producer));
        static_cast<void>(parse_cpu(consumer));
        throw std::runtime_error("Explicit CPU pinning is unavailable on this platform");
    }
    return {-1, -1, "unavailable on this platform"};
#endif
}

void pin_current_thread(int cpu) {
#if defined(__linux__)
    if (cpu < 0) {
        return;
    }
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(cpu, &mask);
    const auto thread = pthread_self();
    const int set_error = pthread_setaffinity_np(thread, sizeof(mask), &mask);
    if (set_error != 0) {
        throw std::system_error(set_error, std::generic_category(), "pthread_setaffinity_np");
    }
    const int get_error = pthread_getaffinity_np(thread, sizeof(mask), &mask);
    if (get_error != 0) {
        throw std::system_error(get_error, std::generic_category(), "pthread_getaffinity_np");
    }
    if (CPU_COUNT(&mask) != 1 || !CPU_ISSET(cpu, &mask)) {
        throw std::runtime_error("Worker affinity differs from the requested CPU");
    }
#else
    static_cast<void>(cpu);
#endif
}

struct Phase {
    std::atomic<unsigned> ready{0};
    std::atomic<bool> start{false};
};

struct RunControl {
    const Clock::time_point deadline = Clock::now() + kTimeout;
    Phase warm;
    Phase measured;
    std::atomic<bool> cancelled{false};

    void cancel() noexcept {
        // The flag requests termination. Error details travel through join.
        cancelled.store(true, std::memory_order_relaxed);
    }

    void check() const {
        // No data is published through cancellation. The deadline bounds the wait.
        if (cancelled.load(std::memory_order_relaxed) || Clock::now() >= deadline) {
            throw std::runtime_error("Transfer cancelled or 90-second deadline exceeded");
        }
    }

    void arrive(Phase& phase) const {
        // Release this worker's prior phase effects. The RMW also acquires the
        // first arrival so the coordinator can acquire both with one load.
        phase.ready.fetch_add(1, std::memory_order_acq_rel);
        // Acquire the coordinator's release before starting this phase.
        while (!phase.start.load(std::memory_order_acquire)) {
            check();
            std::this_thread::yield();
        }
    }

    void wait_until_ready(const Phase& phase) const {
        // Acquire both workers' arrivals before checking the drained queue.
        while (phase.ready.load(std::memory_order_acquire) != 2) {
            check();
            std::this_thread::yield();
        }
        check();
    }

    void start(Phase& phase) const {
        // Release the coordinator's start decision to both ready workers.
        phase.start.store(true, std::memory_order_release);
    }

    void retry(std::uint64_t& attempts) const {
        if ((++attempts & 255U) == 0) {
            check();
            std::this_thread::yield();
        }
    }
};

struct Result {
    double elapsed_seconds = 0;
    std::uint64_t full_retries = 0;
    std::uint64_t empty_retries = 0;
    lowlat::LatencyHistogram histogram;
};

template <template <typename, std::size_t> class Queue, bool Latency>
Result transfer(const Pinning& pinning) {
    using Payload = std::conditional_t<Latency, Timestamped, Sequence>;
    constexpr Sequence measured_count = Latency ? kLatencyCount : kThroughputCount;
    Queue<Payload, kCapacity> queue;
    RunControl control;
    Result result;
    Clock::time_point end;
    std::exception_ptr producer_error;
    std::exception_ptr consumer_error;
    std::exception_ptr coordinator_error;

    const auto produce = [&](Sequence count, std::uint64_t& retries) {
        for (Sequence seq = 0; seq < count; ++seq) {
            if ((seq & 4095U) == 0) {
                control.check();
            }
            const auto push = [&] {
                if constexpr (Latency) {
                    // Refresh the timestamp for every attempt, including retries.
                    return queue.try_push(Timestamped{seq, lowlat::Timer::now_ns()});
                } else {
                    return queue.try_push(seq);
                }
            };
            while (!push()) {
                control.retry(retries);
            }
        }
    };

    const auto consume = [&](Sequence count, std::uint64_t& retries) {
        for (Sequence seq = 0; seq < count; ++seq) {
            if ((seq & 4095U) == 0) {
                control.check();
            }
            Payload value{};
            while (!queue.try_pop(value)) {
                control.retry(retries);
            }
            if constexpr (Latency) {
                const auto received_ns = lowlat::Timer::now_ns();
                if (value.sequence != seq || received_ns < value.sent_ns) {
                    throw std::runtime_error("Invalid latency payload sequence or timestamp");
                }
                result.histogram.record(received_ns - value.sent_ns);
            } else if (value != seq) {
                throw std::runtime_error("Throughput payload sequence mismatch");
            }
        }
    };

    const auto worker = [&](int cpu, auto work, std::uint64_t& measured_retries,
                            std::exception_ptr& error, bool consumer) {
        try {
            pin_current_thread(cpu);
            control.arrive(control.warm);
            std::uint64_t warm_retries = 0;
            work(kWarmup, warm_retries);
            if constexpr (Latency) {
                if (consumer) {
                    result.histogram.reset();
                }
            }
            control.arrive(control.measured);
            std::uint64_t retries = 0;
            work(measured_count, retries);
            if (consumer) {
                end = Clock::now();
            }
            measured_retries = retries;
        } catch (...) {
            error = std::current_exception();
            control.cancel();
        }
    };

    std::thread producer([&] {
        worker(pinning.producer, produce, result.full_retries, producer_error, false);
    });
    std::thread consumer;
    Clock::time_point begin;
    try {
        consumer = std::thread([&] {
            worker(pinning.consumer, consume, result.empty_retries, consumer_error, true);
        });
        control.wait_until_ready(control.warm);
        control.start(control.warm);
        control.wait_until_ready(control.measured);
        if (!queue.empty()) {
            throw std::runtime_error("Warm-up left the queue nonempty");
        }
        begin = Clock::now();
        control.start(control.measured);
    } catch (...) {
        coordinator_error = std::current_exception();
        control.cancel();
    }
    producer.join();
    if (consumer.joinable()) {
        consumer.join();
    }
    for (const auto& error : {producer_error, consumer_error, coordinator_error}) {
        if (error) {
            std::rethrow_exception(error);
        }
    }
    if (end <= begin || end > control.deadline || !queue.empty()) {
        throw std::runtime_error("Invalid elapsed interval or nonempty queue after transfer");
    }
    if constexpr (Latency) {
        if (result.histogram.count() != measured_count) {
            throw std::runtime_error("Incorrect histogram sample count");
        }
    }
    result.elapsed_seconds = std::chrono::duration<double>(end - begin).count();
    return result;
}

bool benchmark_failed = false;  // Accessed by the serial benchmark runner only.

template <template <typename, std::size_t> class Queue, bool Latency>
void measure(benchmark::State& state, const Pinning& pinning) {
    for (auto iteration : state) {
        static_cast<void>(iteration);
        try {
            const auto result = transfer<Queue, Latency>(pinning);
            state.SetIterationTime(result.elapsed_seconds);
            constexpr auto count = Latency ? kLatencyCount : kThroughputCount;
            state.SetItemsProcessed(count);
            state.counters["elapsed_s"] = result.elapsed_seconds;
            state.counters["elements"] = count;
            state.counters["full_retries"] = static_cast<double>(result.full_retries);
            state.counters["empty_retries"] = static_cast<double>(result.empty_retries);
            state.counters["pinned_workers"] = pinning.producer >= 0 ? 2 : 0;
            if constexpr (Latency) {
                const auto& histogram = result.histogram;
                state.counters["samples"] = static_cast<double>(histogram.count());
                state.counters["min_ns"] = static_cast<double>(histogram.min());
                state.counters["mean_ns"] = histogram.mean();
                state.counters["p50_ns"] = static_cast<double>(histogram.percentile(50));
                state.counters["p90_ns"] = static_cast<double>(histogram.percentile(90));
                state.counters["p99_ns"] = static_cast<double>(histogram.percentile(99));
                state.counters["p999_ns"] = static_cast<double>(histogram.percentile(99.9));
                state.counters["max_ns"] = static_cast<double>(histogram.max());
            } else {
                state.counters["elements_per_s"] = count / result.elapsed_seconds;
                state.counters["amortized_ns"] = result.elapsed_seconds * 1e9 / count;
            }
        } catch (const std::exception& error) {
            benchmark_failed = true;
            state.SkipWithError(error.what());
            break;
        } catch (...) {
            benchmark_failed = true;
            state.SkipWithError("Unexpected benchmark exception");
            break;
        }
    }
}

struct Variant {
    const char* name;
    void (*throughput)(benchmark::State&, const Pinning&);
    void (*latency)(benchmark::State&, const Pinning&);
};

constexpr std::array<Variant, 4> kVariants{{
    {"Mutex", measure<lowlat::benchmark_support::MutexRingBuffer, false>,
     measure<lowlat::benchmark_support::MutexRingBuffer, true>},
    {"V1", measure<lowlat::SpscRingBuffer, false>, measure<lowlat::SpscRingBuffer, true>},
    {"V2", measure<lowlat::SpscRingBufferPadded, false>, measure<lowlat::SpscRingBufferPadded, true>},
    {"V3", measure<lowlat::SpscRingBufferCached, false>, measure<lowlat::SpscRingBufferCached, true>},
}};

void register_runs(const Pinning& pinning) {
    // Named runs let us rotate implementation order while keeping each
    // Google Benchmark iteration equal to exactly one full transfer.
    for (std::size_t run = 0; run < kRepetitions; ++run) {
        for (const bool latency : {false, true}) {
            for (std::size_t index = 0; index < kVariants.size(); ++index) {
                const auto& variant = kVariants[(run + index) % kVariants.size()];
                const auto name = std::string(latency ? "Latency/" : "Throughput/") +
                                  variant.name + "/run_" + std::to_string(run + 1);
                const auto function = latency ? variant.latency : variant.throughput;
                benchmark::RegisterBenchmark(name.c_str(), function, pinning)
                    ->UseManualTime()
                    ->Iterations(1)
                    ->Repetitions(1)
                    ->Unit(benchmark::kMillisecond);
            }
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv)) {
        return EXIT_FAILURE;
    }
    try {
        const auto pinning = select_pinning();
        benchmark::AddCustomContext("affinity_policy", pinning.description);
        benchmark::AddCustomContext("producer_cpu", std::to_string(pinning.producer));
        benchmark::AddCustomContext("consumer_cpu", std::to_string(pinning.consumer));
        benchmark::AddCustomContext("capacity", std::to_string(kCapacity));
        benchmark::AddCustomContext("throughput_payload_bytes", std::to_string(sizeof(Sequence)));
        benchmark::AddCustomContext("latency_payload_bytes", std::to_string(sizeof(Timestamped)));
        benchmark::AddCustomContext("warmup_elements_per_run", std::to_string(kWarmup));
        benchmark::AddCustomContext("throughput_elements_per_run", std::to_string(kThroughputCount));
        benchmark::AddCustomContext("latency_elements_per_run", std::to_string(kLatencyCount));
        benchmark::AddCustomContext("named_runs_per_queue_and_workload", std::to_string(kRepetitions));
        register_runs(pinning);
        benchmark::RunSpecifiedBenchmarks();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        benchmark::Shutdown();
        return EXIT_FAILURE;
    }
    benchmark::Shutdown();
    return benchmark_failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
