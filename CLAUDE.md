# CLAUDE.md: Low-Latency Matching Engine (C++20)

You are building a production-grade, in-memory limit order book matching engine. `BLUEPRINT.md` in this repo root is the design authority: structure sizes, concurrency model, and algorithms are specified there. This file is your operating contract. When this file and convenience conflict, this file wins. When this file and `BLUEPRINT.md` conflict, stop and flag it instead of choosing silently.

## Hard constraints (violating any of these fails the task)

1. **Zero dynamic allocation on the hot path.** After `Engine::init()` returns, no `new`, `malloc`, `std::vector` growth, `std::string`, `std::function`, or any allocating std facility may execute on the matcher, gateway, or publisher threads. Enforced mechanically: debug builds install a global `operator new`/`malloc` hook that calls `std::abort()` once `HotPathGuard::arm()` runs; every test and bench arms it. CI also runs one replay under `heaptrack` and fails on any post-init allocation.
2. **C++20, no raw owning pointers.** Ownership lives in the pool and in `std::unique_ptr` during init only. Hot-path references are 32-bit slot indices per the blueprint. No `shared_ptr` anywhere in the engine. No `virtual` calls, no exceptions, no RTTI in `engine/` (compiled `-fno-exceptions -fno-rtti`); errors are reason codes.
3. **Fixed-point integer math only.** `int64_t` ticks and lots. The tokens `float` and `double` may not appear in `engine/` sources; CI greps and fails the build (`ci/check_no_float.sh`). Products go through `__int128` with range assertions. Nothing on the hot path reads a wall clock; TSC stamps are instrumentation-only and must never influence a matching decision.
4. **Cache-conscious layout is load-bearing.** `static_assert(sizeof(Order)==64)`, `static_assert(sizeof(PriceLevel)==32)`, `static_assert(sizeof(InboundMsg)==64)`, `static_assert(sizeof(EngineEvent)==64)`, and alignment asserts on every ring control word. These asserts are part of the spec; if a change needs to move them, that is a design change requiring a flagged decision, not a silent edit.
5. **Determinism.** Same inbound tape produces a byte-identical event tape (verified by FNV-1a hash of the serialized tape). No unordered-container iteration, no address-dependent behavior, no randomness outside seeded test generators.
6. **Single-writer discipline.** Only the matcher thread touches book memory, the pool, or bitmaps. Cross-thread communication is exclusively the SPSC rings and (if enabled) the ToB seqlock. Any code that breaks this needs redesign, not a mutex.

## Repository layout

```
engine/            core library: no I/O, no threads, no allocation after init
  types.hpp        Order, PriceLevel, messages, enums, static_asserts
  pool.hpp         OrderPool (slab, LIFO free list, generation tags)
  ladder.hpp       BookSide: flat level array + 3-level bitmap
  book.cpp/.hpp    OrderBook: match/rest/cancel/replace, event emission
  spsc.hpp         SpscRing<T,N>
  fixed.hpp        tick/lot math, __int128 helpers
runtime/           threads, pinning, rings wiring, mlock/hugepage bring-up, seqlock ToB
sim/               flow generator: mixes, Poisson arrivals, price walk, scheduled-send stamps
bench/             Google Benchmark micro suite + custom replay harness (TSC, HDR percentiles)
tests/             GTest units, invariant checks, differential oracle, fuzz replay
tools/             tape dump/diff, journal replayer, perf run scripts
ci/                check_no_float.sh, sanitizer runs, latency gate script
```

## Build & toolchain

- CMake >= 3.26, presets: `release` (`-O3 -march=native -flto -DNDEBUG`), `dev` (asserts on, `-O2 -g`), `asan-ubsan`, `tsan`. GTest and Google Benchmark pinned via `FetchContent` (gtest 1.15.x, benchmark 1.9.x).
- Targets: `engine` (static lib), `unit_tests`, `oracle_tests`, `micro_bench`, `replay_bench`, `matchd` (runtime binary), `tapetool`.
- Every preset builds with `-Wall -Wextra -Werror`. `ctest` must pass in `dev`, `asan-ubsan`, and `tsan` before any commit. `tsan` runs the full multi-threaded runtime tests; SPSC rings must be TSan-clean with their acquire/release annotations as written in the blueprint, no suppressions.

