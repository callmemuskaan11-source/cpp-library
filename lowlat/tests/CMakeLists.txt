# Build the executable that runs the LowLat tests.
add_executable(lowlat_tests
    test_smoke.cpp
    test_common.cpp
    test_timer.cpp
    test_histogram.cpp
)

# Use LowLat's compile settings and GoogleTest's test runner.
target_link_libraries(lowlat_tests PRIVATE lowlat GTest::gtest_main)

# Load CMake's GoogleTest integration.
include(GoogleTest)

# Discover individual GoogleTest cases and register them with CTest.
gtest_discover_tests(lowlat_tests)
