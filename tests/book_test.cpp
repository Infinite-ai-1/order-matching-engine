#include "book.hpp"

#include <array>
#include <cstddef>
#include <memory>
#include <optional>

#include <gtest/gtest.h>

#include "hot_path_guard.hpp"

namespace {

using namespace ome;
using ome::testing::ScopedHotPathGuard;

// Fixed-capacity, allocation-free drain result: tests call drain() while
// ScopedHotPathGuard is still armed (to check events between successive
// on_msg calls in the same guarded flow), so this must never allocate --
// a std::vector here would itself trip the trap it's meant to help verify.
struct Drained {
    std::array<EngineEvent, 256> ev{};
    std::size_t count = 0;

    const EngineEvent& operator[](std::size_t i) const { return ev[i]; }
    std::size_t size() const { return count; }
    const EngineEvent* begin() const { return ev.data(); }
    const EngineEvent* end() const { return ev.data() + count; }
};

InboundMsg new_msg(std::uint64_t client_ref, Side side, OrdType type, Ticks price, Lots qty,
                    std::uint32_t account) {
    InboundMsg m{};
    m.client_ref = client_ref;
    m.target_id = 0;
    m.price = price;
    m.qty = qty;
    m.ts_ingress = 0;
    m.account = account;
    m.op = Op::New;
    m.side = side;
    m.type = type;
    m.flags = 0;
    return m;
}

InboundMsg cancel_msg(std::uint64_t client_ref, std::uint64_t target_id, std::uint32_t account,
                       Side side) {
    InboundMsg m{};
    m.client_ref = client_ref;
    m.target_id = target_id;
    m.account = account;
    m.op = Op::Cancel;
    m.side = side;
    return m;
}

InboundMsg replace_msg(std::uint64_t client_ref, std::uint64_t target_id, Ticks price, Lots qty,
                        std::uint32_t account, Side side) {
    InboundMsg m{};
    m.client_ref = client_ref;
    m.target_id = target_id;
    m.price = price;
    m.qty = qty;
    m.account = account;
    m.op = Op::Replace;
    m.side = side;
    return m;
}

// EventRing is ~4 MiB (65536 * 64B): always heap-allocate it, never a stack
// local -- default thread stacks (1 MiB on Windows) can't hold it.
class OrderBookTest : public ::testing::Test {
protected:
    void SetUp() override {
        events_ = std::make_unique<EventRing>();
        book_ = std::make_unique<OrderBook>(64, *events_);
    }

    Drained drain() {
        Drained out;
        while (out.count < out.ev.size() && events_->try_pop(out.ev[out.count])) ++out.count;
        return out;
    }

    std::unique_ptr<EventRing> events_;
    std::unique_ptr<OrderBook> book_;
};

TEST_F(OrderBookTest, PassiveAddRestsAndEmitsAck) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Bid, OrdType::Limit, 100, 10, 1));

    auto evs = drain();
    ASSERT_EQ(evs.size(), 1u);
    EXPECT_EQ(evs[0].kind, Ev::Ack);
    EXPECT_EQ(evs[0].price, 100);
    EXPECT_EQ(evs[0].qty, 10);
    EXPECT_EQ(evs[0].id_b, 1u);  // client_ref echo

    ASSERT_TRUE(book_->best_price(Side::Bid).has_value());
    EXPECT_EQ(*book_->best_price(Side::Bid), 100);
    EXPECT_FALSE(book_->best_price(Side::Ask).has_value());

    const PriceLevel& lvl = book_->level_at(Side::Bid, 100);
    EXPECT_EQ(lvl.count, 1u);
    EXPECT_EQ(lvl.total_qty, 10);
}

