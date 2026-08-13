# Market data publisher (BLUEPRINT.md 2.1, 2.5; CLAUDE.md M5): shadow L2
# ladder, per-level conflation, NT-store snapshot serialization + recovery,
# zero-copy L3 fanout. Depends on the `platform` target (runtime/platform.hpp's
# thread-pinning helper) specifically, not the full `runtime` library --
# `runtime` itself depends on `md` (Runtime owns an md::Publisher), so
# depending back on all of `runtime` here would be a cycle.
add_library(md STATIC
  shadow_ladder.cpp
  conflator.cpp
  snapshot.cpp
  l3_fanout.cpp
  publisher.cpp
)
target_include_directories(md PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(md PUBLIC engine platform ome_warnings)
