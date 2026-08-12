# 001: M3's TSan gate and Linux-specific runtime paths are unverified in this environment

**Status:** open, pending a Linux/WSL environment.

## What this is about

CLAUDE.md's M3 DoD requires "TSan clean" and BLUEPRINT.md 2.1/3.4 specify Linux-only
mechanisms for the runtime layer: `pthread_setaffinity_np` for core pinning,
`mlockall(MCL_CURRENT | MCL_FUTURE)`, and `madvise(MADV_HUGEPAGE)` / `MAP_HUGETLB`
for hugepage bring-up. None of this was changed, weakened, or reinterpreted --
`runtime/platform.cpp` implements the exact Linux calls BLUEPRINT.md specifies,
behind `#ifdef __linux__`. What's true is narrower and more mundane: **this
development machine cannot run that code path or TSan at all**, because WSL is
unavailable (BIOS virtualization disabled, not a project/code issue) and this
session's toolchain is MinGW-w64/GCC on native Windows, which has no TSan support
whatsoever.

## What was actually done

- `runtime/platform.hpp`/`.cpp`: the Linux implementation is written and matches
  BLUEPRINT.md exactly (`pthread_setaffinity_np`, `mlockall`, `madvise`). It has
  **not been compiled or run** in this session -- MinGW never takes that branch.
- A `_WIN32` branch was added alongside it (`SetThreadAffinityMask`, `VirtualLock`,
  a `GetLargePageMinimum()`-based availability check) purely so the runtime layer
  is buildable and its logic testable on this machine. It is explicitly documented
  in the header as a local-dev accommodation, not an equivalent guarantee --
  Windows has no analog to `MCL_FUTURE` at all, and large pages there require a
  privilege (`SeLockMemoryPrivilege`) this library does not attempt to acquire.
- TSan was not run. There is no suppression, no "close enough" substitute, and no
  claim anywhere in code or tests that concurrency has been verified via TSan.
- What **was** verified on this machine: real cross-thread correctness via
  `tests/runtime_test.cpp` -- genuine `std::thread` producers/consumers over the
  actual `SpscRing` implementation, multi-gateway concurrent submission, and all
  13 M2 golden tapes reproduced byte-identically through the full gateway ->
  ingress ring -> matcher thread -> egress ring -> journal thread pipeline. This
  exercises the same acquire/release code paths TSan would instrument; it just
  doesn't mechanically prove their absence of data races the way TSan does.

## Why this wasn't blocked on / worked around

Per CLAUDE.md's own precedent for the latency gate ("Never run the gate on
shared/virtualized runners; if none is available, the gate is skipped loudly, not
silently"), the same principle was applied here: don't fake a TSan-clean claim,
don't quietly narrow BLUEPRINT.md's specified Linux mechanism to match whatever
Windows happens to offer, and don't block all of M3 on an environment fix outside
this session's control. The user was asked explicitly and chose to proceed on
Windows with gaps flagged loudly (this document, plus inline comments at each
`#ifdef __linux__` / `#ifdef _WIN32` split) rather than block or silently
downscope.

## What would close this gap

Run the existing `tsan` CMake preset (already defined in `CMakePresets.json`,
unused this session) and `ctest --preset tsan` against `tests/runtime_test.cpp`
once WSL or another Linux environment is available. No code changes are expected
to be needed for the Linux path itself -- it was written and reasoned through
carefully, just never compiled here -- but treat that as unproven until it
actually runs.