// E1: partial fill decrements qty_open in place, keeps time priority for the
// remainder; a full drain unlinks/frees the slot and emits nothing beyond
// the Trade itself.
TEST_F(OrderBookTest, E1_PartialFillKeepsTimePriorityThenFullDrainUnlinks) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 5, /*account=*/1));  // maker A
    book_->on_msg(new_msg(2, Side::Ask, OrdType::Limit, 100, 5, /*account=*/2));  // maker B
    const auto acks = drain();
    ASSERT_EQ(acks.size(), 2u);
    const std::uint64_t a_id = acks[0].id_a;
    const std::uint64_t b_id = acks[1].id_a;

    // Taker crosses for 3: only A (head of FIFO) should fill.
    book_->on_msg(new_msg(3, Side::Bid, OrdType::Limit, 100, 3, /*account=*/9));
    auto evs = drain();
    ASSERT_EQ(evs.size(), 2u);  // Trade + Ack (fully filled taker, nothing rests)
    EXPECT_EQ(evs[0].kind, Ev::Trade);
    EXPECT_EQ(evs[0].id_b, a_id);
    EXPECT_EQ(evs[0].price, 100);
    EXPECT_EQ(evs[0].qty, 3);

    ASSERT_NE(book_->find(a_id), nullptr);
    EXPECT_EQ(book_->find(a_id)->qty_open, 2);  // partial: 5 - 3, still live
    EXPECT_TRUE(book_->is_live(b_id));
    EXPECT_EQ(book_->find(b_id)->qty_open, 5);  // untouched

    // Second taker for 10: A drains fully (2) first (time priority), then B (5).
    book_->on_msg(new_msg(4, Side::Bid, OrdType::Limit, 100, 10, /*account=*/9));
    evs = drain();
    ASSERT_EQ(evs.size(), 3u);  // Trade(A), Trade(B), Ack(taker rests remainder=3)
    EXPECT_EQ(evs[0].kind, Ev::Trade);
    EXPECT_EQ(evs[0].id_b, a_id);
    EXPECT_EQ(evs[0].qty, 2);
    EXPECT_EQ(evs[1].kind, Ev::Trade);
    EXPECT_EQ(evs[1].id_b, b_id);
    EXPECT_EQ(evs[1].qty, 5);
    EXPECT_EQ(evs[2].kind, Ev::Ack);
    EXPECT_EQ(evs[2].qty, 10);  // acked qty is the original request total

    EXPECT_FALSE(book_->is_live(a_id));  // fully drained: unlinked and freed
    EXPECT_FALSE(book_->is_live(b_id));
    EXPECT_FALSE(book_->best_price(Side::Ask).has_value());  // level and side now empty
}

// E2: multi-level sweep, FIFO within each level, limit residual rests.
TEST_F(OrderBookTest, E2_SweepThreeLevelsThenRestsResidual) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 5, 1));
    book_->on_msg(new_msg(2, Side::Ask, OrdType::Limit, 101, 5, 1));
    book_->on_msg(new_msg(3, Side::Ask, OrdType::Limit, 102, 5, 1));
    drain();

    // Total liquidity across all 3 levels is 15; asking for 17 forces a full
    // sweep (exercising the bitmap correctly skipping 100 then 101 via
    // bm_next_ask after each level drains) with a residual left to rest.
    book_->on_msg(new_msg(4, Side::Bid, OrdType::Limit, 102, 17, 9));
    auto evs = drain();
    ASSERT_EQ(evs.size(), 4u);  // 3 trades + ack (residual rests)
    EXPECT_EQ(evs[0].price, 100);
    EXPECT_EQ(evs[0].qty, 5);
    EXPECT_EQ(evs[1].price, 101);
    EXPECT_EQ(evs[1].qty, 5);
    EXPECT_EQ(evs[2].price, 102);
    EXPECT_EQ(evs[2].qty, 5);
    EXPECT_EQ(evs[3].kind, Ev::Ack);

    EXPECT_FALSE(book_->best_price(Side::Ask).has_value());  // fully swept, all 3 levels drained

    ASSERT_TRUE(book_->best_price(Side::Bid).has_value());
    EXPECT_EQ(*book_->best_price(Side::Bid), 102);
    EXPECT_EQ(book_->level_at(Side::Bid, 102).total_qty, 2);  // residual: 17 - 15
}

// E2/E8: a market order against an empty (or exhausted) opposite side
// expires in full, never rests.
TEST_F(OrderBookTest, E2_MarketOrderPartialFillThenExpiresResidual) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 5, 1));
    drain();

    book_->on_msg(new_msg(2, Side::Bid, OrdType::Market, 0, 8, 9));
    auto evs = drain();
    ASSERT_EQ(evs.size(), 3u);
    EXPECT_EQ(evs[0].kind, Ev::Trade);
    EXPECT_EQ(evs[0].qty, 5);
    EXPECT_EQ(evs[1].kind, Ev::Expired);
    EXPECT_EQ(evs[1].qty, 3);
    EXPECT_EQ(evs[2].kind, Ev::Ack);

    EXPECT_FALSE(book_->is_live(evs[2].id_a));  // never rested
    EXPECT_FALSE(book_->best_price(Side::Ask).has_value());
}

