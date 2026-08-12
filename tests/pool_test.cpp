#include "pool.hpp"

#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "hot_path_guard.hpp"

namespace {

using ome::NIL;
using ome::OrderPool;
using ome::testing::ScopedHotPathGuard;

// M1 DoD: "slot-recycling and generation tests pass." Construction (the only
// allocation OrderPool ever does) happens before any guard below is armed.

TEST(OrderPool, AllocReturnsSequentialSlotsThenExhausts) {
    OrderPool pool(16);
    ScopedHotPathGuard guard;

    for (std::uint32_t s = 0; s < 16; ++s) {
        EXPECT_EQ(pool.alloc(), s);
    }
    EXPECT_EQ(pool.alloc(), NIL);  // exhaustion is a business reject, not a crash
    EXPECT_EQ(pool.alloc(), NIL);  // repeat calls stay NIL, no state corruption
}

TEST(OrderPool, FreshSlotIsLiveWithGenerationZero) {
    OrderPool pool(4);
    ScopedHotPathGuard guard;

    const std::uint32_t s = pool.alloc();
    const std::uint64_t id = pool.at(s).id;
    EXPECT_EQ(id, static_cast<std::uint64_t>(s));  // generation 0
    EXPECT_TRUE(pool.is_live(id));
}

TEST(OrderPool, FreeBumpsGenerationAndKillsStaleId) {
    OrderPool pool(4);
    ScopedHotPathGuard guard;

    const std::uint32_t s = pool.alloc();
    const std::uint64_t old_id = pool.at(s).id;
    ASSERT_TRUE(pool.is_live(old_id));

    pool.free(s);
    EXPECT_FALSE(pool.is_live(old_id));
}

TEST(OrderPool, FreedSlotIsRecycledLifoWithNewGeneration) {
    OrderPool pool(4);
    ScopedHotPathGuard guard;

    const std::uint32_t s0 = pool.alloc();
    const std::uint32_t s1 = pool.alloc();
    const std::uint64_t s1_id = pool.at(s1).id;
    (void)s0;

    pool.free(s1);
    const std::uint32_t recycled = pool.alloc();  // LIFO: freed slot comes back first
    EXPECT_EQ(recycled, s1);

    const std::uint64_t new_id = pool.at(recycled).id;
    EXPECT_NE(new_id, s1_id);                                 // generation changed
    EXPECT_EQ(static_cast<std::uint32_t>(new_id), s1);         // same slot
    EXPECT_EQ(new_id, s1_id + (std::uint64_t{1} << 32));       // exactly one generation bump
}

TEST(OrderPool, CancelAfterCancelIsNoop) {
    // E5: cancel-after-cancel must be a no-op on book state, never a
    // double-free or a crash.
    OrderPool pool(4);
    ScopedHotPathGuard guard;

    const std::uint32_t s = pool.alloc();
    const std::uint64_t id = pool.at(s).id;
    pool.free(s);
    EXPECT_FALSE(pool.is_live(id));
    EXPECT_FALSE(pool.is_live(id));  // asking twice must not resurrect it
}

TEST(OrderPool, CancelTargetingRecycledSlotFailsAgainstOldId) {
    // E5: "cancel targeting a recycled slot (force reuse in the fixture)".
    OrderPool pool(2);
    ScopedHotPathGuard guard;

    const std::uint32_t s = pool.alloc();
    const std::uint64_t id_gen0 = pool.at(s).id;
    pool.free(s);

    const std::uint32_t recycled = pool.alloc();  // slot reused for a new order
    ASSERT_EQ(recycled, s);
    const std::uint64_t id_gen1 = pool.at(recycled).id;

    EXPECT_TRUE(pool.is_live(id_gen1));    // the new occupant is live
    EXPECT_FALSE(pool.is_live(id_gen0));   // the stale reference is rejected, not misrouted
}

TEST(OrderPool, IsLiveRejectsOutOfRangeSlotWithoutReadingOob) {
    OrderPool pool(4);
    ScopedHotPathGuard guard;

    const std::uint64_t bogus_id = 1000;  // slot 1000 >= capacity 4
    EXPECT_FALSE(pool.is_live(bogus_id));
}

TEST(OrderPool, ExhaustionThenFreeReclaimsCapacity) {
    // E7: "Pool exhausted: New rejects CAPACITY; cancels must still succeed
    // (they only free)." Fixture uses a tiny 16-slot pool per the ledger.
    OrderPool pool(16);
    std::vector<std::uint32_t> slots;
    slots.reserve(16);
    ScopedHotPathGuard guard;

    for (int i = 0; i < 16; ++i) slots.push_back(pool.alloc());
    ASSERT_EQ(pool.alloc(), NIL);

    pool.free(slots[5]);
    EXPECT_NE(pool.alloc(), NIL);  // capacity reclaimed by the free
    EXPECT_EQ(pool.alloc(), NIL);  // and re-exhausted
}

TEST(OrderPool, AtReturnsMutableReferenceToTheSameSlot) {
    OrderPool pool(4);
    ScopedHotPathGuard guard;

    const std::uint32_t s = pool.alloc();
    pool.at(s).price = 4242;
    pool.at(s).qty_open = 9;
    EXPECT_EQ(pool.at(s).price, 4242);
    EXPECT_EQ(pool.at(s).qty_open, 9);
}

TEST(OrderPool, CapacityReportsConstructedSize) {
    OrderPool pool(16);
    EXPECT_EQ(pool.capacity(), 16u);
}

}  // namespace
