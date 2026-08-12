#include "ladder.hpp"

#include <gtest/gtest.h>

#include "hot_path_guard.hpp"

namespace {

using namespace ome;
using ome::testing::ScopedHotPathGuard;

TEST(Ladder, EmptyBitmapReturnsNilForBothSides) {
    BookSide side;
    ScopedHotPathGuard guard;

    EXPECT_EQ(bm_next_ask(side), NIL);
    EXPECT_EQ(bm_next_bid(side), NIL);
    EXPECT_EQ(side.best, NIL);
}

TEST(Ladder, SetThenNextAskReturnsLowestIndex) {
    BookSide side;
    ScopedHotPathGuard guard;

    bm_set(side, 500);
    bm_set(side, 10);
    bm_set(side, 65535);
    EXPECT_EQ(bm_next_ask(side), 10u);
}

TEST(Ladder, SetThenNextBidReturnsHighestIndex) {
    BookSide side;
    ScopedHotPathGuard guard;

    bm_set(side, 500);
    bm_set(side, 10);
    bm_set(side, 65535);
    EXPECT_EQ(bm_next_bid(side), 65535u);
}

TEST(Ladder, ClearRemovesBitAndCascadesToEmpty) {
    BookSide side;
    ScopedHotPathGuard guard;

    bm_set(side, 42);
    ASSERT_EQ(bm_next_ask(side), 42u);
    bm_clear(side, 42);
    EXPECT_EQ(bm_next_ask(side), NIL);
    EXPECT_EQ(bm_next_bid(side), NIL);
}

TEST(Ladder, ClearOneOfMultipleInSameWordLeavesOtherSet) {
    BookSide side;
    ScopedHotPathGuard guard;

    bm_set(side, 100);
    bm_set(side, 101);  // same l2 word (100/64 == 101/64)
    bm_clear(side, 100);
    EXPECT_EQ(bm_next_ask(side), 101u);
    bm_clear(side, 101);
    EXPECT_EQ(bm_next_ask(side), NIL);
}

TEST(Ladder, CascadesAcrossL1WordBoundary) {
    BookSide side;
    ScopedHotPathGuard guard;

    // idx 0 and idx 4096 land in different l1 words (4096 / 64 / 64 == 1,
    // vs 0 / 64 / 64 == 0), exercising the l0 cascade in both directions.
    bm_set(side, 0);
    bm_set(side, 4096);
    EXPECT_EQ(bm_next_ask(side), 0u);
    EXPECT_EQ(bm_next_bid(side), 4096u);

    bm_clear(side, 0);
    EXPECT_EQ(bm_next_ask(side), 4096u);
    bm_clear(side, 4096);
    EXPECT_EQ(bm_next_ask(side), NIL);
    EXPECT_EQ(bm_next_bid(side), NIL);
}

TEST(Ladder, BandBoundaryIndicesRoundTrip) {
    BookSide side;
    ScopedHotPathGuard guard;

    bm_set(side, 0);
    bm_set(side, BAND_TICKS - 1);
    EXPECT_EQ(bm_next_ask(side), 0u);
    EXPECT_EQ(bm_next_bid(side), BAND_TICKS - 1);
}

TEST(Ladder, BmNextDispatchesOnSide) {
    BookSide side;
    ScopedHotPathGuard guard;

    bm_set(side, 10);
    bm_set(side, 20);
    EXPECT_EQ(bm_next(side, Side::Ask), 10u);
    EXPECT_EQ(bm_next(side, Side::Bid), 20u);
}

TEST(Ladder, PriceBetterAskPrefersLowerBidPrefersHigher) {
    EXPECT_TRUE(price_better(Side::Ask, 5, 10));
    EXPECT_FALSE(price_better(Side::Ask, 10, 5));
    EXPECT_TRUE(price_better(Side::Bid, 10, 5));
    EXPECT_FALSE(price_better(Side::Bid, 5, 10));
}

TEST(Ladder, LevelIndexAndPriceAreInverses) {
    BookSide side;
    side.band_base = 1000;

    EXPECT_EQ(level_index(side, 1050), 50u);
    EXPECT_EQ(level_price(side, 50), 1050);
    EXPECT_EQ(level_price(side, level_index(side, 1234)), 1234);
}

}  // namespace