// E3 CN (default): cancel the incoming remainder in full; maker untouched;
// no Trade is ever printed.
TEST_F(OrderBookTest, E3_SelfTradeCancelNewestIsDefault) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 5, /*account=*/7));  // maker
    const auto acks = drain();
    const std::uint64_t mk_id = acks[0].id_a;

    book_->on_msg(new_msg(2, Side::Bid, OrdType::Limit, 100, 8, /*account=*/7));  // same account
    auto evs = drain();
    for (const auto& e : evs) EXPECT_NE(e.kind, Ev::Trade);
    ASSERT_EQ(evs.size(), 2u);  // CancelOk(taker) + Ack
    EXPECT_EQ(evs[0].kind, Ev::CancelOk);
    EXPECT_EQ(evs[0].reason, static_cast<std::uint8_t>(Reason::StpCancelNewest));
    EXPECT_EQ(evs[0].qty, 8);

    EXPECT_TRUE(book_->is_live(mk_id));
    EXPECT_EQ(book_->find(mk_id)->qty_open, 5);  // maker fully untouched
    EXPECT_FALSE(book_->is_live(evs[1].id_a));   // taker never rests under CN
}

// E3 CO: cancel the resting maker, continue matching against the next one.
TEST_F(OrderBookTest, E3_SelfTradeCancelOldestContinuesMatching) {
    ScopedHotPathGuard guard;
    book_->set_stp_policy(5, StpPolicy::CancelOldest);

    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 5, /*account=*/5));  // conflicting maker
    book_->on_msg(new_msg(2, Side::Ask, OrdType::Limit, 100, 5, /*account=*/6));  // clean maker
    const auto acks = drain();
    const std::uint64_t mk1_id = acks[0].id_a;
    const std::uint64_t mk2_id = acks[1].id_a;

    book_->on_msg(new_msg(3, Side::Bid, OrdType::Limit, 100, 8, /*account=*/5));
    auto evs = drain();
    ASSERT_EQ(evs.size(), 3u);  // CancelOk(mk1), Trade(mk2), Ack
    EXPECT_EQ(evs[0].kind, Ev::CancelOk);
    EXPECT_EQ(evs[0].reason, static_cast<std::uint8_t>(Reason::StpCancelOldest));
    EXPECT_EQ(evs[0].id_a, mk1_id);
    EXPECT_EQ(evs[1].kind, Ev::Trade);
    EXPECT_EQ(evs[1].id_b, mk2_id);
    EXPECT_EQ(evs[1].qty, 5);
    EXPECT_EQ(evs[2].kind, Ev::Ack);

    EXPECT_FALSE(book_->is_live(mk1_id));
    EXPECT_FALSE(book_->is_live(mk2_id));  // fully filled by the taker's 8
    ASSERT_TRUE(book_->is_live(evs[2].id_a));
    EXPECT_EQ(book_->find(evs[2].id_a)->qty_open, 3);  // 8 - 5 rests
}

// E3 CB: cancel both sides; no Trade.
TEST_F(OrderBookTest, E3_SelfTradeCancelBoth) {
    ScopedHotPathGuard guard;
    book_->set_stp_policy(3, StpPolicy::CancelBoth);

    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 5, 3));
    const auto acks = drain();
    const std::uint64_t mk_id = acks[0].id_a;

    book_->on_msg(new_msg(2, Side::Bid, OrdType::Limit, 100, 8, 3));
    auto evs = drain();
    for (const auto& e : evs) EXPECT_NE(e.kind, Ev::Trade);
    ASSERT_EQ(evs.size(), 3u);  // CancelOk(maker), CancelOk(taker), Ack
    EXPECT_EQ(evs[0].kind, Ev::CancelOk);
    EXPECT_EQ(evs[0].reason, static_cast<std::uint8_t>(Reason::StpCancelBoth));
    EXPECT_EQ(evs[1].kind, Ev::CancelOk);
    EXPECT_EQ(evs[1].reason, static_cast<std::uint8_t>(Reason::StpCancelBoth));

    EXPECT_FALSE(book_->is_live(mk_id));
    EXPECT_FALSE(book_->is_live(evs[2].id_a));
    EXPECT_FALSE(book_->best_price(Side::Ask).has_value());
}

