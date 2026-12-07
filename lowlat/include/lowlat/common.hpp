#pragma once

#include <cstddef>

namespace lowlat {

// Assume 64 bytes, a common cache-line size, so future alignment and padding
// can keep independently written data on separate lines and avoid false sharing.
inline constexpr std::size_t kCacheLine = 64;

}  // namespace lowlat
