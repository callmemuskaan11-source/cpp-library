#include "sync_logger.hpp"

#include <lowlat/latency_histogram.hpp>

#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <locale>
#include <set>
#include <string>
#include <system_error>
#include <string_view>
#include <type_traits>
#include <vector>

#ifdef __linux__
#include <cerrno>
#include <sched.h>
#endif

namespace {

using lowlat::AsyncLogger;
using lowlat::LatencyHistogram;
using lowlat::LogLevel;
using lowlat::LogSubmission;
using lowlat::Timer;
using lowlat::bench::SyncLogger;

constexpr unsigned warmup = 100'000;
constexpr unsigned burst = 256;
constexpr unsigned repetitions = 5;

struct Plan {
    const char* workload;
    unsigned producers;
    unsigned attempts;
    bool timed;
    bool controlled;
};

unsigned payload(unsigned producer, unsigned sequence) noexcept {
    return sequence * 31U + producer * 17U;
}

std::vector<int> affinity(int tid = 0) {
#ifdef __linux__
    cpu_set_t mask;
    CPU_ZERO(&mask);
    if (sched_getaffinity(tid, sizeof(mask), &mask) != 0) {
        throw std::system_error(errno, std::generic_category(), "sched_getaffinity");
    }
    std::vector<int> result;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &mask)) {
            result.push_back(cpu);
        }
    }
    return result;
#else
    static_cast<void>(tid);
    return {-1};
#endif
}

void pin(const std::vector<int>& cpus) {
#ifdef __linux__
    cpu_set_t mask;
    CPU_ZERO(&mask);
    for (int cpu : cpus) {
        CPU_SET(cpu, &mask);
    }
    if (sched_setaffinity(0, sizeof(mask), &mask) != 0) {
        throw std::system_error(errno, std::generic_category(), "sched_setaffinity");
    }
    if (affinity() != cpus) {
        throw std::runtime_error("Affinity verification failed");
    }
#else
    static_cast<void>(cpus);
#endif
}

std::set<int> thread_ids() {
    std::set<int> ids;
#ifdef __linux__
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/task")) {
        ids.insert(std::stoi(entry.path().filename().string()));
    }
#endif
    return ids;
}

void verify_worker(const std::set<int>& before, int cpu) {
#ifdef __linux__
    unsigned added = 0;
    for (int tid : thread_ids()) {
        if (before.count(tid) == 0) {
            if (affinity(tid) != std::vector<int>{cpu}) {
                throw std::runtime_error("Unexpected logger worker affinity");
            }
            ++added;
        }
    }
    if (added != 1) {
        throw std::runtime_error("Cannot uniquely identify the logger worker");
    }
#else
    static_cast<void>(before);
    static_cast<void>(cpu);
#endif
}

class OutputDirectory {
public:
    OutputDirectory() {
        const auto root = std::filesystem::temp_directory_path();
        for (unsigned i = 0; i < 128; ++i) {
            auto candidate = root / ("lowlat-logger57-" + std::to_string(Timer::now_ns()) +
                                     "-" + std::to_string(i));
            if (std::filesystem::create_directory(candidate)) {
                path = std::move(candidate);
                return;
            }
        }
        throw std::runtime_error("Cannot create logger benchmark directory");
    }

    ~OutputDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }

    std::filesystem::path path;
};

class Phases {
public:
    // Both phase arrivals and releases use the same mutex. Errors release
    // peers and the coordinator even when preparation or worker output fails.
    void arrive_and_wait(unsigned phase) {
        std::unique_lock<std::mutex> lock(mutex_);
        ++arrivals_[phase];
        changed_.notify_all();
        wait(lock, [&] { return released_[phase]; });
    }

    void await(unsigned phase, unsigned participants) {
        std::unique_lock<std::mutex> lock(mutex_);
        wait(lock, [&] { return arrivals_[phase] == participants; });
    }

    std::uint64_t release(unsigned phase) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto start = Timer::now_ns();
        released_[phase] = true;
        changed_.notify_all();
        return start;
    }

    void cancel(std::exception_ptr error) {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!error_) {
            error_ = std::move(error);
        }
        changed_.notify_all();
    }

