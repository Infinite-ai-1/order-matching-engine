# Market data publisher (BLUEPRINT.md 2.1, 2.5; CLAUDE.md M5): shadow L2
# ladder, per-level conflation, NT-store snapshot serialization + recovery,
# zero-copy L3 fanout. Depends on runtime/ only for its thread-pinning
# helper (runtime/platform.hpp) -- not gateway/matcher/journal logic.
add_library(md STATIC
  shadow_ladder.cpp
  conflator.cpp
  snapshot.cpp
  l3_fanout.cpp
  publisher.cpp
)
target_include_directories(md PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(md PUBLIC engine runtime ome_warnings)
