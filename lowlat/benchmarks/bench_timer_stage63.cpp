#include "tsc_clock.hpp"

#include <lowlat/latency_histogram.hpp>
#include <lowlat/timer.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using lowlat::Timer;
using namespace lowlat::benchmark_support;

std::ofstream output(const char* path, std::ios::openmode mode = std::ios::out) {
    std::ofstream stream;
    stream.exceptions(std::ios::failbit | std::ios::badbit);
    stream.open(path, mode);
    stream << std::setprecision(std::numeric_limits<long double>::max_digits10);
    return stream;
}

#if LOWLAT_BENCH_X86_TSC && defined(__linux__)

constexpr std::size_t warmup = 100'000;
constexpr std::size_t samples = 1'000'000;
constexpr unsigned batches = 20;
constexpr unsigned gap_runs = 5;

void consume(std::uint64_t value) noexcept {
    __asm__ __volatile__("" : : "r"(value) : "memory");
}

void check_cpu(int cpu) {
    if (sched_getcpu() != cpu) {
        throw std::runtime_error("Unexpected CPU at a measurement boundary");
    }
}

std::uint64_t difference(std::uint64_t start, std::uint64_t end) {
    const auto elapsed = elapsed_ticks(start, end);
    if (!elapsed) {
        throw std::runtime_error("Timestamp moved backwards");
    }
    return *elapsed;
}

struct Endpoint {
    std::uint64_t reference;
    std::uint64_t ticks;
    std::uint64_t span;
};

Endpoint endpoint() {
    const auto before = Timer::now_ns();
    const auto ticks = ordered_rdtsc();
    const auto after = Timer::now_ns();
    const auto span = difference(before, after);
    return {before + span / 2, ticks, span};
}

std::array<long double, 5> calibrate(int cpu, const char* path) {
    auto csv = output(path);
    csv << "sample,reference_ns,ticks,first_span_ns,last_span_ns,hz\n";
    std::array<long double, 5> estimates{};
    for (unsigned i = 0; i < estimates.size(); ++i) {
        check_cpu(cpu);
        const auto first = endpoint();
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        const auto last = endpoint();
        check_cpu(cpu);
        const auto reference = difference(first.reference, last.reference);
        const auto ticks = difference(first.ticks, last.ticks);
        const auto hz = sample_frequency(ticks, reference);
        if (!hz || reference < 100'000'000 ||
            first.span > reference / 1000 || last.span > reference / 1000) {
            throw std::runtime_error("Invalid calibration duration or excessively wide endpoint");
        }
        estimates[i] = *hz;
        csv << i + 1 << ',' << reference << ',' << ticks << ',' << first.span << ','
            << last.span << ',' << *hz << '\n';
        csv.flush();
    }
    csv.close();
    std::sort(estimates.begin(), estimates.end());
    return estimates;
}

std::uint64_t steady_bracket() {
    const auto first = Timer::now_ns();
    __asm__ __volatile__("" ::: "memory");
    return difference(first, Timer::now_ns());
}

std::uint64_t tsc_bracket() {
    const auto first = ordered_start();
    __asm__ __volatile__("" ::: "memory");
    return difference(first, ordered_end().ticks);
}

template <auto Read>
void warm() {
    for (std::size_t i = 0; i < warmup; ++i) {
        consume(Read());
    }
}

template <auto Read>
std::uint64_t batch() {
    const auto start = Timer::now_ns();
    for (std::size_t i = 0; i < samples; ++i) {
        consume(Read());
    }
    return difference(start, Timer::now_ns());
}

template <auto Read, bool Bracket = false>
void collect(std::vector<std::uint64_t>& values) {
    if constexpr (Bracket) {
        for (auto& delta : values) {
            delta = Read();
        }
    } else {
        auto previous = Read();
        for (auto& delta : values) {
            const auto now = Read();
            delta = now - previous;
            // Check ordering after collecting the batch. A wrapped
            // difference cannot fit in half of the counter's range.
            previous = now;
        }
    }
}

struct Method {
    const char* name;
    bool ticks;
    bool bracket;
    void (*warmup)();
    std::uint64_t (*measure_batch)();
    void (*collect_samples)(std::vector<std::uint64_t>&);
};

