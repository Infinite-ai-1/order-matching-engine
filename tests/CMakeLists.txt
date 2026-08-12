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

add_executable(unit_tests
  fixed_test.cpp
  types_test.cpp
  pool_test.cpp
  spsc_test.cpp
  hot_path_guard_test.cpp
  ladder_test.cpp
  book_test.cpp
)
target_link_libraries(unit_tests PRIVATE engine hotpath_guard Threads::Threads GTest::gtest GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(unit_tests)
