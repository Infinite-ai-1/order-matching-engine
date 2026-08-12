#pragma once

// Thread pinning, mlockall, hugepage bring-up (BLUEPRINT.md 2.1, 3.4).
//
// The real target is Linux, exactly as BLUEPRINT.md specifies:
// pthread_setaffinity_np against an isolated core, mlockall(MCL_CURRENT |
// MCL_FUTURE) at init, madvise(MADV_HUGEPAGE) / MAP_HUGETLB for the big
// slabs. That path lives behind __linux__ below and has NOT been exercised
// in this session -- WSL/virtualization is unavailable on this dev
// machine (BIOS setting, not a code issue). TSan is likewise unavailable
// on this toolchain and is not run here; both are flagged, not silently
// claimed, per CLAUDE.md's own precedent for a gate that can't run in a
// given environment ("skipped loudly, not silently").
//
// The _WIN32 path is a best-effort local-dev analog (SetThreadAffinityMask,
// VirtualLock, an availability check for large pages) so the runtime is
// buildable and testable here. It is not a claim of equivalent guarantees:
// Windows has no analog to MCL_FUTURE (auto-lock all future allocations
// too), and large pages there require SeLockMemoryPrivilege, which this
// library does not attempt to acquire (a one-time, typically admin-driven
// token/policy change, out of scope for a library call).
//
// This is cold-path init code (called once per thread/allocation at
// startup), not the hot path itself -- CLAUDE.md hard constraint #1 (no
// allocation) binds the gateway/matcher/publisher run loops, not their
// one-time setup.

#include <cstddef>

namespace ome::runtime {

// Pins the CALLING thread to `core`. Returns false (does not throw, does
// not abort) if `core` is negative or out of range for the current
// platform/machine -- callers treat pinning as best-effort.
bool pin_current_thread(int core) noexcept;

// Locks the ENTIRE process's current and future resident memory
// (BLUEPRINT.md 3.4). Linux only (mlockall); always returns false on
// other platforms, since there's no equivalent to lock future allocations
// too. Use lock_memory_region for a portable, per-slab fallback.
bool lock_process_memory() noexcept;

// Locks a specific already-allocated region so it can't be paged out.
// Portable (mlock on Linux, VirtualLock on Windows), but must be called
// once per region that needs it -- neither backend covers future
// allocations automatically.
bool lock_memory_region(void* addr, std::size_t len) noexcept;

// Advises the kernel to back [addr, addr+len) with huge pages where the
// platform supports an advisory call on existing memory (Linux:
// madvise(MADV_HUGEPAGE)). No-op returning false on platforms without an
// advisory mechanism (Windows large pages must be requested at allocation
// time via MEM_LARGE_PAGES, which additionally requires a privilege this
// library does not attempt to acquire -- see large_pages_available).
bool advise_hugepage(void* addr, std::size_t len) noexcept;

// True if the platform *reports* large/huge page support is configured
// (Linux: always true, subject to the running kernel's hugepage config;
// Windows: GetLargePageMinimum() > 0). This does NOT mean the calling
// process currently holds whatever privilege is needed to actually use
// them -- treat large pages as opportunistic, never required.
bool large_pages_available() noexcept;

}  // namespace ome::runtime
