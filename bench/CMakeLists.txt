# Google Benchmark micro suite (BLUEPRINT.md 3.2).
add_executable(micro_bench
  micro_bench.cpp
)
target_link_libraries(micro_bench PRIVATE engine benchmark::benchmark)

# Custom replay harness: tail latency + throughput, scheduled-send
# timestamps, Coordinated Omission correction (BLUEPRINT.md 3.2).
add_executable(replay_bench
  replay_bench.cpp
)
target_link_libraries(replay_bench PRIVATE runtime)