private:
    template <typename Predicate>
    void wait(std::unique_lock<std::mutex>& lock, Predicate ready) {
        if (!changed_.wait_for(lock, std::chrono::seconds(120), [&] { return error_ || ready(); })) {
            throw std::runtime_error("Logger benchmark phase timed out");
        }
        if (error_) {
            std::rethrow_exception(error_);
        }
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    std::array<unsigned, 2> arrivals_{};
    std::array<bool, 2> released_{};
    std::exception_ptr error_;
};

struct Producer {
    explicit Producer(unsigned attempts) : accepted(warmup + attempts) {}

    std::vector<unsigned char> accepted;
    unsigned warm_accepted = 0;
    unsigned successes = 0;
    unsigned full = 0;
    std::uint64_t last_call = 0;
    LatencyHistogram all;
    LatencyHistogram success;
    LatencyHistogram rejected;
};

template <typename Logger>
bool submit(Logger& logger, unsigned producer, unsigned sequence) {
    const auto value = payload(producer, sequence);
    if constexpr (std::is_same_v<Logger, SyncLogger>) {
        logger.submit(LogLevel::Info, producer, sequence, value);
        return true;
    } else {
        const auto result = logger.log_result(LogLevel::Info, "{} {} {}", producer, sequence, value);
        if (result == LogSubmission::Accepted || result == LogSubmission::Full) {
            return result == LogSubmission::Accepted;
        }
        throw std::runtime_error("Logger stopped or failed during submissions");
    }
}

template <typename Logger>
void produce(Logger& logger, const Plan& plan, unsigned id, int cpu,
             Producer& result, Phases& phases) {
    pin({cpu});
    if constexpr (!std::is_same_v<Logger, SyncLogger>) {
        if (!logger.prepare_producer()) {
            throw std::runtime_error("Producer preparation failed");
        }
    }
    phases.arrive_and_wait(0);
    for (unsigned sequence = 0; sequence < warmup; ++sequence) {
        const bool accepted = submit(logger, id, sequence);
        result.accepted[sequence] = accepted;
        result.warm_accepted += accepted;
        if (plan.controlled && (sequence + 1) % burst == 0) {
            logger.flush();
        }
    }
    phases.arrive_and_wait(1);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
    for (unsigned i = 0; i < plan.attempts; ++i) {
        if (i % 4096 == 0 && std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error("Logger measured submission deadline exceeded");
        }
        const unsigned sequence = warmup + i;
        const auto start = plan.timed ? Timer::now_ns() : 0;
        const bool accepted = submit(logger, id, sequence);
        if (plan.timed) {
            const auto end = Timer::now_ns();
            if (end < start) {
                throw std::runtime_error("Timer moved backward");
            }
            result.all.record(end - start);
            (accepted ? result.success : result.rejected).record(end - start);
        }
        result.accepted[sequence] = accepted;
        result.successes += accepted;
        result.full += !accepted;
        // Leave any final partial burst for the shared shutdown boundary.
        if (plan.controlled && (i + 1) % burst == 0 && i + 1 < plan.attempts) {
            logger.flush();
        }
    }
    result.last_call = Timer::now_ns();
}

template <typename Integer>
Integer field(std::string_view& line, char delimiter) {
    const auto length = delimiter == '\0' ? line.size() : line.find(delimiter);
    if (length == std::string_view::npos || length == 0) {
        throw std::runtime_error("Missing record field");
    }
    Integer number = 0;
    const auto end = line.data() + length;
    const auto parsed = std::from_chars(line.data(), end, number);
    if (parsed.ec != std::errc{} || parsed.ptr != end) {
        throw std::runtime_error("Invalid numeric record field");
    }
    line.remove_prefix(length + (delimiter != '\0'));
    return number;
}

