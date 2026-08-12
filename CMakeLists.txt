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
# M2 adds compiled sources (book.cpp) and this stops being INTERFACE-only;
# -fno-exceptions -fno-rtti (hard constraint #2) gets applied to that target
# specifically at that point, not here -- forcing it on this INTERFACE
# target would propagate to unit_tests, which needs exceptions for GTest.
add_library(engine INTERFACE)
target_include_directories(engine INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/engine)
target_compile_features(engine INTERFACE cxx_std_20)
target_link_libraries(engine INTERFACE ome_warnings)

# --- GoogleTest, pinned (CLAUDE.md "Build & toolchain") --------------------
# Google Benchmark (1.9.x) joins this FetchContent block in M4, when bench/
# first has a target to consume it.
include(FetchContent)
FetchContent_Declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG        v1.15.2
)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

find_package(Threads REQUIRED)

enable_testing()
add_subdirectory(tests)
