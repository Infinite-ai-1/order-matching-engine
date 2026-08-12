// Light sanity checks for runtime/platform.hpp. Deliberately not
// asserting hard success/failure for most of these: real behavior is
// environment-dependent (privileges, core count, OS), which is exactly
// why CLAUDE.md's own precedent is to flag what can't be verified rather
// than fake it -- see project memory on the Linux mlockall/hugepage/
// affinity paths being unverified in this Windows session. What IS
// checked is the documented, platform-independent contract: invalid
// input returns false rather than crashing, and pinning to core 0 (which
// essentially always exists) succeeds on whichever platform this runs on.

#include "platform.hpp"

#include <thread>

#include <gtest/gtest.h>

#include "hot_path_guard.hpp"

namespace {

using ome::testing::ScopedHotPathGuard;

TEST(Platform, PinCurrentThreadRejectsNegativeCore) {
    ScopedHotPathGuard guard;
    EXPECT_FALSE(ome::runtime::pin_current_thread(-1));
}

TEST(Platform, PinCurrentThreadToCoreZeroSucceeds) {
    // Run on a throwaway thread: pinning the test process's own main
    // thread could interact oddly with the test runner's own affinity.
    std::thread t([] { EXPECT_TRUE(ome::runtime::pin_current_thread(0)); });
    t.join();
}

TEST(Platform, LockMemoryRegionRejectsNullOrZeroLength) {
    ScopedHotPathGuard guard;
    int x = 0;
    EXPECT_FALSE(ome::runtime::lock_memory_region(nullptr, 64));
    EXPECT_FALSE(ome::runtime::lock_memory_region(&x, 0));
}

TEST(Platform, AdviseHugepageRejectsNullOrZeroLength) {
    ScopedHotPathGuard guard;
    int x = 0;
    EXPECT_FALSE(ome::runtime::advise_hugepage(nullptr, 64));
    EXPECT_FALSE(ome::runtime::advise_hugepage(&x, 0));
}

}  // namespace
