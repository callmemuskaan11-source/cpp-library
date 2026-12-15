find_package(Threads REQUIRED)

# Build the executable that runs the LowLat tests.
add_executable(lowlat_tests
    test_smoke.cpp
    test_common.cpp
    test_timer.cpp
    test_tsc_clock.cpp
    test_histogram.cpp
    test_spsc.cpp
    test_spsc_stress.cpp
    test_mutex_ring_buffer.cpp
    test_mutex_std_queue.cpp
    test_pool.cpp
    test_logger.cpp
)

target_include_directories(lowlat_tests PRIVATE "${PROJECT_SOURCE_DIR}/benchmarks")

# Use LowLat's compile settings and GoogleTest's test runner.
target_link_libraries(lowlat_tests PRIVATE lowlat GTest::gtest_main Threads::Threads)

# Load CMake's GoogleTest integration.
include(GoogleTest)

# Bound each test process, including logger lifecycle and stress cases.
# Allow time for the million-record test's 90-second submission deadline,
# followed by joining, draining, and streaming validation under sanitizers.
gtest_discover_tests(lowlat_tests PROPERTIES TIMEOUT 120)

# Keep global allocation replacements out of the main test executable.
if(LOWLAT_SANITIZE STREQUAL "thread" AND CMAKE_CXX_COMPILER_ID MATCHES "^(Clang|AppleClang)$")
    message(STATUS "Excluding lowlat_allocation_tests: global new/delete replacements conflict with Clang ThreadSanitizer")
else()
    add_executable(lowlat_allocation_tests test_histogram_allocations.cpp)
    target_link_libraries(lowlat_allocation_tests PRIVATE lowlat GTest::gtest_main Threads::Threads)
    # Bound the 90-second logger submission deadline, drain, and output checks.
    gtest_discover_tests(lowlat_allocation_tests PROPERTIES TIMEOUT 120)
endif()
