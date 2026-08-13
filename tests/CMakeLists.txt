# Shared allocation-trap support code, used by every test target and (from
# M4) bench/ targets alike. Lives here rather than in engine/ because it is
# test/bench tooling, not engine logic: it replaces global operator new to
# enforce CLAUDE.md hard constraint #1 from outside the code under test.
add_library(hotpath_guard STATIC
  support/hot_path_guard.cpp
)
target_include_directories(hotpath_guard PUBLIC support)
target_link_libraries(hotpath_guard PUBLIC ome_warnings)
target_compile_features(hotpath_guard PUBLIC cxx_std_20)

# Scratch directory for runtime_test.cpp's journal output files (build
# tree, not source tree -- these are test artifacts, not checked-in data).
set(OME_RUNTIME_SCRATCH_DIR "${CMAKE_CURRENT_BINARY_DIR}/runtime_scratch")
file(MAKE_DIRECTORY "${OME_RUNTIME_SCRATCH_DIR}")

add_executable(unit_tests
  fixed_test.cpp
  types_test.cpp
  pool_test.cpp
  spsc_test.cpp
  hot_path_guard_test.cpp
  ladder_test.cpp
  book_test.cpp
  golden_test.cpp
  runtime_test.cpp
  platform_test.cpp
  md_test.cpp
  e2e_test.cpp
)
target_include_directories(unit_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../tools)
target_compile_definitions(unit_tests PRIVATE
  OME_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden"
  OME_RUNTIME_SCRATCH_DIR="${OME_RUNTIME_SCRATCH_DIR}"
)
target_link_libraries(unit_tests PRIVATE engine runtime md hotpath_guard Threads::Threads GTest::gtest GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(unit_tests)

# --- oracle_tests: differential property test against the naive reference
# engine (CLAUDE.md testing doctrine item 2). A separate target from
# unit_tests: its runtime profile (10M ops x 3 seeds) is nothing like the
# millisecond-scale unit suite, and CLAUDE.md's own target list ("engine,
# unit_tests, oracle_tests, ...") already names it as distinct.
add_executable(oracle_tests
  oracle/oracle_test.cpp
)
target_include_directories(oracle_tests PRIVATE oracle support)
target_link_libraries(oracle_tests PRIVATE engine Threads::Threads GTest::gtest GTest::gtest_main)

gtest_discover_tests(oracle_tests)