// E3 DC, maker larger: maker decremented by the taker's qty; taker (smaller)
// fully canceled.
TEST_F(OrderBookTest, E3_SelfTradeDecrementAndCancelMakerLarger) {
    ScopedHotPathGuard guard;
    book_->set_stp_policy(4, StpPolicy::DecrementAndCancel);

    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 10, 4));
    const auto acks = drain();
    const std::uint64_t mk_id = acks[0].id_a;

    book_->on_msg(new_msg(2, Side::Bid, OrdType::Limit, 100, 4, 4));
    auto evs = drain();
    for (const auto& e : evs) EXPECT_NE(e.kind, Ev::Trade);
    ASSERT_EQ(evs.size(), 2u);  // CancelOk(taker) + Ack
    EXPECT_EQ(evs[0].reason, static_cast<std::uint8_t>(Reason::StpDecrementCancel));
    EXPECT_EQ(evs[0].qty, 4);

    ASSERT_TRUE(book_->is_live(mk_id));
    EXPECT_EQ(book_->find(mk_id)->qty_open, 6);  // 10 - 4, decremented in place
    EXPECT_EQ(book_->level_at(Side::Ask, 100).total_qty, 6);
    EXPECT_FALSE(book_->is_live(evs[1].id_a));  // taker (smaller) fully canceled
}

// E3 DC, taker larger: maker (smaller) fully canceled; taker's remainder
// decremented and keeps trying to match (rests here, nothing else to match).
TEST_F(OrderBookTest, E3_SelfTradeDecrementAndCancelTakerLarger) {
    ScopedHotPathGuard guard;
    book_->set_stp_policy(2, StpPolicy::DecrementAndCancel);

    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 4, 2));
    const auto acks = drain();
    const std::uint64_t mk_id = acks[0].id_a;

    book_->on_msg(new_msg(2, Side::Bid, OrdType::Limit, 100, 10, 2));
    auto evs = drain();
    for (const auto& e : evs) EXPECT_NE(e.kind, Ev::Trade);
    ASSERT_EQ(evs.size(), 2u);  // CancelOk(maker) + Ack(taker rests)
    EXPECT_EQ(evs[0].qty, 4);

    EXPECT_FALSE(book_->is_live(mk_id));
    ASSERT_TRUE(book_->is_live(evs[1].id_a));
    EXPECT_EQ(book_->find(evs[1].id_a)->qty_open, 6);  // 10 - 4 rests
}

// E3 DC, equal: both fully canceled.
TEST_F(OrderBookTest, E3_SelfTradeDecrementAndCancelEqual) {
    ScopedHotPathGuard guard;
    book_->set_stp_policy(1, StpPolicy::DecrementAndCancel);

    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 5, 1));
    const auto acks = drain();
    const std::uint64_t mk_id = acks[0].id_a;

    book_->on_msg(new_msg(2, Side::Bid, OrdType::Limit, 100, 5, 1));
    auto evs = drain();
    for (const auto& e : evs) EXPECT_NE(e.kind, Ev::Trade);

    EXPECT_FALSE(book_->is_live(mk_id));
    EXPECT_FALSE(book_->best_price(Side::Ask).has_value());
}

// E4: price validation at New.
TEST_F(OrderBookTest, E4_OutOfBandPriceRejected) {
    ScopedHotPathGuard guard;
    const Ticks out_of_band = book_->band_base() + static_cast<Ticks>(OrderBook::band_ticks());
    book_->on_msg(new_msg(1, Side::Bid, OrdType::Limit, out_of_band, 10, 1));

    auto evs = drain();
    ASSERT_EQ(evs.size(), 1u);
    EXPECT_EQ(evs[0].kind, Ev::Reject);
    EXPECT_EQ(evs[0].reason, static_cast<std::uint8_t>(Reason::OutOfBand));
    EXPECT_FALSE(book_->best_price(Side::Bid).has_value());
}

TEST(OrderBookTickSize, E4_MisalignedPriceRejected) {
    auto events = std::make_unique<EventRing>();
    OrderBook book(64, *events, /*band_base=*/0, /*tick_size=*/5);
    ScopedHotPathGuard guard;

    book.on_msg(new_msg(1, Side::Bid, OrdType::Limit, 102, 10, 1));  // not a multiple of 5

    EngineEvent ev;
    ASSERT_TRUE(events->try_pop(ev));
    EXPECT_EQ(ev.kind, Ev::Reject);
    EXPECT_EQ(ev.reason, static_cast<std::uint8_t>(Reason::NotTickAligned));
}