template <auto Read, bool Bracket = false>
constexpr Method method(const char* name, bool ticks) {
    return {name, ticks, Bracket, warm<Read>, batch<Read>, collect<Read, Bracket>};
}

std::uint64_t read_rdtscp() noexcept { return ordered_rdtscp().ticks; }

void write_distribution(std::ostream& csv, const Method& operation, unsigned run,
                        const std::vector<std::uint64_t>& values) {
    // Histogram keys are integers, in raw ticks or reference nanoseconds.
    lowlat::LatencyHistogram histogram;
    std::uint64_t zeros = 0;
    auto positive = std::numeric_limits<std::uint64_t>::max();
    for (auto value : values) {
        if (value >= (std::uint64_t{1} << 63)) {
            throw std::runtime_error("Decreasing timestamp or implausibly large gap");
        }
        histogram.record(value);
        if (value == 0) {
            ++zeros;
        } else {
            positive = std::min(positive, value);
        }
    }
    csv << operation.name << ',' << (operation.bracket ? "bracket" : "consecutive") << ','
        << run << ',' << (operation.ticks ? "ticks" : "ns") << ','
        << histogram.count() << ',' << histogram.min() << ',' << histogram.mean() << ','
        << histogram.percentile(50) << ',' << histogram.percentile(90) << ','
        << histogram.percentile(99) << ',' << histogram.percentile(99.9) << ','
        << histogram.max() << ',' << zeros << ',' << (zeros == values.size() ? 0 : positive) << '\n';
}

void controlled_intervals(int cpu, bool aux, unsigned expected_aux) {
    auto csv = output("timer_stage63_intervals.csv");
    csv << "requested_ns,reference_ns,ticks,first_span_ns,last_span_ns\n";
    for (const auto requested : {100'000, 1'000'000, 20'000'000, 100'000'000}) {
        for (unsigned run = 0; run < 3; ++run) {
            check_cpu(cpu);
            if (aux && ordered_rdtscp().aux != expected_aux) {
                throw std::runtime_error("Unexpected TSC_AUX before controlled interval");
            }
            const auto first = endpoint();
            std::this_thread::sleep_for(std::chrono::nanoseconds(requested));
            const auto last = endpoint();
            check_cpu(cpu);
            if (aux && ordered_rdtscp().aux != expected_aux) {
                throw std::runtime_error("Unexpected TSC_AUX after controlled interval");
            }
            const auto reference = difference(first.reference, last.reference);
            const auto ticks = difference(first.ticks, last.ticks);
            if (!reference || !ticks) {
                throw std::runtime_error("Invalid controlled interval");
            }
            csv << requested << ',' << reference << ',' << ticks << ','
                << first.span << ',' << last.span << '\n';
        }
    }
    csv.close();
}

void measure(int cpu, bool aux, unsigned expected_aux) {
    std::vector<Method> methods{
        method<Timer::now_ns>("steady_clock", false),
        method<raw_rdtsc>("raw_rdtsc", true),
        method<ordered_rdtsc>("ordered_rdtsc", true),
        method<steady_bracket, true>("steady_bracket", false),
    };
    if (aux) {
        methods.push_back(method<read_rdtscp>("ordered_rdtscp", true));
        methods.push_back(method<tsc_bracket, true>("tsc_bracket", true));
    }
    const auto boundary = [&] {
        check_cpu(cpu);
        if (aux && ordered_rdtscp().aux != expected_aux) {
            throw std::runtime_error("Unexpected TSC_AUX at measurement boundary");
        }
    };
    auto overhead = output("timer_stage63_overhead.csv");
    overhead << "method,batch,operations,reference_ns,ns_per_operation,operations_per_second\n";
    for (unsigned run = 0; run < batches; ++run) {
        for (std::size_t i = 0; i < methods.size(); ++i) {
            const auto& operation = methods[(run + i) % methods.size()];
            if (run == 0) {
                operation.warmup();
            }
            boundary();
            const auto elapsed = operation.measure_batch();
            boundary();
            if (!elapsed) {
                throw std::runtime_error("Zero overhead interval");
            }
            overhead << operation.name << ',' << run + 1 << ',' << samples << ',' << elapsed
                     << ',' << static_cast<long double>(elapsed) / samples
                     << ',' << 1e9L * samples / elapsed << '\n';
        }
    }
    overhead.close();

    auto distributions = output("timer_stage63_gaps.csv");
    auto raw = output("timer_stage63_raw.u64", std::ios::out | std::ios::binary);
    auto index = output("timer_stage63_raw_index.csv");
    distributions << "method,kind,repetition,unit,samples,min,mean,p50,p90,p99,p999,max,zeros,min_positive\n";
    index << "method,repetition,first_sample,samples,unit\n";
    std::vector<std::uint64_t> values(samples);
    std::uint64_t offset = 0;
    for (unsigned run = 0; run < gap_runs; ++run) {
        for (std::size_t i = 0; i < methods.size(); ++i) {
            const auto& operation = methods[(run + i) % methods.size()];
            boundary();
            operation.collect_samples(values);
            boundary();
            write_distribution(distributions, operation, run + 1, values);
            // x86 native uint64_t representation is little endian.
            raw.write(reinterpret_cast<const char*>(values.data()),
                      static_cast<std::streamsize>(values.size() * sizeof(values[0])));
            index << operation.name << ',' << run + 1 << ',' << offset << ',' << samples
                  << ',' << (operation.ticks ? "ticks" : "ns") << '\n';
            offset += samples;
        }
    }
    raw.close();
    index.close();
    distributions.close();
}
#endif

}  // namespace