std::uint64_t verify_output(const std::filesystem::path& path, const std::vector<Producer>& producers) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("Cannot read benchmark output");
    }
    std::string line;
    std::vector<unsigned> next(producers.size());
    std::uint64_t delivered = 0;
    while (std::getline(input, line)) {
        std::string_view body(line);
        if (body.empty() || body.front() != '[') {
            throw std::runtime_error("Invalid record prefix");
        }
        body.remove_prefix(1);
        static_cast<void>(field<std::uint64_t>(body, ']'));
        if (body.substr(0, 8) != " [INFO] ") {
            throw std::runtime_error("Invalid record level");
        }
        body.remove_prefix(8);
        const auto id = field<unsigned>(body, ' ');
        const auto sequence = field<unsigned>(body, ' ');
        const auto value = field<unsigned>(body, '\0');
        if (id >= producers.size() || value != payload(id, sequence)) {
            throw std::runtime_error("Invalid producer or payload");
        }
        const auto& accepted = producers[id].accepted;
        auto& cursor = next[id];
        while (cursor < accepted.size() && !accepted[cursor]) {
            ++cursor;
        }
        if (cursor == accepted.size() || cursor != sequence) {
            throw std::runtime_error("Missing, rejected, duplicate or out-of-order record");
        }
        ++cursor;
        delivered += sequence >= warmup;
    }
    if (!input.eof() || input.bad()) {
        throw std::runtime_error("Error reading benchmark output");
    }
    for (std::size_t id = 0; id < producers.size(); ++id) {
        const auto& accepted = producers[id].accepted;
        for (std::size_t sequence = next[id]; sequence < accepted.size(); ++sequence) {
            if (accepted[sequence]) {
                throw std::runtime_error("Output truncated before final accepted record");
            }
        }
    }
    return delivered;
}

void write_histogram(std::ostream& out, const LatencyHistogram& histogram) {
    out << histogram.count() << ',' << histogram.min() << ',' << histogram.mean() << ','
        << histogram.percentile(50) << ',' << histogram.percentile(90) << ','
        << histogram.percentile(99) << ',' << histogram.percentile(99.9) << ',' << histogram.max();
}

template <std::size_t Capacity>
constexpr std::size_t producer_state_bytes() {
    using Queue = lowlat::SpscRingBufferCached<lowlat::LogEntry, Capacity>;
    // The queue is cache-line aligned, followed by one producer-counter
    // line and one worker-owned processed-counter line in AsyncLogger.
    return sizeof(Queue) + 2 * lowlat::kCacheLine;
}

