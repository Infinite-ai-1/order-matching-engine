# tapetool: dump/replay/diff/verify inbound and event tapes.
add_executable(tapetool
  tapetool.cpp
)
target_link_libraries(tapetool PRIVATE engine)

# gen_golden_tapes: one-time generator for tests/golden/*.tape (CLAUDE.md
# testing doctrine item 3). Not part of the test suite -- run manually from
# the repo root when the golden tapes need to be (re)produced.
add_executable(gen_golden_tapes
  gen_golden_tapes.cpp
)
target_link_libraries(gen_golden_tapes PRIVATE engine)
