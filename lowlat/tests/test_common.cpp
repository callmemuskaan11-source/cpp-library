#include <lowlat/common.hpp>

#include <gtest/gtest.h>

static_assert(lowlat::kCacheLine != 0 &&
                  (lowlat::kCacheLine & (lowlat::kCacheLine - 1)) == 0,
              "kCacheLine must be a nonzero power of two");

TEST(CommonTest, CacheLineSizeIs64Bytes) {
    EXPECT_EQ(lowlat::kCacheLine, 64u);
}
