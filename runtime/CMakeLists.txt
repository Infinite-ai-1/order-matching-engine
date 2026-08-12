# runtime: threads, pinning, ring wiring, mlock/hugepage bring-up
# (BLUEPRINT.md 2, CLAUDE.md M3). Not engine/ -- no -fno-exceptions/-fno-rtti
# constraint, full standard library is fair game (gateway validation,
# client-ref maps, and the journal writer are all off the matcher's own
# hot path).
add_library(runtime STATIC
  platform.cpp
  gateway.cpp
  matcher_loop.cpp
  journal.cpp
  runtime.cpp
)
target_include_directories(runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(runtime PUBLIC engine ome_warnings Threads::Threads)

# matchd: the runtime binary (CLAUDE.md repo layout).
add_executable(matchd
  main.cpp
)
target_link_libraries(matchd PRIVATE runtime)
