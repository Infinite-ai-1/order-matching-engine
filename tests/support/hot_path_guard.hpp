#pragma once

// HotPathGuard: mechanical enforcement of CLAUDE.md hard constraint #1 --
// zero dynamic allocation on the hot path. Arming installs no new state by
// itself; it flips a flag that the global operator new/new[] overrides
// (hot_path_guard.cpp) check on every call, aborting the process if armed.
// That catches `new`, std::vector/string growth, and std::function's heap
// path -- everything engine/ is forbidden from doing once Engine::init()
// has returned. Every test and bench that exercises engine/ code must arm
// it before calling in and disarm before any test-only teardown that
// allocates (e.g. destroying a std::vector fixture).
//
// Direct calls to malloc()/free() bypass this trap; CI's heaptrack replay
// (ci/) is the belt-and-suspenders check for that gap in real runs.

namespace ome::testing {

class HotPathGuard {
public:
    static void arm() noexcept;
    static void disarm() noexcept;
    static bool is_armed() noexcept;
};

// RAII scope guard: arm on construction, disarm on destruction.
class ScopedHotPathGuard {
public:
    ScopedHotPathGuard() noexcept { HotPathGuard::arm(); }
    ~ScopedHotPathGuard() noexcept { HotPathGuard::disarm(); }

    ScopedHotPathGuard(const ScopedHotPathGuard&) = delete;
    ScopedHotPathGuard& operator=(const ScopedHotPathGuard&) = delete;
};

}  // namespace ome::testing
