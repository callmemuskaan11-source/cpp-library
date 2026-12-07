# Require CMake 3.16 or newer.
cmake_minimum_required(VERSION 3.16)

# Define the project name, version, and language.
project(lowlat VERSION 0.1.0 LANGUAGES CXX)

# Default to standard C++ mode for targets created in this project.
set(CMAKE_CXX_EXTENSIONS OFF)

# Create a header-only library that exposes usage requirements to consumers.
add_library(lowlat INTERFACE)

# Expose the include root so consumers can include <lowlat/common.hpp>.
target_include_directories(lowlat INTERFACE
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
)

# Require C++17 or newer when compiling consumers of lowlat.
target_compile_features(lowlat INTERFACE cxx_std_17)

# Enable strict warnings for consumers built with GCC or Clang.
target_compile_options(lowlat INTERFACE
    "$<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang,AppleClang>:-Wall;-Wextra;-Wpedantic;-Werror>"
)

# Accept only supported sanitizer modes and keep ASan and TSan separate.
set(LOWLAT_SANITIZE "" CACHE STRING "Sanitizers: address, undefined, address,undefined, or thread")
if(NOT LOWLAT_SANITIZE STREQUAL "")
    if(NOT LOWLAT_SANITIZE MATCHES "^(address|undefined|address,undefined|thread)$")
        message(FATAL_ERROR
            "Unsupported LOWLAT_SANITIZE value '${LOWLAT_SANITIZE}'. "
            "Use an empty string, address, undefined, address,undefined, or thread.")
    endif()
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        message(FATAL_ERROR
            "LOWLAT_SANITIZE requires GCC or Clang. Found '${CMAKE_CXX_COMPILER_ID}'.")
    endif()

    # Instrument consumers and link the matching sanitizer runtime.
    target_compile_options(lowlat INTERFACE
        "-fsanitize=${LOWLAT_SANITIZE}" -fno-omit-frame-pointer
    )
    target_link_options(lowlat INTERFACE "-fsanitize=${LOWLAT_SANITIZE}")

    # Stop execution after a UBSan finding so the test fails.
    if(LOWLAT_SANITIZE MATCHES "undefined$")
        target_compile_options(lowlat INTERFACE -fno-sanitize-recover=undefined)
    endif()
endif()

# Load CMake's dependency-fetching commands.
include(FetchContent)

# Fetch the pinned GoogleTest release with a shallow checkout.
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.15.2
    GIT_SHALLOW TRUE
)

# Make the GoogleTest targets available to this build.
FetchContent_MakeAvailable(googletest)

# Enable CTest at the project root.
enable_testing()

# Configure the LowLat test targets.
add_subdirectory(tests)

# Build the standalone timer benchmark on request.
option(LOWLAT_BUILD_BENCHMARKS "Build the LowLat benchmarks" OFF)
if(LOWLAT_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()