// E5: stale/unknown ids reject as a no-op; recycled slots aren't misrouted.
TEST_F(OrderBookTest, E5_CancelAfterFillIsRejectedNoop) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 5, 1));
    const auto acks = drain();
    const std::uint64_t mk_id = acks[0].id_a;

    book_->on_msg(new_msg(2, Side::Bid, OrdType::Limit, 100, 5, 9));  // fully fills the maker
    drain();
    ASSERT_FALSE(book_->is_live(mk_id));

    book_->on_msg(cancel_msg(3, mk_id, 1, Side::Ask));
    auto evs = drain();
    ASSERT_EQ(evs.size(), 1u);
    EXPECT_EQ(evs[0].kind, Ev::Reject);
    EXPECT_EQ(evs[0].reason, static_cast<std::uint8_t>(Reason::UnknownOrder));
}

TEST_F(OrderBookTest, E5_CancelAfterCancelIsRejectedNoop) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Bid, OrdType::Limit, 100, 5, 1));
    const std::uint64_t id = drain()[0].id_a;

    book_->on_msg(cancel_msg(2, id, 1, Side::Bid));
    ASSERT_EQ(drain()[0].kind, Ev::CancelOk);

    book_->on_msg(cancel_msg(3, id, 1, Side::Bid));
    auto evs = drain();
    ASSERT_EQ(evs.size(), 1u);
    EXPECT_EQ(evs[0].kind, Ev::Reject);
    EXPECT_EQ(evs[0].reason, static_cast<std::uint8_t>(Reason::UnknownOrder));
}

TEST_F(OrderBookTest, E5_CancelTargetingRecycledSlotFailsAgainstOldId) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Bid, OrdType::Limit, 100, 5, 1));
    const std::uint64_t old_id = drain()[0].id_a;

    book_->on_msg(cancel_msg(2, old_id, 1, Side::Bid));
    drain();

    book_->on_msg(new_msg(3, Side::Bid, OrdType::Limit, 101, 7, 1));  // may recycle the same slot
    const std::uint64_t new_id = drain()[0].id_a;

    book_->on_msg(cancel_msg(4, old_id, 1, Side::Bid));  // stale reference
    auto evs = drain();
    ASSERT_EQ(evs.size(), 1u);
    EXPECT_EQ(evs[0].kind, Ev::Reject);
    EXPECT_TRUE(book_->is_live(new_id));  // the new occupant is unaffected
    EXPECT_EQ(book_->find(new_id)->qty_open, 7);
}

// E6, shape 1: qty decrease in place, priority kept, same ID.
TEST_F(OrderBookTest, E6_ReplaceQtyDecreaseInPlaceKeepsPriority) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 10, 1));  // to be replaced
    const std::uint64_t id = drain()[0].id_a;

    book_->on_msg(replace_msg(2, id, 100, 6, 1, Side::Ask));  // decrease 10 -> 6
    auto evs = drain();
    ASSERT_EQ(evs.size(), 1u);
    EXPECT_EQ(evs[0].kind, Ev::Ack);
    EXPECT_EQ(evs[0].id_a, id);  // same ID
    ASSERT_TRUE(book_->is_live(id));
    EXPECT_EQ(book_->find(id)->qty_open, 6);

    // Priority kept: a second maker joins behind it at the same price; a
    // small taker should still fill the replaced order first.
    book_->on_msg(new_msg(3, Side::Ask, OrdType::Limit, 100, 5, 1));
    drain();
    book_->on_msg(new_msg(4, Side::Bid, OrdType::Limit, 100, 2, 9));
    auto trade = drain();
    ASSERT_GE(trade.size(), 1u);
    EXPECT_EQ(trade[0].kind, Ev::Trade);
    EXPECT_EQ(trade[0].id_b, id);  // the replaced order fills first
}

