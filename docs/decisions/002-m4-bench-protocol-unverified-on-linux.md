# 002: M4's benchmark protocol is built and functionally tested, but never run on the Linux topology it targets

**Status:** open, pending a real Linux perf runner.

## What this is about

CLAUDE.md's "Benchmark protocol" and M4 DoD assume `tools/perfrun.sh` runs on a
pinned, isolated, hugepage/mlockall-backed Linux box (BLUEPRINT.md 2.1/3.4) and
produces numbers that go into `bench/baselines.json`, gated thereafter by
`ci/latency_gate.sh`. This development machine is the same native-Windows/MinGW
environment as [[001]] (WSL unavailable, BIOS virtualization disabled) -- it
cannot exercise `/proc/cpuinfo`, `/sys/devices/system/cpu/.../cpufreq`,
`/sys/kernel/mm/hugepages`, `isolcpus`, or Linux `mlockall`/`pthread_setaffinity_np`
at all.

## What was actually built and verified this session

- `bench/micro_bench.cpp` (Google Benchmark suite: `BM_AddPassive`,
  `BM_CancelRandom`, `BM_Cross1Level`, `BM_AggressiveSweep3Levels`) and
  `bench/replay_bench.cpp` (custom Coordinated-Omission-corrected replay
  harness, scheduled-send TSC timestamps, all three BLUEPRINT.md 3.2 standard
  mixes) both compile and run correctly on this machine. `replay_bench` now
  also accepts `--gateway-core`/`--matcher-core` so a real protocol run can
  actually pin its two threads, not just claim to.
- `tools/perfrun.sh`'s environment-verification checks (Linux, invariant TSC,
  isolated cores, governor, hugepages, memlock headroom, matcher-core SMT
  sibling) were **code-reviewed against BLUEPRINT.md 3.4, not run for real** --
  this machine has none of `/proc/cpuinfo`'s Linux semantics or the sysfs
  paths they read, so the checks themselves are unproven until a real Linux
  box runs them. What **was** genuinely exercised (this machine's `uname -s`
  really does say `MINGW64_NT-...`, so the "not Linux" branch is real, not
  simulated): running `tools/perfrun.sh` with no flags correctly refuses to
  produce a results file and exits nonzero, listing every failed check; running
  it with `--allow-unverified` correctly runs the full micro_bench +
  replay_bench (x3 mixes) pipeline to completion and stamps
  `fingerprint.json` with `"verified": false`.
- `ci/latency_gate.sh`'s comparison logic (percentile extraction from
  Google Benchmark's per-repetition JSON, percentile extraction from
  `replay_bench`'s stdout, the ±10% tolerance comparison table, pass/fail
  exit codes) **was** genuinely exercised end-to-end: a disposable local copy
  of `bench/baselines.json` was temporarily flipped to `"status": "VERIFIED"`
  with known numbers (and the smoke run's `fingerprint.json` flipped to
  `"verified": true`) to drive both a passing comparison and a deliberate
  regression through the real script, confirming the table renders correctly,
  `null` baseline entries print `n/a` instead of crashing on arithmetic, and
  the exit code is 0 on pass / 1 on regression. The real, checked-in
  `bench/baselines.json` was restored byte-for-byte afterward (diffed against
  a backup to confirm). Its own skip-loudly path (`status: "PENDING"` -> exit
  0 with a banner, no comparison attempted) is exercised on every run against
  the real committed file, since that IS this repo's current state.
- A real prerequisite gap was hit and fixed for real, not just documented:
  `jq` (required by `ci/latency_gate.sh` for JSON parsing) was not present on
  this machine and was installed via `winget install jqlang.jq`. Any Linux CI
  runner this eventually runs on needs `jq` available too -- add it to the CI
  image/setup step when this gate is wired into a real pipeline.

## Known methodology gap, not just an environment gap

`bench/micro_bench.cpp`'s own header already says Google Benchmark's aggregate
mean/median/stddev over a single run is "not adequate for tails." CLAUDE.md's
protocol still asks for p50/p99 "per op class," including the four micro
benchmarks. `tools/perfrun.sh` closes this with `--benchmark_repetitions=15
--benchmark_report_aggregates_only=false` and `ci/latency_gate.sh` takes
p50/p99 across those 15 repetition-level means -- a repetition-level proxy for
tail behavior, not `replay_bench`'s genuine per-call percentiles. This is
documented inline in both scripts and in `bench/baselines.json`'s per-op-class
`source` field so it's never confused with the real thing. If this proxy turns
out too noisy once real hardware is available, the alternative is extending
`micro_bench.cpp` with its own manual TSC-sample-and-sort loop per iteration
(what `replay_bench` already does), at the cost of losing Google Benchmark's
auto-scaling/statistics convenience.

## A genuine bug found while doing this, unrelated to M4 itself

While checking `git status` before this build, `engine/book.hpp`/`.cpp` showed
as modified against `HEAD` in a way this session hadn't made: `AckInfo`, a
struct that reports a fresh engine id back to the caller of
`OrderBook::on_msg`/`on_new`/`on_replace`, keyed by `client_ref`
(BLUEPRINT.md [D3]'s gateway-side id-translation map depends on it). The
already-committed, already-pushed M3 commit (`03b9e36`) has
`runtime/matcher_loop.cpp` calling `book_->on_msg(msg, &ack_info)` --
**but the `engine/book.hpp` committed in that same commit only declares the
single-argument `on_msg(const InboundMsg&)`.** That commit does not compile
from a clean checkout. The `AckInfo` mechanism was present, uncommitted, in
this session's working tree (most likely written during the M3 session to make
the gateway's id-translation tests pass, then never included in the commit),
meaning M3's "TSan clean / ctest green" claims were validated against a dirty
tree, not the state actually pushed to `origin/feature/m1-primitives`. The fix
is exactly the working-tree diff already present -- nothing new was written to
resolve it -- and it will be included in whatever commit captures this
session's M4 work, so `HEAD` becomes buildable again. Flagged here rather than
silently folded in because a broken pushed commit is a process fact worth
recording, not something to quietly paper over.

## What would close this gap

Run `tools/perfrun.sh` (no `--allow-unverified`) on a real, dedicated,
BLUEPRINT.md 3.4-provisioned Linux perf box. If every check passes, it
produces a `fingerprint.json` stamped `verified: true` plus real
`micro_bench.json`/`replay_*.txt` output; replace `bench/baselines.json`'s
contents wholesale (status -> `VERIFIED`, every `null` filled in, `protocol`
stamped with the run's fingerprint) in the same PR, per CLAUDE.md's own rule
("improvements update the baseline in the same PR that caused them"). From
that point on, `ci/latency_gate.sh` run on the same class of runner will do a
real comparison instead of skipping loudly.
