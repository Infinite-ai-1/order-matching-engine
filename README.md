# order-matching-engine

A production-grade, in-memory limit order book matching engine in C++20:
price-time priority matching, self-trade prevention, a lock-free SPSC
runtime pipeline, and a market-data publisher (L2 depth + L3 order feed)
with sequence-gap recovery. Built milestone-by-milestone against two
authoritative design documents in this repo:

- **[`CLAUDE.md`](CLAUDE.md)** — the operating contract: hard constraints
  (zero hot-path allocation, fixed-point math, determinism, cache-conscious
  layout), the milestone plan, and the testing doctrine.
- **[`BLUEPRINT.md`](BLUEPRINT.md)** — the design authority: structure
  sizes, the concurrency model, and the algorithms.

Where a design decision needed a documented rationale beyond what those two
files specify, it's in **[`docs/decisions/`](docs/decisions/)**.

## Status

All five milestones CLAUDE.md defines are complete:

| Milestone | What | Status |
|---|---|---|
| M1 | Core types, fixed-point math, slab pool with generation tags | done |
| M2 | Price ladder, matching, full edge-case ledger (E1-E9), oracle + golden tapes | done |
| M3 | Concurrency runtime: SPSC rings, gateway, matcher thread, journal writer | done |
| M4 | Benchmark harness (micro + replay), latency gate, perf-run tooling | done |
| M5 | Market data publisher: L2 shadow ladder, conflation, snapshot recovery, L3 fanout | done |

