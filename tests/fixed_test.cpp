#include "fixed.hpp"

#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

namespace {

TEST(Fixed, NotionalMultiplies) {
    EXPECT_EQ(ome::fixed::notional(100, 10), 1000);
    EXPECT_EQ(ome::fixed::notional(-5, 3), -15);
    EXPECT_EQ(ome::fixed::notional(0, 12345), 0);
}

TEST(Fixed, AddSubQty) {
    EXPECT_EQ(ome::fixed::add_qty(10, 5), 15);
    EXPECT_EQ(ome::fixed::sub_qty(10, 5), 5);
    EXPECT_EQ(ome::fixed::add_qty(-10, 3), -7);
}

TEST(Fixed, TickAligned) {
    EXPECT_TRUE(ome::fixed::tick_aligned(100, 0, 5));
    EXPECT_FALSE(ome::fixed::tick_aligned(102, 0, 5));
    EXPECT_TRUE(ome::fixed::tick_aligned(105, 100, 5));
    EXPECT_FALSE(ome::fixed::tick_aligned(103, 100, 5));
    EXPECT_FALSE(ome::fixed::tick_aligned(100, 0, 0));  // tick_size must be positive
}

TEST(Fixed, InBand) {
    constexpr std::int64_t base = 1000;
    constexpr std::int64_t ticks = 64;
    EXPECT_TRUE(ome::fixed::in_band(base, base, ticks));                // lower bound inclusive
    EXPECT_TRUE(ome::fixed::in_band(base + ticks - 1, base, ticks));    // upper bound inclusive
    EXPECT_FALSE(ome::fixed::in_band(base + ticks, base, ticks));       // upper bound exclusive
    EXPECT_FALSE(ome::fixed::in_band(base - 1, base, ticks));           // below band
}

#ifndef NDEBUG
// Overflow guards only fire when asserts are compiled in (dev/asan/tsan
// presets). Release defines NDEBUG and trusts the validated-input
// precondition per CLAUDE.md hard constraint #3.
TEST(FixedDeathTest, NotionalOverflowAborts) {
    EXPECT_DEATH(
        { ome::fixed::notional(std::numeric_limits<std::int64_t>::max(), 2); },
        "");
}

TEST(FixedDeathTest, AddQtyOverflowAborts) {
    EXPECT_DEATH(
        { ome::fixed::add_qty(std::numeric_limits<std::int64_t>::max(), 1); },
        "");
}

TEST(FixedDeathTest, SubQtyUnderflowAborts) {
    EXPECT_DEATH(
        { ome::fixed::sub_qty(std::numeric_limits<std::int64_t>::min(), 1); },
        "");
}
#endif

}  // namespace
