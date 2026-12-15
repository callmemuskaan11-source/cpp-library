# Build the standalone timer benchmark with the LowLat usage requirements.
add_executable(bench_timer bench_timer.cpp)
target_link_libraries(bench_timer PRIVATE lowlat)

# This directory is only configured when LOWLAT_BUILD_BENCHMARKS is enabled.
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "Build Google Benchmark tests")
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "Install Google Benchmark")
FetchContent_Declare(
    googlebenchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG v1.9.1
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(googlebenchmark)

find_package(Threads REQUIRED)
add_executable(bench_spsc bench_spsc.cpp)
target_link_libraries(bench_spsc PRIVATE lowlat benchmark::benchmark Threads::Threads)

add_executable(bench_pool bench_pool.cpp)
target_link_libraries(bench_pool PRIVATE lowlat benchmark::benchmark)

add_executable(bench_logger bench_logger.cpp)
target_link_libraries(bench_logger PRIVATE lowlat benchmark::benchmark Threads::Threads)

add_executable(bench_timer_stage63 bench_timer_stage63.cpp)
target_link_libraries(bench_timer_stage63 PRIVATE lowlat Threads::Threads)
