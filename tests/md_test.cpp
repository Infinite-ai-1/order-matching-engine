// md/ test suite (CLAUDE.md M5 DoD): "shadow book equals matcher book
// after every golden tape; snapshot fuzz (drop/replay deltas) recovers via
// sequence detection." Plus direct coverage of conflation and the L3
// fanout, since those are the other two things this milestone was asked
// to build (docs/decisions/003).

#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "book.hpp"
#include "conflator.hpp"
#include "golden_tapes.hpp"
#include "hot_path_guard.hpp"
#include "l3_fanout.hpp"
#include "publisher.hpp"
#include "shadow_ladder.hpp"
#include "snapshot.hpp"
#include "tape.hpp"

namespace {

using namespace ome;
using namespace ome::md;
using ome::testing::kGoldenTapes;
using ome::testing::ScopedHotPathGuard;

std::vector<InboundMsg> LoadTape(const std::string& name) {
    std::vector<InboundMsg> tape;
    EXPECT_TRUE(ome::tools::read_tape(std::string(OME_GOLDEN_DIR) + "/" + name, tape))
        << "failed to read " << name;
    return tape;
}

// Replays `tape` through a real OrderBook wired with an MD ring and
// returns every event the MD ring saw, in order -- the ground-truth
// mirrored stream (docs/decisions/003) that md/ consumers work from.
std::vector<EngineEvent> CaptureMdStream(const std::vector<InboundMsg>& tape) {
    auto events = std::make_unique<EventRing>();
    auto md_events = std::make_unique<EventRing>();
    OrderBook book(/*pool_capacity=*/256, *events, /*band_base=*/0, /*tick_size=*/1, md_events.get());
    for (std::uint32_t a = 0; a < 4; ++a) book.set_stp_policy(a, static_cast<StpPolicy>(a));

    std::vector<EngineEvent> out;
    for (const InboundMsg& m : tape) {
        book.on_msg(m);
        EngineEvent ev;
        while (events->try_pop(ev)) {
            // report/journal ring, not under test here
        }
        while (md_events->try_pop(ev)) out.push_back(ev);
    }
    return out;
}

EngineEvent MakeLevelDelta(std::uint64_t seq, Side side, Ticks price, Lots qty) {
    EngineEvent ev{};
    ev.seq = seq;
    ev.kind = Ev::LevelDelta;
    ev.side = side;
    ev.price = price;
    ev.qty = qty;
    return ev;
}

// --- ShadowLadder: direct unit coverage --------------------------------

TEST(ShadowLadder, AddPartialFillAndRemovalTransitionsBitmapAndBest) {
    ShadowLadder ladder(/*band_base=*/0);
    ScopedHotPathGuard guard;

    EXPECT_FALSE(ladder.best_price(Side::Bid).has_value());

    ladder.apply(MakeLevelDelta(1, Side::Bid, 100, 10));
    EXPECT_TRUE(ladder.occupied(Side::Bid, 100));
    EXPECT_EQ(ladder.total_qty_at(Side::Bid, 100), 10);
    ASSERT_TRUE(ladder.best_price(Side::Bid).has_value());
    EXPECT_EQ(*ladder.best_price(Side::Bid), 100);

    ladder.apply(MakeLevelDelta(2, Side::Bid, 101, 5));  // better bid
    ASSERT_TRUE(ladder.best_price(Side::Bid).has_value());
    EXPECT_EQ(*ladder.best_price(Side::Bid), 101);

    ladder.apply(MakeLevelDelta(3, Side::Bid, 101, 0));  // fully drained
    EXPECT_FALSE(ladder.occupied(Side::Bid, 101));
    ASSERT_TRUE(ladder.best_price(Side::Bid).has_value());
    EXPECT_EQ(*ladder.best_price(Side::Bid), 100);  // best re-derived

    EXPECT_EQ(ladder.last_seq(), 3u);
}

TEST(ShadowLadder, ResetClearsEveryLevelAndBitmapWithoutReallocating) {
    ShadowLadder ladder(0);
    {
        ScopedHotPathGuard guard;
        ladder.apply(MakeLevelDelta(1, Side::Bid, 100, 10));
        ladder.apply(MakeLevelDelta(2, Side::Ask, 200, 5));
        ladder.reset();
    }
    EXPECT_FALSE(ladder.best_price(Side::Bid).has_value());
    EXPECT_FALSE(ladder.best_price(Side::Ask).has_value());
    EXPECT_EQ(ladder.total_qty_at(Side::Bid, 100), 0);
    EXPECT_EQ(ladder.total_qty_at(Side::Ask, 200), 0);
}

// --- M5 DoD #1: shadow book equals matcher book after every golden tape -

TEST(MdShadowBook, EqualsMatcherBookAfterEveryGoldenTape) {
    for (const auto& gt : kGoldenTapes) {
        SCOPED_TRACE(gt.name);
        const std::vector<InboundMsg> tape = LoadTape(gt.name);

        auto events = std::make_unique<EventRing>();
        auto md_events = std::make_unique<EventRing>();
        OrderBook book(256, *events, 0, 1, md_events.get());
        for (std::uint32_t a = 0; a < 4; ++a) book.set_stp_policy(a, static_cast<StpPolicy>(a));
        Publisher publisher(*md_events, /*band_base=*/0);

        {
            ScopedHotPathGuard guard;
            for (const InboundMsg& m : tape) {
                book.on_msg(m);
                publisher.poll_once();
                EngineEvent ev;
                while (events->try_pop(ev)) {
                    // report/journal ring, not under test here
                }
            }
        }

        // Full-band comparison, both sides: the shadow ladder must agree
        // with the real book's own ladder at EVERY level, not just the
        // ones this particular tape happened to touch.
        for (std::uint32_t idx = 0; idx < OrderBook::band_ticks(); ++idx) {
            const Ticks px = static_cast<Ticks>(idx);
            ASSERT_EQ(publisher.shadow().total_qty_at(Side::Bid, px), book.level_at(Side::Bid, px).total_qty)
                << "bid price=" << px;
            ASSERT_EQ(publisher.shadow().total_qty_at(Side::Ask, px), book.level_at(Side::Ask, px).total_qty)
                << "ask price=" << px;
        }
        EXPECT_EQ(publisher.shadow().best_price(Side::Bid), book.best_price(Side::Bid));
        EXPECT_EQ(publisher.shadow().best_price(Side::Ask), book.best_price(Side::Ask));
    }
}

// --- Conflation -----------------------------------------------------------

TEST(Conflator, CollapsesBurstsToLatestPerLevelValue) {
    ShadowLadder ladder(0);
    Conflator conflator(0);

    {
        ScopedHotPathGuard guard;
        for (int i = 0; i < 5; ++i) {
            const EngineEvent ev = MakeLevelDelta(i + 1, Side::Bid, 100, 10 + i);
            ladder.apply(ev);
            conflator.mark_dirty(ev.side, ev.price);
        }
        const EngineEvent ask_ev = MakeLevelDelta(6, Side::Ask, 200, 5);
        ladder.apply(ask_ev);
        conflator.mark_dirty(ask_ev.side, ask_ev.price);
    }

    DepthFrame frame;
    const std::uint32_t n = conflator.flush(ladder, frame);
    ASSERT_EQ(n, 2u);  // 2 distinct levels, despite 6 total touches
    EXPECT_FALSE(conflator.any_dirty());

    bool saw_bid = false, saw_ask = false;
    for (std::uint32_t i = 0; i < frame.count; ++i) {
        const DepthFrame::Entry& e = frame.entries[i];
        if (e.side == Side::Bid && e.price == 100) {
            EXPECT_EQ(e.qty, 14);  // 10 + 4, the LAST update, not a running sum
            saw_bid = true;
        }
        if (e.side == Side::Ask && e.price == 200) {
            EXPECT_EQ(e.qty, 5);
            saw_ask = true;
        }
    }
    EXPECT_TRUE(saw_bid);
    EXPECT_TRUE(saw_ask);
}

TEST(Conflator, FlushWithNothingDirtyProducesNoEntries) {
    ShadowLadder ladder(0);
    Conflator conflator(0);
    DepthFrame frame;
    EXPECT_EQ(conflator.flush(ladder, frame), 0u);
}

// --- Snapshot serialization + recovery -------------------------------------

TEST(Snapshot, SerializeAndLoadRoundTripsWithinDepth) {
    ShadowLadder src(0);
    for (int i = 0; i < 10; ++i) src.apply(MakeLevelDelta(i + 1, Side::Bid, 100 - i, 10 + i));
    for (int i = 0; i < 8; ++i) src.apply(MakeLevelDelta(100 + i, Side::Ask, 200 + i, 5 + i));

    SnapshotFrame frame;
    serialize_snapshot_nt(src, frame);
    EXPECT_EQ(frame.bid_count, 10u);
    EXPECT_EQ(frame.ask_count, 8u);
    EXPECT_EQ(frame.seq, src.last_seq());

    ShadowLadder dst(0);
    load_snapshot(frame, dst);

    EXPECT_EQ(dst.last_seq(), src.last_seq());
    EXPECT_EQ(dst.best_price(Side::Bid), src.best_price(Side::Bid));
    EXPECT_EQ(dst.best_price(Side::Ask), src.best_price(Side::Ask));
    for (int i = 0; i < 10; ++i) EXPECT_EQ(dst.total_qty_at(Side::Bid, 100 - i), 10 + i);
    for (int i = 0; i < 8; ++i) EXPECT_EQ(dst.total_qty_at(Side::Ask, 200 + i), 5 + i);
}

// M5 DoD #2: "snapshot fuzz (drop/replay deltas) recovers via sequence
// detection." One deterministic single-drop case, exact-effect asserted.
TEST(RecoveringL2Consumer, SingleDropIsDetectedAndRecoveredViaSnapshot) {
    const std::vector<EngineEvent> md_stream = CaptureMdStream(LoadTape("e2_sweep_3_levels.tape"));
    ASSERT_GE(md_stream.size(), 10u);
    const std::size_t drop_idx = md_stream.size() / 2;

    RecoveringL2Consumer consumer(0);
    ShadowLadder truth(0);  // ground truth: sees every event, drop included
    bool recovered = false;

    for (std::size_t i = 0; i < md_stream.size(); ++i) {
        truth.apply(md_stream[i]);
        if (i == drop_idx) continue;  // simulated transport loss

        consumer.apply_delta(md_stream[i]);
        if (consumer.awaiting_snapshot() && !recovered) {
            SnapshotFrame frame;
            serialize_snapshot_nt(truth, frame);
            consumer.apply_snapshot(frame);
            recovered = true;
        }
    }

    EXPECT_TRUE(recovered);
    EXPECT_EQ(consumer.gaps_detected(), 1u);
    EXPECT_FALSE(consumer.awaiting_snapshot());

    for (const EngineEvent& ev : md_stream) {
        if (ev.kind != Ev::LevelDelta) continue;
        ASSERT_EQ(consumer.ladder().total_qty_at(ev.side, ev.price), truth.total_qty_at(ev.side, ev.price))
            << "side=" << static_cast<int>(ev.side) << " price=" << ev.price;
    }
    EXPECT_EQ(consumer.ladder().best_price(Side::Bid), truth.best_price(Side::Bid));
    EXPECT_EQ(consumer.ladder().best_price(Side::Ask), truth.best_price(Side::Ask));
}

// Fuzz variant: several seeds, each dropping a random ~15% of the stream
// (possibly several drops in a row, possibly none at all near the end),
// always converging to ground truth by the time the stream is exhausted.
TEST(RecoveringL2Consumer, MultiDropFuzzAcrossSeedsConverges) {
    const std::vector<EngineEvent> md_stream = CaptureMdStream(LoadTape("e2_sweep_3_levels.tape"));
    ASSERT_GE(md_stream.size(), 10u);

    for (std::uint32_t seed = 1; seed <= 8; ++seed) {
        SCOPED_TRACE(::testing::Message() << "seed=" << seed);
        std::mt19937_64 rng(seed);
        std::bernoulli_distribution drop_dist(0.15);

        RecoveringL2Consumer consumer(0);
        ShadowLadder truth(0);
        std::uint64_t drops = 0;

        for (std::size_t i = 0; i < md_stream.size(); ++i) {
            truth.apply(md_stream[i]);
            if (drop_dist(rng)) {
                ++drops;
                continue;
            }
            consumer.apply_delta(md_stream[i]);
            if (consumer.awaiting_snapshot()) {
                SnapshotFrame frame;
                serialize_snapshot_nt(truth, frame);
                consumer.apply_snapshot(frame);
            }
        }
        // A real subscriber requests a snapshot as soon as it notices a
        // gap, not only in reaction to the next delta -- catch up here in
        // case the very last event(s) in the stream were dropped, so
        // convergence is checked against "recovery completed," not
        // "recovery never got a chance to."
        if (consumer.awaiting_snapshot()) {
            SnapshotFrame frame;
            serialize_snapshot_nt(truth, frame);
            consumer.apply_snapshot(frame);
        }

        for (const EngineEvent& ev : md_stream) {
            if (ev.kind != Ev::LevelDelta) continue;
            ASSERT_EQ(consumer.ladder().total_qty_at(ev.side, ev.price), truth.total_qty_at(ev.side, ev.price))
                << "seed=" << seed << " drops=" << drops << " side=" << static_cast<int>(ev.side)
                << " price=" << ev.price;
        }
        EXPECT_EQ(consumer.ladder().best_price(Side::Bid), truth.best_price(Side::Bid));
        EXPECT_EQ(consumer.ladder().best_price(Side::Ask), truth.best_price(Side::Ask));
    }
}

// --- L3 fanout ------------------------------------------------------------

TEST(L3Fanout, RelaysEventsUnchangedToEverySubscriber) {
    L3Fanout fanout;
    auto sub1 = std::make_unique<EventRing>();
    auto sub2 = std::make_unique<EventRing>();
    ASSERT_TRUE(fanout.subscribe(*sub1));
    ASSERT_TRUE(fanout.subscribe(*sub2));
    EXPECT_EQ(fanout.subscriber_count(), 2u);

    EngineEvent ev{};
    ev.seq = 1;
    ev.kind = Ev::Ack;
    ev.side = Side::Bid;
    ev.account = 7;
    ev.id_a = 42;
    ev.id_b = 43;
    ev.price = 100;
    ev.qty = 10;

    {
        ScopedHotPathGuard guard;
        fanout.publish(ev);
    }

    EngineEvent got1{}, got2{};
    ASSERT_TRUE(sub1->try_pop(got1));
    ASSERT_TRUE(sub2->try_pop(got2));
    EXPECT_EQ(std::memcmp(&got1, &ev, sizeof(ev)), 0);
    EXPECT_EQ(std::memcmp(&got2, &ev, sizeof(ev)), 0);
}

TEST(L3Fanout, SubscribeFailsPastCapacityWithoutAborting) {
    L3Fanout fanout;
    std::vector<std::unique_ptr<EventRing>> rings;
    for (std::uint32_t i = 0; i < kMaxL3Subscribers; ++i) {
        rings.push_back(std::make_unique<EventRing>());
        EXPECT_TRUE(fanout.subscribe(*rings.back()));
    }
    auto one_too_many = std::make_unique<EventRing>();
    EXPECT_FALSE(fanout.subscribe(*one_too_many));
    EXPECT_EQ(fanout.subscriber_count(), kMaxL3Subscribers);
}

TEST(L3Fanout, FullSubscriberRingCountsADropWithoutBlocking) {
    L3Fanout fanout;
    auto sub = std::make_unique<EventRing>();
    ASSERT_TRUE(fanout.subscribe(*sub));

    EngineEvent ev{};
    ev.kind = Ev::Ack;
    for (std::size_t i = 0; i < kEventRingCapacity; ++i) {
        ev.seq = i + 1;
        fanout.publish(ev);
    }
    EXPECT_EQ(fanout.dropped(0), 0u);

    fanout.publish(ev);  // ring is now full -- this one must be dropped, not block
    EXPECT_EQ(fanout.dropped(0), 1u);
}

// --- Publisher: L3 fanout wired end-to-end through the real MD ring -------

TEST(Publisher, RoutesLevelDeltaToShadowAndEverythingElseToL3) {
    auto events = std::make_unique<EventRing>();
    auto md_events = std::make_unique<EventRing>();
    OrderBook book(64, *events, 0, 1, md_events.get());
    Publisher publisher(*md_events, 0);

    auto l3_sub = std::make_unique<EventRing>();
    ASSERT_TRUE(publisher.subscribe_l3(*l3_sub));

    InboundMsg m{};
    m.client_ref = 1;
    m.price = 100;
    m.qty = 10;
    m.account = 1;
    m.op = Op::New;
    m.side = Side::Bid;
    m.type = OrdType::Limit;

    {
        ScopedHotPathGuard guard;
        book.on_msg(m);
        publisher.poll_once();
    }

    ASSERT_TRUE(publisher.shadow().occupied(Side::Bid, 100));
    EXPECT_EQ(publisher.shadow().total_qty_at(Side::Bid, 100), 10);

    // The L3 subscriber should have received the Ack (mirrored, per
    // docs/decisions/003), but never a LevelDelta -- that's L2's job.
    EngineEvent ev;
    bool saw_ack = false;
    while (l3_sub->try_pop(ev)) {
        EXPECT_NE(ev.kind, Ev::LevelDelta);
        if (ev.kind == Ev::Ack) saw_ack = true;
    }
    EXPECT_TRUE(saw_ack);
}

}  // namespace