## Testing doctrine

1. **Invariant suite** (runs after every operation in `dev` test builds via a debug hook):
   - Book never crossed: `best_bid < best_ask` whenever both sides nonempty.
   - Per touched level: `sum(order.qty_open) == level.total_qty` and `count` matches the FIFO walk.
   - FIFO order within a level is insertion order (time priority).
   - Conservation per order: `filled + open + canceled == qty_total`.
   - Bitmap bits exactly mirror level `count != 0`, all three tiers.
2. **Differential oracle.** `tests/oracle/` contains a deliberately naive reference engine (`std::multimap`-based, allocation-happy, obviously correct, ~200 lines). Property test: seeded xoshiro256++ generator drives 10M mixed ops through both engines; the full trade tapes and final book states must match exactly. Run three fixed seeds in CI, fresh seeds locally. Any divergence is a bug in the fast engine until proven otherwise.
3. **Golden tapes.** Checked-in inbound tapes with checked-in expected event-tape hashes, covering every edge case in the ledger below. `tapetool diff` explains mismatches turn by turn.
4. **Fuzzing.** Structure-aware fuzzer mutates inbound tapes (libFuzzer entry point on the engine, ASan build); crash-free and invariant-clean for 10 min is the CI bar.
5. **Latency regression gate.** `ci/latency_gate.sh` runs `replay_bench` pinned on the designated perf runner and compares p50/p99 per op class against `bench/baselines.json` with a 10% tolerance band. Regressions fail CI; improvements update the baseline in the same PR that caused them. Never run the gate on shared/virtualized runners; if none is available, the gate is skipped loudly, not silently.

## Edge-case ledger (each item = required behavior + required test)

- **E1 Partial fill, maker.** Decrement `qty_open` in place at the level head; maker keeps time priority for the remainder. Emit a `Trade` per fill with both IDs at the **maker's** price. On reaching zero: unlink, free slot, emit nothing extra (the Trade already says it). Test: golden tape `partial_maker.tape`.
- **E2 Partial fill, taker / multi-level sweep.** Taker walks levels via the bitmap while marketable, filling FIFO within each level. Limit residual rests at its own limit; market residual expires (`Ev::Expired`) since market == IOC in v1. Tests: `sweep_3_levels.tape`, `market_empties_book.tape`.
- **E3 Self-trade prevention.** Trigger: `maker.account == taker.account` at fill time (one predictable compare). Policies, config per account, encoded in the event `reason` field: `CN` cancel-newest (default: cancel the incoming remainder, resting order untouched), `CO` cancel-oldest (cancel the resting maker, continue matching), `CB` cancel-both, `DC` decrement-and-cancel (reduce the larger by the smaller, cancel the smaller). No mode may ever print a self-trade. Tests: one golden tape per policy plus an oracle-mode cross-check.
- **E4 Fixed-point arithmetic.** All prices validated to `band_base <= px < band_base + BAND_TICKS` and tick-aligned at the gateway; out-of-band or misaligned prices reject with distinct reason codes before touching the book. Overflow tests at `int64` extremes for qty aggregation and `__int128` notional.
- **E5 Order ID collisions & stale references.** Engine IDs are `{generation:32 | slot:32}`; a cancel/replace is valid iff `pool[slot].id == id`. Stale ID (already filled, already canceled, or recycled slot) fails the compare and rejects `UNKNOWN_ORDER`; this must be a no-op on book state. Duplicate *client* refs are rejected at the gateway map. Tests: cancel-after-fill, cancel-after-cancel, cancel targeting a recycled slot (force reuse in the fixture), duplicate client ref.
- **E6 Replace semantics.** Qty decrease: in place, priority kept, same ID. Qty increase or price change: atomic cancel+new, new ID, new priority; ack carries both IDs. Replace targeting a stale ID follows E5. Tests: all three shapes plus replace-while-partially-filled (open qty may not exceed new total).
- **E7 Ring overflow / pool exhaustion.** Ingress ring full: gateway NACKs `THROTTLED`, increments a counter, drops nothing silently. Pool exhausted: `New` rejects `CAPACITY`; cancels must still succeed (they only free). Test: fixture with a 16-slot pool and an 8-slot ring.
- **E8 Empty/one-sided book.** Market order against an empty opposite side expires in full. Best-price derivation from an empty bitmap returns `NIL` and never reads level memory. Tests included in invariant suite.
- **E9 Zero/negative qty, malformed ops.** Rejected at gateway validation with reason codes; the matcher may assume validated input (assert in dev, documented precondition in release).