template <typename Logger, std::size_t Capacity>
void run(const Plan& plan, unsigned repetition, const std::vector<int>& allowed, int worker_cpu,
         std::ostream& throughput, std::ostream& latency) {
    constexpr bool sync = std::is_same_v<Logger, SyncLogger>;
    const char* strategy = sync ? "sync" : "async";
    const OutputDirectory output;
    const auto path = output.path / "records";
    const auto before = sync ? std::set<int>{} : thread_ids();
    if (!sync) {
        pin({worker_cpu});
    }
    Logger logger(path);
    if (!sync) {
        pin(allowed);
        verify_worker(before, worker_cpu);
    }

    std::vector<int> producer_cpus;
    for (int cpu : allowed) {
        if (cpu != worker_cpu || allowed.size() == 1) {
            producer_cpus.push_back(cpu);
        }
    }
    std::vector<Producer> producers;
    producers.reserve(plan.producers);
    for (unsigned id = 0; id < plan.producers; ++id) {
        producers.emplace_back(plan.attempts);
    }
    Phases phases;
    std::vector<std::future<void>> threads;
    threads.reserve(plan.producers);
    std::uint64_t start = 0;
    try {
        for (unsigned id = 0; id < plan.producers; ++id) {
            threads.push_back(std::async(std::launch::async, [&, id] {
                try {
                    produce(logger, plan, id, producer_cpus[id % producer_cpus.size()],
                            producers[id], phases);
                } catch (...) {
                    phases.cancel(std::current_exception());
                    throw;
                }
            }));
        }
        phases.await(0, plan.producers);
        phases.release(0);
        phases.await(1, plan.producers);
        logger.flush();
        start = phases.release(1);
        for (auto& thread : threads) {
            thread.get();
        }
    } catch (...) {
        phases.cancel(std::current_exception());
        throw;
    }
    const auto stop_start = Timer::now_ns();
    logger.stop();
    const auto stop_end = Timer::now_ns();
    std::uint64_t end = start;
    std::uint64_t accepted = 0;
    std::uint64_t full = 0;
    std::uint64_t warm_accepted = 0;
    LatencyHistogram all;
    LatencyHistogram successes;
    LatencyHistogram rejected;
    for (const auto& producer : producers) {
        end = std::max(end, producer.last_call);
        accepted += producer.successes;
        full += producer.full;
        warm_accepted += producer.warm_accepted;
        if (producer.successes + producer.full != plan.attempts ||
            (plan.timed && (producer.all.count() != plan.attempts ||
                            producer.success.count() != producer.successes ||
                            producer.rejected.count() != producer.full))) {
            throw std::runtime_error("Incorrect attempt or sample counts");
        }
        all.merge(producer.all);
        successes.merge(producer.success);
        rejected.merge(producer.rejected);
    }
    if constexpr (!sync) {
        if (logger.dropped_count() != full + plan.producers * warmup - warm_accepted ||
            logger.registered_producers() != plan.producers) {
            throw std::runtime_error("Logger drop or registration accounting mismatch");
        }
    }
    const auto delivered = verify_output(path, producers);
    if (delivered != accepted || start >= end || end > stop_start || stop_start > stop_end) {
        throw std::runtime_error("Invalid delivery count or timing interval");
    }

    const auto attempts = accepted + full;
    const auto submission_ns = end - start;
    const auto delivered_ns = stop_end - start;
    const auto cap = sync ? 0 : Capacity;
    const auto pacing = plan.controlled ? burst : 0;
    const auto key = [&](std::ostream& stream) -> std::ostream& {
        return stream << plan.workload << ',' << strategy << ',' << plan.producers << ','
                      << cap << ',' << repetition << ',';
    };
    key(throughput);
    for (unsigned id = 0; id < plan.producers; ++id) {
        throughput << (id ? ":" : "") << producer_cpus[id % producer_cpus.size()];
    }
    throughput << ',' << (sync ? -1 : worker_cpu) << ',' << pacing << ',' << warmup * plan.producers
               << ',' << warm_accepted << ',' << attempts << ',' << accepted << ',' << delivered
               << ',' << full << ',' << 100.0 * full / attempts
               << ',' << submission_ns << ',' << stop_end - stop_start << ',' << delivered_ns
               << ',' << 1e9 * attempts / submission_ns << ',' << 1e9 * accepted / submission_ns
               << ',' << 1e9 * delivered / delivered_ns
               << ',' << (sync ? 0 : producer_state_bytes<Capacity>())
               << ',' << (sync ? 0 : sizeof(lowlat::SpscRingBufferCached<lowlat::LogEntry, Capacity>))
               << ',';
    for (unsigned id = 0; id < plan.producers; ++id) {
        throughput << (id ? ":" : "") << producers[id].successes;
    }
    throughput << '\n';
    const auto distribution = [&](int id, const char* label, const LatencyHistogram& histogram) {
        key(latency) << id << ',' << label << ',';
        write_histogram(latency, histogram);
        latency << '\n';
    };
    if (plan.timed) {
        for (unsigned id = 0; id < plan.producers; ++id) {
            const auto& producer = producers[id];
            distribution(static_cast<int>(id), "attempted", producer.all);
            distribution(static_cast<int>(id), "accepted", producer.success);
            distribution(static_cast<int>(id), "full", producer.rejected);
        }
        distribution(-1, "attempted", all);
        distribution(-1, "accepted", successes);
        distribution(-1, "full", rejected);
    }
    throughput.flush();
    latency.flush();
    std::cerr << "verified " << strategy << ' ' << plan.workload << " n=" << plan.producers
              << " capacity=" << cap << " repetition=" << repetition << '\n';
}

