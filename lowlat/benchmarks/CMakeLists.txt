# Build the standalone timer benchmark with the LowLat usage requirements.
add_executable(bench_timer bench_timer.cpp)
target_link_libraries(bench_timer PRIVATE lowlat)