// E6, shape 2: qty increase is an atomic cancel+new with a fresh ID.
TEST_F(OrderBookTest, E6_ReplaceQtyIncreaseIsAtomicCancelNew) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 5, 1));
    const std::uint64_t old_id = drain()[0].id_a;

    book_->on_msg(replace_msg(2, old_id, 100, 10, 1, Side::Ask));
    auto evs = drain();
    ASSERT_EQ(evs.size(), 2u);
    EXPECT_EQ(evs[0].kind, Ev::CancelOk);
    EXPECT_EQ(evs[0].reason, static_cast<std::uint8_t>(Reason::ReplacedAway));
    EXPECT_EQ(evs[0].id_a, old_id);
    EXPECT_EQ(evs[1].kind, Ev::Ack);
    EXPECT_EQ(evs[1].id_b, old_id);  // ack carries both IDs
    const std::uint64_t new_id = evs[1].id_a;
    EXPECT_NE(new_id, old_id);

    EXPECT_FALSE(book_->is_live(old_id));
    ASSERT_TRUE(book_->is_live(new_id));
    EXPECT_EQ(book_->find(new_id)->qty_open, 10);
}

// E6, shape 3: price change is an atomic cancel+new even with qty unchanged.
TEST_F(OrderBookTest, E6_ReplacePriceChangeIsAtomicCancelNew) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 5, 1));
    const std::uint64_t old_id = drain()[0].id_a;

    book_->on_msg(replace_msg(2, old_id, 101, 5, 1, Side::Ask));
    auto evs = drain();
    ASSERT_EQ(evs.size(), 2u);
    EXPECT_EQ(evs[0].kind, Ev::CancelOk);
    const std::uint64_t new_id = evs[1].id_a;

    EXPECT_FALSE(book_->is_live(old_id));
    ASSERT_TRUE(book_->is_live(new_id));
    EXPECT_EQ(book_->find(new_id)->price, 101);
    ASSERT_TRUE(book_->best_price(Side::Ask).has_value());
    EXPECT_EQ(*book_->best_price(Side::Ask), 101);
}

// E6: replace-while-partially-filled -- open qty may not exceed new total,
// and a malformed replace leaves the original order untouched.
TEST_F(OrderBookTest, E6_ReplaceWhilePartiallyFilledOpenMayNotExceedNewTotal) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 10, 1));  // maker, total=10
    const std::uint64_t id = drain()[0].id_a;

    book_->on_msg(new_msg(2, Side::Bid, OrdType::Limit, 100, 4, 9));  // fills 4: open=6, filled=4
    drain();

    book_->on_msg(replace_msg(3, id, 100, 3, 1, Side::Ask));  // new total 3 < filled 4
    auto evs = drain();
    ASSERT_EQ(evs.size(), 1u);
    EXPECT_EQ(evs[0].kind, Ev::Reject);
    EXPECT_EQ(evs[0].reason, static_cast<std::uint8_t>(Reason::BadQty));
    ASSERT_TRUE(book_->is_live(id));  // untouched by the rejected replace
    EXPECT_EQ(book_->find(id)->qty_open, 6);
    EXPECT_EQ(book_->find(id)->qty_total, 10);

    book_->on_msg(replace_msg(4, id, 100, 8, 1, Side::Ask));  // new total 8 >= filled 4
    evs = drain();
    ASSERT_EQ(evs.size(), 1u);
    EXPECT_EQ(evs[0].kind, Ev::Ack);
    EXPECT_EQ(book_->find(id)->qty_open, 4);  // 8 - 4
    EXPECT_EQ(book_->find(id)->qty_total, 8);
}

TEST_F(OrderBookTest, E6_ReplaceStaleIdFollowsE5) {
    ScopedHotPathGuard guard;
    book_->on_msg(replace_msg(1, /*target_id=*/12345, 100, 5, 1, Side::Bid));
    auto evs = drain();
    ASSERT_EQ(evs.size(), 1u);
    EXPECT_EQ(evs[0].kind, Ev::Reject);
    EXPECT_EQ(evs[0].reason, static_cast<std::uint8_t>(Reason::UnknownOrder));
}

// E8: empty/one-sided book.
TEST_F(OrderBookTest, E8_FreshBookHasNoBestPriceOnEitherSide) {
    EXPECT_FALSE(book_->best_price(Side::Bid).has_value());
    EXPECT_FALSE(book_->best_price(Side::Ask).has_value());
}

TEST_F(OrderBookTest, E8_MarketOrderAgainstEmptyBookExpiresInFull) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Bid, OrdType::Market, 0, 7, 1));
    auto evs = drain();
    ASSERT_EQ(evs.size(), 2u);
    EXPECT_EQ(evs[0].kind, Ev::Expired);
    EXPECT_EQ(evs[0].qty, 7);
    EXPECT_EQ(evs[1].kind, Ev::Ack);
    EXPECT_FALSE(book_->is_live(evs[1].id_a));
}