void timer_check(int cpu, const std::string& path) {
    pin({cpu});
    constexpr unsigned samples = 1'000'000;
    const auto start = Timer::now_ns();
    for (unsigned i = 0; i < samples; ++i) {
        benchmark::DoNotOptimize(Timer::now_ns());
    }
    const auto elapsed = Timer::now_ns() - start;
    LatencyHistogram gaps;
    // Save consecutive deltas first to avoid histogram updates between reads.
    std::vector<std::uint64_t> deltas(samples);
    auto previous = Timer::now_ns();
    for (auto& delta : deltas) {
        const auto current = Timer::now_ns();
        if (current < previous) {
            throw std::runtime_error("Timer moved backward");
        }
        delta = current - previous;
        previous = current;
    }
    std::uint64_t min_positive = 0;
    std::size_t zero = 0;
    for (const auto delta : deltas) {
        gaps.record(delta);
        if (delta == 0) {
            ++zero;
        } else if (min_positive == 0 || delta < min_positive) {
            min_positive = delta;
        }
    }
    std::ofstream output(path);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output << "cpu=" << cpu << "\nbatched_average_ns=" << static_cast<double>(elapsed) / samples
           << "\nzero_deltas=" << zero << "\nmin_positive_ns=" << min_positive << "\ncount,min,mean,p50,p90,p99,p99.9,max\n";
    write_histogram(output, gaps);
    output << '\n';
    output.close();
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2) {
            throw std::invalid_argument("Usage: bench_logger OUTPUT_PREFIX");
        }
        std::locale::global(std::locale::classic());
        const std::string prefix(argv[1]);
        const auto allowed = affinity();
        if (allowed.empty()) {
            throw std::runtime_error("No eligible CPUs");
        }
        // On the recorded guest (0/1 and 2/3 are sibling pairs), CPUs 0 and
        // 2 are distinct physical cores. Reserve the same CPU in both strategies.
        const auto worker = allowed.size() > 2 ? allowed[2] : allowed.back();
        timer_check(allowed.front(), prefix + "-timer.txt");
        pin(allowed);
        std::ofstream throughput(prefix + "-throughput.csv");
        std::ofstream latency(prefix + "-latency.csv");
        throughput.exceptions(std::ios::badbit | std::ios::failbit);
        latency.exceptions(std::ios::badbit | std::ios::failbit);
        throughput << std::setprecision(12)
                   << "workload,strategy,producers,capacity,repetition,producer_cpus,worker_cpu,burst,"
                      "warm_attempts,warm_accepted,attempts,accepted,delivered,full,drop_pct,"
                      "submission_ns,shutdown_ns,delivery_ns,attempts_per_s,accepted_per_s,"
                      "delivered_per_s,producer_state_bytes,queue_bytes,accepted_per_producer\n";
        latency << std::setprecision(12)
                << "workload,strategy,producers,capacity,repetition,producer,distribution,count,"
                   "min_ns,mean_ns,p50_ns,p90_ns,p99_ns,p999_ns,max_ns\n";

        {
            const OutputDirectory preflight;
            const auto path = preflight.path / "baseline";
            SyncLogger reference(path);
            std::vector<Producer> producer;
            producer.emplace_back(2);
            for (unsigned sequence : {warmup, warmup + 1}) {
                reference.submit(LogLevel::Info, 0, sequence, payload(0, sequence));
                producer[0].accepted[sequence] = true;
            }
            reference.flush();
            reference.stop();
            if (verify_output(path, producer) != 2) {
                throw std::runtime_error("Synchronous reference preflight failed");
            }
        }

        const auto pair = [&](const Plan& plan, unsigned rep) {
            const auto async = [&] {
                run<AsyncLogger<>, 1024>(plan, rep, allowed, worker, throughput, latency);
            };
            const auto sync = [&] {
                run<SyncLogger, 1>(plan, rep, allowed, worker, throughput, latency);
            };
            if (rep % 2 == 0) {
                sync();
                async();
            } else {
                async();
                sync();
            }
        };

        for (unsigned rep = 1; rep <= repetitions; ++rep) {
            for (unsigned count : {1U, 2U, 4U, 8U}) {
                pair({"latency", count, count == 1 ? 1'000'000U : 100'000U, true, false}, rep);
                pair({"throughput", count, 100'000, false, false}, rep);
            }
            pair({"controlled_latency", 1, 1'000'000, true, true}, rep);
            for (unsigned count : {1U, 4U}) {
                pair({"controlled_throughput", count, 100'000, false, true}, rep);
            }
            const Plan capacity{"capacity", 1, 100'000, true, false};
            run<AsyncLogger<16>, 16>(capacity, rep, allowed, worker, throughput, latency);
            run<AsyncLogger<128>, 128>(capacity, rep, allowed, worker, throughput, latency);
            run<AsyncLogger<1024>, 1024>(capacity, rep, allowed, worker, throughput, latency);
            run<AsyncLogger<4096>, 4096>(capacity, rep, allowed, worker, throughput, latency);
        }
        throughput.close();
        latency.close();
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << "bench_logger: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
