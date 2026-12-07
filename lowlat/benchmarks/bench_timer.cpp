#include <lowlat/timer.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <vector>

namespace {

constexpr std::size_t kWarmupCalls = 100'000;
constexpr std::size_t kCallsPerRun = 1'000'000;
constexpr std::size_t kRunCount = 20;
constexpr std::size_t kDeltaCount = 1'000'000;

// GCC and Clang must materialize the input. The empty asm emits no fence.
inline void consume(std::uint64_t timestamp) noexcept {
    __asm__ __volatile__("" : : "r"(timestamp) : "memory");
}

// Nearest rank, with the percentile expressed in thousandths.
std::uint64_t percentile(const std::vector<std::uint64_t>& sorted, std::size_t rank) {
    const auto index = (sorted.size() * rank + 999) / 1000 - 1;
    return sorted[index];
}

}  // namespace

int main() {
    std::array<std::uint64_t, kRunCount> totals{};
    std::array<double, kRunCount> averages{};
    std::vector<std::uint64_t> deltas(kDeltaCount);

    for (std::size_t call = 0; call < kWarmupCalls; ++call) {
        consume(lowlat::Timer::now_ns());
    }

    for (auto& total : totals) {
        const auto start = lowlat::Timer::now_ns();
        for (std::size_t call = 0; call < kCallsPerRun; ++call) {
            consume(lowlat::Timer::now_ns());
        }
        total = lowlat::Timer::now_ns() - start;
    }

    auto previous = lowlat::Timer::now_ns();
    for (auto& delta : deltas) {
        const auto current = lowlat::Timer::now_ns();
        delta = current - previous;
        previous = current;
    }

    std::cout << std::fixed << std::setprecision(3)
              << "Batched timer calls (" << kCallsPerRun << " calls per run)\n";
    for (std::size_t run = 0; run < kRunCount; ++run) {
        averages[run] = static_cast<double>(totals[run]) / kCallsPerRun;
        std::cout << "Run " << run + 1 << ": " << totals[run] << " ns total, "
                  << averages[run] << " ns/call\n";
    }

    std::sort(averages.begin(), averages.end());
    const auto middle = averages.size() / 2;
    const auto median = (averages[middle - 1] + averages[middle]) / 2.0;
    const auto mean = std::accumulate(averages.begin(), averages.end(), 0.0) / averages.size();
    std::cout << "\nPer-run averages (ns/call)\n"
              << "Min: " << averages.front() << "\nMedian: " << median
              << "\nMean: " << mean << "\nMax: " << averages.back() << '\n';

    std::sort(deltas.begin(), deltas.end());
    std::cout << "\nConsecutive timestamp differences (" << deltas.size() << " samples)\n"
              << "p50: " << percentile(deltas, 500) << " ns\n"
              << "p99: " << percentile(deltas, 990) << " ns\n"
              << "p99.9: " << percentile(deltas, 999) << " ns\n";
}