// E9: malformed qty rejected at validation, matcher state untouched.
TEST_F(OrderBookTest, E9_ZeroQtyRejected) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Bid, OrdType::Limit, 100, 0, 1));
    auto evs = drain();
    ASSERT_EQ(evs.size(), 1u);
    EXPECT_EQ(evs[0].kind, Ev::Reject);
    EXPECT_EQ(evs[0].reason, static_cast<std::uint8_t>(Reason::BadQty));
    EXPECT_FALSE(book_->best_price(Side::Bid).has_value());
}

// Regression: a rejected New's id_b must echo client_ref (EngineEvent's
// documented "client_ref echo" convention), not leak the internal
// kNoReplace sentinel process_new uses to distinguish a genuine New from
// the new-half of a replace.
TEST_F(OrderBookTest, RejectedNewEchoesClientRefNotInternalSentinel) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(/*client_ref=*/777, Side::Bid, OrdType::Limit, 100, 0, 1));
    auto evs = drain();
    ASSERT_EQ(evs.size(), 1u);
    EXPECT_EQ(evs[0].kind, Ev::Reject);
    EXPECT_EQ(evs[0].id_b, 777u);
}

TEST_F(OrderBookTest, E9_NegativeQtyRejected) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Bid, OrdType::Limit, 100, -5, 1));
    auto evs = drain();
    ASSERT_EQ(evs.size(), 1u);
    EXPECT_EQ(evs[0].kind, Ev::Reject);
    EXPECT_EQ(evs[0].reason, static_cast<std::uint8_t>(Reason::BadQty));
}

// Regression: a fresh price level's zero-initialized PriceLevel::tail must
// never be read as a real predecessor slot when the first order rests
// there. Canceling that head order while a second order remains must
// correctly relink the level (head/tail/count all consistent), not corrupt
// a freed slot or strand the survivor.
TEST_F(OrderBookTest, RestAfterHeadRemovalRelinksLevelCorrectly) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 5, 1));  // A: first at a fresh level
    book_->on_msg(new_msg(2, Side::Ask, OrdType::Limit, 100, 5, 2));  // B: second
    const auto acks = drain();
    const std::uint64_t a_id = acks[0].id_a;
    const std::uint64_t b_id = acks[1].id_a;

    book_->on_msg(cancel_msg(3, a_id, 1, Side::Ask));  // cancel the head while B remains
    drain();
    ASSERT_TRUE(book_->is_live(b_id));

    book_->on_msg(new_msg(4, Side::Bid, OrdType::Limit, 100, 3, 9));
    auto evs = drain();
    ASSERT_EQ(evs.size(), 2u);  // Trade + Ack
    EXPECT_EQ(evs[0].kind, Ev::Trade);
    EXPECT_EQ(evs[0].id_b, b_id);
    EXPECT_EQ(evs[0].qty, 3);

    // Fully drain via cancel, then rest a fresh occupant: only clean if
    // head/tail/count stayed consistent through the head removal above.
    book_->on_msg(cancel_msg(5, b_id, 2, Side::Ask));
    drain();
    EXPECT_FALSE(book_->best_price(Side::Ask).has_value());

    book_->on_msg(new_msg(6, Side::Ask, OrdType::Limit, 100, 9, 3));
    const std::uint64_t c_id = drain()[0].id_a;
    ASSERT_TRUE(book_->is_live(c_id));
    EXPECT_EQ(book_->level_at(Side::Ask, 100).count, 1u);
    EXPECT_EQ(book_->level_at(Side::Ask, 100).total_qty, 9);
}

// Hard constraint #1: a representative mixed flow through on_msg allocates
// nothing once the guard is armed. If it did, the process would abort.
TEST_F(OrderBookTest, MatchingPathAllocatesNothing) {
    ScopedHotPathGuard guard;
    book_->on_msg(new_msg(1, Side::Ask, OrdType::Limit, 100, 5, 1));
    book_->on_msg(new_msg(2, Side::Ask, OrdType::Limit, 101, 5, 2));
    const std::uint64_t id2 = drain()[1].id_a;
    book_->on_msg(new_msg(3, Side::Bid, OrdType::Limit, 101, 12, 9));
    book_->on_msg(cancel_msg(4, id2, 2, Side::Ask));
    book_->on_msg(new_msg(5, Side::Bid, OrdType::Market, 0, 1, 9));
    drain();
    // Reaching here without an abort from the trap is the test.
}

}  // namespace
