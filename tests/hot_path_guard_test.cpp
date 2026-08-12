#include "hot_path_guard.hpp"

#include <cstdlib>
#include <vector>

#include <gtest/gtest.h>

namespace {

using ome::testing::HotPathGuard;
using ome::testing::ScopedHotPathGuard;

TEST(HotPathGuard, StartsDisarmed) { EXPECT_FALSE(HotPathGuard::is_armed()); }

TEST(HotPathGuard, ArmDisarmTogglesState) {
    HotPathGuard::arm();
    EXPECT_TRUE(HotPathGuard::is_armed());
    HotPathGuard::disarm();
    EXPECT_FALSE(HotPathGuard::is_armed());
}

TEST(HotPathGuard, ScopedGuardArmsAndRestoresOnExit) {
    EXPECT_FALSE(HotPathGuard::is_armed());
    {
        ScopedHotPathGuard guard;
        EXPECT_TRUE(HotPathGuard::is_armed());
    }
    EXPECT_FALSE(HotPathGuard::is_armed());
}

TEST(HotPathGuard, AllocationSucceedsWhileDisarmed) {
    ASSERT_FALSE(HotPathGuard::is_armed());
    int* p = new int(5);
    EXPECT_EQ(*p, 5);
    delete p;

    std::vector<int> v;
    v.reserve(64);  // forces a heap allocation past any SSO-equivalent
    EXPECT_GE(v.capacity(), 64u);
}

TEST(HotPathGuardDeathTest, PlainNewAbortsWhileArmed) {
    EXPECT_DEATH(
        {
            ScopedHotPathGuard guard;
            int* p = new int(5);
            (void)p;
        },
        "");
}

TEST(HotPathGuardDeathTest, VectorGrowthAbortsWhileArmed) {
    EXPECT_DEATH(
        {
            ScopedHotPathGuard guard;
            std::vector<int> v;
            v.reserve(64);
        },
        "");
}

TEST(HotPathGuardDeathTest, ArrayNewAbortsWhileArmed) {
    EXPECT_DEATH(
        {
            ScopedHotPathGuard guard;
            int* p = new int[16];
            (void)p;
        },
        "");
}

}  // namespace