`matchd` runs the full four-thread pipeline end to end. Everything below
this line is native-Windows/MinGW dev-box output (see
[Known gaps](#known-gaps) for exactly what that does and doesn't prove).

## Architecture: four threads, five rings

```
                     core 2 (isolated)              core 3 (isolated)             core 4 (isolated)
  sim clients -> [Gateway G0] --ingress0--> |                        | --MD ring--> [MD Publisher]
  sim clients -> [Gateway G1] --ingress1--> |        MATCHER         |                 |
                       ^                    |     (owns the book)    |                 +--> L2: shadow ladder
                       |                    |                        |                 |     (BookSide, rebuilt
                  ack rings (feedback:      +------------------------+                 |      purely from
                  client_ref -> engine_id)          |                                  |      LevelDelta events)
                                                     | report ring                     |
                 core 5 (isolated)                   v                                 +--> L3: zero-copy fanout
                                          [Exec Reports + Journal writer]                     (Ack/Trade/CancelOk/
                                                                                                Expired, unchanged)
  cores 0-1: OS, IRQs, logging, control plane. SMT sibling of core 3 left idle.
```

- **Matcher** (`engine/book.cpp`, run by `runtime/matcher_loop.hpp`): the
  single writer of book memory. Owns the price ladder (flat array + 3-tier
  occupancy bitmap), the order pool (generation-tagged slab), and assigns
  every event's monotonic `seq`. Zero allocation, zero syscalls, zero locks
  after init — busy-spins with `_mm_pause()`.
- **Gateway** (`runtime/gateway.hpp`): validates and translates client
  requests, one per client session in the target topology (this v1 has no
  real network transport, so gateways are driven by whichever thread calls
  `submit()` — a test's own thread, a stress harness's own worker threads,
  or eventually a real session thread).
- **Journal writer** (`runtime/journal.hpp`): drains the report ring
  (`Ack`/`Reject`/`Trade`/`CancelOk`/`Expired`), appends to an on-disk event
  tape. Recovery replays the *inbound* tape through a fresh engine;
  determinism guarantees an identical outcome.
- **MD publisher** (`md/publisher.hpp`): drains a **second**, independent
  egress ring (SPSC is single-consumer, so market data needed its own
  physical ring, not a second reader on the report ring). Carries the full
  mirrored order-lifecycle stream plus `LevelDelta` — see
  [`docs/decisions/003`](docs/decisions/003-md-ring-carries-full-order-lifecycle.md)
  for why that's broader than BLUEPRINT.md 2.5's literal `{Trade,
  LevelDelta}`. Maintains its own shadow ladder (L2), conflates bursts
  per level between publish ticks, and fans out the raw stream unchanged
  (L3). Snapshot serialization uses AVX2 non-temporal stores (portable
  memcpy fallback); a `RecoveringL2Consumer` detects a sequence gap and
  resynchronizes from a snapshot rather than silently drifting.

Both egress rings carry a matcher-assigned monotonic `seq`, but the two
sequences are **independent** — each ring only needs to be internally
monotonic (BLUEPRINT.md 2.6), and sharing one global counter across rings
turned out to actively break things (see the M5 runtime-wiring note in
[`docs/decisions/003`](docs/decisions/003-md-ring-carries-full-order-lifecycle.md)
and project memory: wiring the MD ring unconditionally into `Runtime`
shifted every report-ring event's `seq` until this was fixed).

## Repository layout

```
engine/    core library: types, fixed-point math, the order pool, the
           price ladder, OrderBook (match/rest/cancel/replace). No I/O,
           no threads, no allocation after init.
runtime/   threads, pinning, ring wiring: Gateway, MatcherLoop,
           JournalWriter, top-level Runtime, the matchd binary.
md/        market data publisher: ShadowLadder (L2), Conflator,
           snapshot serialization + RecoveringL2Consumer, L3Fanout,
           the top-level Publisher thread.
bench/     Google Benchmark micro suite + the custom Coordinated-
           Omission-corrected replay harness.
tests/     GTest units, the differential oracle, golden tapes, the
           end-to-end smoke/stress suite.
tools/     tapetool (dump/diff/verify event tapes), gen_golden_tapes,
           perfrun.sh, latency_gate.sh.
docs/decisions/   short write-ups for any decision that touches something
           BLUEPRINT.md specifies, or extends it where it was silent.
```

## Building

The canonical target is Linux/GCC via the committed `CMakePresets.json`
(`release`, `dev`, `asan-ubsan`, `tsan`). This repo has also been built and
tested on native Windows/MinGW-w64 via a machine-local, gitignored
`CMakeUserPresets.json` (WSL unavailable on that dev machine — see
[Known gaps](#known-gaps)); if you're on Windows without WSL, that's the
path to reach for.

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

Every preset builds with `-Wall -Wextra -Werror` scoped to this project's
own targets (GoogleTest/Google Benchmark, pulled in via `FetchContent`,
are not gated on — see `CMakeLists.txt`'s own comments for the one
upstream warning that trips on Windows).

## Testing

Full doctrine is in CLAUDE.md; in brief, `ctest` runs:

- **Unit + invariant suite**: book-never-crossed, per-level conservation,
  FIFO order, bitmap consistency — checked after golden tapes and inside
  the oracle differential test.
- **Differential oracle** (`OracleDifferential.*`): 10M mixed ops × 3 fixed
  seeds against a deliberately naive, allocation-happy reference engine.
  Full trade tapes and final book state must match exactly.
- **Golden tapes** (`GoldenTapes.*` / `RuntimeGoldenTapes.*`): one checked-in
  tape per edge-case (E1-E9), replayed both directly through `OrderBook`
  and through the full threaded `Runtime`, each verified against a
  checked-in FNV-1a hash of the event tape.
- **Market data** (`md_test.cpp`): shadow book equals the matcher's own
  book after every golden tape; snapshot fuzz (dropped deltas) recovers via
  sequence-gap detection, across several drop patterns/seeds.
- **End-to-end** (`EndToEnd.*`): a smoke flow and a stress flow (four
  gateways, four concurrent submitter threads, 100K ops) driven through a
  real `Runtime` — genuine multi-threaded cross-ring traffic, not a
  synchronous simulation — verified against the full invariant suite plus
  shadow-book-equals-matcher-book afterward.

Current result on the native-Windows/MinGW dev box: **124/127 pass.** The
3 failures are `HotPathGuardDeathTest.*`, a documented GTest
`CreateProcess`-handshake race specific to Windows death tests (not an
engine bug — see project memory); expected to pass once run on Linux.

## Performance

**These are native-Windows/MinGW dev-box numbers, not BLUEPRINT.md-protocol
numbers.** `tools/perfrun.sh` verifies pinning, invariant TSC, governor,
hugepages, and mlockall headroom before it will certify a run — this
machine has none of that (no isolated cores, no hugepage/mlockall support
path exercised, unpinned threads), and `perfrun.sh` correctly refuses to
label output from it as verified. `bench/baselines.json` stays a
documented `PENDING` placeholder for exactly this reason (see
[`docs/decisions/002`](docs/decisions/002-m4-bench-protocol-unverified-on-linux.md)).
Treat everything below as "the pipeline works and is roughly this fast on
one unpinned dev machine," not an engineering target.

Micro suite (`bench/micro_bench`, book warm, 64 resting levels/side):

| op class | time | throughput |
|---|---:|---:|
| add (passive, no cross) | ~30 ns | ~34 M/s |
| cancel | ~365 ns | ~2.8 M/s |
| cross, 1 level | ~386 ns | ~2.6 M/s |
| aggressive sweep, 3 levels | ~439 ns | ~2.2 M/s |

Replay harness (`bench/replay_bench`, 100K ops/mix, Coordinated-Omission
corrected — the p99+ tail is dominated by this machine having no isolated
cores/RT scheduling, exactly what `perfrun.sh`'s checks exist to catch):

| mix | corrected p50 | corrected p90 | raw p50 | raw p90 |
|---|---:|---:|---:|---:|
| add-heavy (55/35/10) | 208 ns | 399 ns | 180 ns | 359 ns |
| cancel-heavy (30/60/10) | 206 ns | 428 ns | 179 ns | 399 ns |
| cross-heavy (40/30/30) | 211 ns | 405 ns | 182 ns | 361 ns |

The end-to-end stress test (`EndToEnd.StressSustainedConcurrentLoadAcrossAllFourThreads`,
4 gateways × 25K ops submitted concurrently) surfaced a real sizing
characteristic worth knowing about: under sustained, unpaced concurrent
submission, the per-gateway ack-feedback ring (`kAckRingCapacity`, sized
for "far lower volume than the main event stream") can be the first thing
to back up — acks are dropped gracefully (CLAUDE.md's E7 "drops nothing
silently" ethos: counted, never fatal, never corrupts state) rather than
blocking the matcher, and final book/shadow-book state is still exactly
correct every time this was run. Something to tune if a real deployment's
gateway threads won't naturally pace themselves the way network I/O would.

## Known gaps

- **TSan** and the Linux-only `mlockall`/hugepage/`pthread_setaffinity_np`
  bring-up paths (`runtime/platform.hpp`) are written exactly to
  BLUEPRINT.md 3.4's spec but have not been compiled or run so far --
  WSL/virtualization is unavailable on the only dev machine used this
  project. Flagged loudly, not silently, per CLAUDE.md's own precedent for
  a gate that can't run somewhere. See
  [`docs/decisions/001`](docs/decisions/001-m3-tsan-and-linux-paths-unverified.md).
- **`bench/baselines.json` is `PENDING`**: no BLUEPRINT-protocol-verified
  latency numbers exist yet. `ci/latency_gate.sh` skips loudly (not a CI
  failure, not a silent pass) until a real Linux perf runner produces them.
  See [`docs/decisions/002`](docs/decisions/002-m4-bench-protocol-unverified-on-linux.md).
- **`md::Publisher` has no wired-up subscriber transport**: `L3Fanout`
  and the depth-frame ring are real and tested, but nothing in `matchd`
  currently connects an external L3/L2 subscriber to them (v1 has no real
  network client transport at all, matching the gateway side's own
  "sim clients" scope note in BLUEPRINT.md 2.1).
