# Build the executable that runs the LowLat tests.
add_executable(lowlat_tests
    test_smoke.cpp
    test_common.cpp
    test_timer.cpp
    test_histogram.cpp
    test_spsc.cpp
)

# Use LowLat's compile settings and GoogleTest's test runner.
target_link_libraries(lowlat_tests PRIVATE lowlat GTest::gtest_main)

# Load CMake's GoogleTest integration.
include(GoogleTest)

# Discover individual GoogleTest cases and register them with CTest.
gtest_discover_tests(lowlat_tests)

# Keep global allocation replacements out of the main test executable.
add_executable(lowlat_allocation_tests test_histogram_allocations.cpp)
target_link_libraries(lowlat_allocation_tests PRIVATE lowlat GTest::gtest_main)
gtest_discover_tests(lowlat_allocation_tests)