## Coding rules on the hot path

Allowed: PODs, spans over preallocated storage, `<bit>`, `<atomic>` with explicit orders, intrinsics listed in the blueprint, `[[likely]]/[[unlikely]]`, `std::assume_aligned`.
Forbidden: anything allocating (rule 1), `std::map/set/unordered_*`, iostreams, `std::chrono` clocks (TSC helpers only), locks of any kind, syscalls after init, `thread_local` with dynamic init, recursion.
Cold paths (init, config, tooling, tests) may use the full standard library freely.

## Benchmark protocol

Numbers are only comparable when produced by `tools/perfrun.sh`, which verifies: pinning per the blueprint topology, `constant_tsc`+`nonstop_tsc` present, governor `performance`, hugepages mounted, `mlockall` succeeded, and prints the environment fingerprint into the results file. Record p50/p90/p99/p99.9/max in ns and cycles, plus Mops/sec, per op class (`add_passive`, `cancel`, `cross_1lvl`, `sweep_3lvl`, `e2e`), for the standard mixes (add-heavy 55/35/10, cancel-heavy 30/60/10, cross-heavy 40/30/30). Coordinated-omission-corrected numbers are the headline; raw numbers are reported alongside.

## Milestones (build in order; each DoD gates the next)

- **M1 Core types + pool.** `types.hpp`, `fixed.hpp`, `pool.hpp` with generation tags; static_asserts; allocation trap wired. DoD: unit tests green in all presets; slot-recycling and generation tests pass.
- **M2 Book + matching, single-threaded.** Ladder, bitmap, match/rest/cancel/replace, full event emission; edge ledger E1-E6, E8-E9. DoD: invariant suite green; differential oracle 10M ops x 3 seeds exact-match; golden tapes green.
- **M3 Concurrency runtime.** SPSC rings, thread pinning, hugepage/mlock bring-up, gateway validation + client-ref map, report/journal thread; E7. DoD: TSan clean; end-to-end replay through real rings reproduces M2 tapes byte-identically.
- **M4 Bench harness + tuning.** Micro suite, replay harness with scheduled-send timestamps and HDR percentiles, `perfrun.sh`, latency gate + first baselines. DoD: gate wired into CI; a tuning log documents at least one `perf stat`/`perf c2c` pass with before/after numbers.
- **M5 Market data publisher.** Delta consumption, shadow ladder, conflation, NT-store snapshot serialization, optional ToB seqlock behind a flag. DoD: shadow book equals matcher book after every golden tape; snapshot fuzz (drop/replay deltas) recovers via sequence detection.

## Working agreements

- Commit per coherent unit with tests in the same commit. Never commit with red `ctest`, a tripped allocation trap, or an unexplained latency-gate failure.
- When you change anything `BLUEPRINT.md` specifies (a size, an ordering, a policy), write a short `docs/decisions/NNN.md` entry: what changed, the mechanical rationale, and the measurement that justified it. "It benchmarked faster" requires the numbers.
- Prefer boring code. The performance lives in the layout and the design; the C++ itself should read plainly.
