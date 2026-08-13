cmake_minimum_required(VERSION 3.26)
project(order_matching_engine LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# -Wall -Wextra -Werror on every preset (CLAUDE.md "Build & toolchain"),
# scoped to our own targets only. Not linked into the FetchContent'd
# GoogleTest target below -- its warnings aren't ours to gate the build on.
add_library(ome_warnings INTERFACE)
target_compile_options(ome_warnings INTERFACE -Wall -Wextra -Werror)

# --- engine: core library ---------------------------------------------------
# Header-only through M1 (types.hpp, fixed.hpp, pool.hpp, spsc.hpp): no I/O,
# no threads, no allocation after init (CLAUDE.md hard constraint #1).
#
# M2 adds compiled sources (book.cpp), so this is now a real STATIC library.
# -fno-exceptions -fno-rtti (hard constraint #2) is PRIVATE to engine's own
# compilation -- forcing it PUBLIC would propagate to unit_tests, which needs
# exceptions for GTest. ladder.hpp stays header-only (no new .cpp needed).
add_library(engine STATIC
  engine/book.cpp
)
target_include_directories(engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/engine)
target_compile_features(engine PUBLIC cxx_std_20)
target_link_libraries(engine PUBLIC ome_warnings)
target_compile_options(engine PRIVATE -fno-exceptions -fno-rtti)

# --- GoogleTest + Google Benchmark, pinned (CLAUDE.md "Build & toolchain") -
include(FetchContent)
FetchContent_Declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG        v1.15.2
)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

FetchContent_Declare(
  benchmark
  GIT_REPOSITORY https://github.com/google/benchmark.git
  GIT_TAG        v1.9.1
)
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
set(BENCHMARK_DOWNLOAD_DEPENDENCIES OFF CACHE BOOL "" FORCE)
# Benchmark's own CMakeLists.txt applies its own -Werror by default (not
# ours -- like GoogleTest above, its warnings aren't ours to gate the
# build on). Disabled here because it trips on a genuine upstream
# incompatibility between benchmark v1.9.1's Windows sysinfo.cc and this
# compiler (-Werror=switch on an unhandled CacheUnknown enumerator), not
# anything in our own code.
set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(benchmark)

find_package(Threads REQUIRED)

enable_testing()
add_subdirectory(tools)
add_subdirectory(runtime)
add_subdirectory(md)
add_subdirectory(bench)
add_subdirectory(tests)
