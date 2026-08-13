# platform: thread pinning, mlock/hugepage bring-up -- split into its own
# target (still built from a file physically inside runtime/) so md/ can
# depend on just the pinning helper without depending on the full runtime
# library, which itself depends on md/ (M5: Runtime owns an md::Publisher).
# runtime -> md -> platform, plus runtime -> platform directly; no cycle.
add_library(platform STATIC
  platform.cpp
)
target_include_directories(platform PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(platform PUBLIC ome_warnings)

# runtime: threads, ring wiring (BLUEPRINT.md 2, CLAUDE.md M3/M5). Not
# engine/ -- no -fno-exceptions/-fno-rtti constraint, full standard library
# is fair game (gateway validation, client-ref maps, and the journal
# writer are all off the matcher's own hot path).
add_library(runtime STATIC
  gateway.cpp
  matcher_loop.cpp
  journal.cpp
  runtime.cpp
)
target_include_directories(runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(runtime PUBLIC engine md platform ome_warnings Threads::Threads)

# matchd: the runtime binary (CLAUDE.md repo layout).
add_executable(matchd
  main.cpp
)
target_link_libraries(matchd PRIVATE runtime)
