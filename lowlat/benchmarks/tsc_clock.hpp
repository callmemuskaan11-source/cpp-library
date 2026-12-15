#pragma once

#include <cmath>
#include <cstdint>
#include <optional>

#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
#define LOWLAT_BENCH_X86_TSC 1
#include <cpuid.h>
#else
#define LOWLAT_BENCH_X86_TSC 0
#endif

#if defined(__linux__)
#include <sched.h>
#include <sys/prctl.h>
#endif

namespace lowlat::benchmark_support {

struct TscCapabilities {
    bool x86 = LOWLAT_BENCH_X86_TSC;
    bool intel = false;
    bool rdtsc = false;
    bool rdtscp = false;
    bool invariant = false;
    bool sse2 = false;
    bool hypervisor = false;
    bool user_allowed = false;
    unsigned crystal_hz = 0;
    unsigned numerator = 0;
    unsigned denominator = 0;
    unsigned base_mhz = 0;

    bool can_read() const noexcept { return x86 && rdtsc && user_allowed; }
    // Use Intel's documented LFENCE ordering, conservatively withholding
    // this sequence on other vendors even if their SSE2 bit is set.
    bool can_order() const noexcept { return can_read() && intel && sse2; }
    bool can_read_aux() const noexcept { return can_order() && rdtscp; }
};

inline TscCapabilities tsc_capabilities() noexcept {
    TscCapabilities result;
#if LOWLAT_BENCH_X86_TSC
    unsigned a = 0, b = 0, c = 0, d = 0;
    const auto basic = __get_cpuid_max(0, nullptr);
    const auto extended = __get_cpuid_max(0x80000000U, nullptr);
    if (basic >= 1) {
        __cpuid(0, a, b, c, d);
        result.intel = b == 0x756e6547 && d == 0x49656e69 && c == 0x6c65746e;
        __cpuid(1, a, b, c, d);
        result.rdtsc = (d & (1U << 4)) != 0;
        result.sse2 = (d & (1U << 26)) != 0;
        result.hypervisor = (c & (1U << 31)) != 0;
    }
    if (extended >= 0x80000001U) {
        __cpuid(0x80000001U, a, b, c, d);
        result.rdtscp = (d & (1U << 27)) != 0;
    }
    if (extended >= 0x80000007U) {
        __cpuid(0x80000007U, a, b, c, d);
        result.invariant = (d & (1U << 8)) != 0;
    }
    if (basic >= 0x15) {
        __cpuid_count(0x15, 0, a, b, c, d);
        result.denominator = a;
        result.numerator = b;
        result.crystal_hz = c;
    }
    if (basic >= 0x16) {
        __cpuid_count(0x16, 0, a, b, c, d);
        result.base_mhz = a & 0xffffU;
    }
#if defined(__linux__) && defined(PR_GET_TSC)
    int policy = 0;
    result.user_allowed = prctl(PR_GET_TSC, &policy, 0UL, 0UL, 0UL) == 0 && policy == PR_TSC_ENABLE;
#endif
#endif
    return result;
}

inline std::optional<std::uint64_t> elapsed_ticks(std::uint64_t start,
                                                   std::uint64_t end) noexcept {
    return end >= start ? std::optional<std::uint64_t>{end - start} : std::nullopt;
}

inline std::optional<long double> sample_frequency(std::uint64_t ticks,
                                                   std::uint64_t reference_ns) noexcept {
    if (ticks == 0 || reference_ns == 0) {
        return std::nullopt;
    }
    return static_cast<long double>(ticks) * 1e9L / reference_ns;
}

// Convert to the nearest integer nanosecond, with ties rounded upward.
// Reject the rounded value at or above 2^64 before converting to uint64_t.
inline std::optional<std::uint64_t> ticks_to_ns(std::uint64_t ticks,
                                                long double hz) noexcept {
    if (!std::isfinite(hz) || hz <= 0) {
        return std::nullopt;
    }
    const long double rounded = std::round(static_cast<long double>(ticks) * 1e9L / hz);
    if (!(rounded < 0x1p64L)) {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(rounded);
}

// Set and verify a single eligible CPU on the calling thread. Call only
// from a dedicated test thread or a benchmark process.
inline int pin_to_first_cpu() noexcept {
#ifdef __linux__
    cpu_set_t available;
    CPU_ZERO(&available);
    if (sched_getaffinity(0, sizeof(available), &available) != 0) {
        return -1;
    }
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &available)) {
            cpu_set_t single;
            CPU_ZERO(&single);
            CPU_SET(cpu, &single);
            if (sched_setaffinity(0, sizeof(single), &single) != 0 ||
                sched_getaffinity(0, sizeof(available), &available) != 0 ||
                CPU_COUNT(&available) != 1 || !CPU_ISSET(cpu, &available) ||
                sched_getcpu() != cpu) {
                return -1;
            }
            return cpu;
        }
    }
#endif
    return -1;
}

#if LOWLAT_BENCH_X86_TSC
inline std::uint64_t join_tsc(unsigned low, unsigned high) noexcept {
    return (static_cast<std::uint64_t>(high) << 32) | low;
}

// Instruction helpers require the corresponding capability to have been
// checked outside the measurement loop. Memory clobbers constrain compiler
// motion. Raw RDTSC has no hardware ordering fence.
inline std::uint64_t raw_rdtsc() noexcept {
    unsigned low, high;
    __asm__ __volatile__("rdtsc" : "=a"(low), "=d"(high) :: "memory");
    return join_tsc(low, high);
}

// Intel LFENCE orders prior instruction execution and prior loads here;
// the second LFENCE prevents later execution from crossing the read.
// This sequence does not wait for earlier stores to become globally visible.
inline std::uint64_t ordered_rdtsc() noexcept {
    unsigned low, high;
    __asm__ __volatile__("lfence\n\trdtsc\n\tlfence" : "=a"(low), "=d"(high) :: "memory");
    return join_tsc(low, high);
}

struct TscStamp {
    std::uint64_t ticks;
    unsigned aux;
};

// RDTSCP waits for earlier instructions and loads, without draining earlier
// stores. LFENCE after it keeps later execution from crossing the endpoint.
inline TscStamp ordered_rdtscp() noexcept {
    unsigned low, high, aux;
    __asm__ __volatile__("rdtscp\n\tlfence" : "=a"(low), "=d"(high), "=c"(aux) :: "memory");
    return {join_tsc(low, high), aux};
}

inline std::uint64_t ordered_start() noexcept { return ordered_rdtsc(); }
inline TscStamp ordered_end() noexcept { return ordered_rdtscp(); }
#endif

}  // namespace lowlat::benchmark_support