int main() {
    try {
#if LOWLAT_BENCH_X86_TSC && defined(__linux__)
        const int cpu = pin_to_first_cpu();
#endif
        const auto caps = tsc_capabilities();
        auto environment = output("timer_stage63_environment.txt");
        environment << "x86=" << caps.x86 << "\nintel=" << caps.intel << "\nrdtsc=" << caps.rdtsc
                    << "\nrdtscp=" << caps.rdtscp << "\ninvariant_tsc=" << caps.invariant
                    << "\nsse2=" << caps.sse2 << "\nhypervisor=" << caps.hypervisor
                    << "\nlinux_user_tsc_allowed=" << caps.user_allowed
                    << "\ncpuid_crystal_hz=" << caps.crystal_hz
                    << "\ncpuid_numerator=" << caps.numerator
                    << "\ncpuid_denominator=" << caps.denominator
                    << "\ncpuid_base_mhz=" << caps.base_mhz << '\n';
        environment.flush();
#if LOWLAT_BENCH_X86_TSC && defined(__linux__)
        if (caps.can_order()) {
            if (cpu < 0) {
                throw std::runtime_error("Cannot pin and verify a guest CPU");
            }
            environment << "verified_cpu=" << cpu << '\n';
            const bool aux = caps.can_read_aux();
            const auto first_aux = aux ? ordered_rdtscp().aux : 0;
            if (aux) {
                environment << "observed_tsc_aux=" << first_aux << '\n';
            }
            environment.flush();
            warm<ordered_rdtsc>();
            // Let the guest clock and CPU placement settle before taking
            // frequency samples. Recheck the rate after the timed workload.
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const auto before = calibrate(cpu, "timer_stage63_calibration.csv");
            const long double hz = before[2];
            environment << "median_calibrated_hz=" << hz << '\n';
            controlled_intervals(cpu, aux, first_aux);
            measure(cpu, aux, first_aux);
            const auto after = calibrate(cpu, "timer_stage63_calibration_post.csv");
            const auto spread = (std::max(before.back(), after.back()) -
                                 std::min(before.front(), after.front())) / hz;
            environment << "pre_post_relative_spread=" << spread << '\n'
                        << "calibration_status=" << (spread <= 0.005L ? "stable" : "unstable") << '\n';
            environment.close();
            return 0;
        }
#endif
        environment << "status=unsupported_ordering_or_user_access\n";
        environment.close();
        std::cerr << "Stage 6.3 unavailable: verified Intel ordering and Linux user TSC access required\n";
        return 77;
    } catch (const std::exception& error) {
        std::cerr << "Timer Stage 6.3: " << error.what() << '\n';
        return 1;
    }
}
