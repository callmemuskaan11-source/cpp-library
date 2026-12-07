#pragma once

#include <chrono>
#include <cstdint>

namespace lowlat {

class Timer {
public:
    // The epoch is unspecified. Use differences to measure elapsed time.
    // Nanosecond units do not guarantee nanosecond resolution or accuracy.
    static std::uint64_t now_ns() noexcept {
        const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
        const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed);
        return static_cast<std::uint64_t>(nanoseconds.count());
    }
};

}  // namespace lowlat
