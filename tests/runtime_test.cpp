// Runtime layer tests (CLAUDE.md M3 DoD): "TSan clean; end-to-end replay
// through real rings reproduces M2 tapes byte-identically." TSan itself is
// unavailable in this session's toolchain (see project memory /
// CLAUDE.md's own precedent: skip loudly, not silently, when a gate can't
// run in a given environment) -- what IS verified here is genuine
// cross-thread correctness: every M2 golden tape replayed through a real
// gateway -> ingress ring -> matcher thread -> egress ring -> journal
// thread pipeline (real std::thread, real SpscRing, real file I/O)
// reproduces the exact same FNV-1a hash as golden_test.cpp's direct,
// single-threaded OrderBook calls. Plus focused, deterministic (no real
// threads, no timing races) tests for the gateway-level pieces: E7
// throttling, E5 duplicate client_ref rejection, and client_ref->engine_id
// translation round-tripping via MatcherLoop::poll_once().

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "gateway.hpp"
#include "golden_tapes.hpp"
#include "matcher_loop.hpp"
#include "platform.hpp"
#include "rings.hpp"
#include "runtime.hpp"
#include "tape.hpp"

namespace {

using namespace ome;
using namespace ome::runtime;
using ome::testing::kGoldenTapes;

std::uint64_t ExpectedHashFor(const std::string& name) {
    for (const auto& tape : kGoldenTapes) {
        if (name == tape.name) return tape.expected_hash;
    }
    ADD_FAILURE() << "no expected hash registered for golden tape: " << name;
    return 0;
}

// Polls events_journaled() until it stops changing for several consecutive
// short checks (the pipeline has caught up and gone idle) or a generous
// timeout elapses. Avoids hardcoding a per-tape expected event count.
void WaitForDrain(Runtime& rt) {
    std::uint64_t last = rt.events_journaled();
    int stable = 0;
    for (int i = 0; i < 2000 && stable < 5; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const std::uint64_t now = rt.events_journaled();
        if (now == last) {
            ++stable;
        } else {
            stable = 0;
            last = now;
        }
    }
}

void CheckGoldenTapeThroughRuntime(const std::string& name) {
    const std::string in_path = std::string(OME_GOLDEN_DIR) + "/" + name;
    std::vector<InboundMsg> tape;
    ASSERT_TRUE(ome::tools::read_tape(in_path, tape)) << "failed to read " << in_path;

    const std::string journal_path = std::string(OME_RUNTIME_SCRATCH_DIR) + "/rt_" + name;

    RuntimeConfig config;
    config.pool_capacity = 64;  // matches tools/gen_golden_tapes.cpp's convention
    config.band_base = 0;
    config.tick_size = 1;
    config.num_gateways = 1;
    config.journal_path = journal_path;
    Runtime rt(std::move(config));
    for (std::uint32_t a = 0; a < 4; ++a) rt.set_stp_policy(a, static_cast<StpPolicy>(a));
    rt.start();

    for (const InboundMsg& m : tape) {
        const SubmitResult r = rt.gateway(0).submit_raw(m);
        ASSERT_TRUE(r.accepted) << name << ": gateway rejected a golden-tape message it should "
                                 << "always accept (reason=" << static_cast<int>(r.reason) << ")";
    }

    WaitForDrain(rt);
    rt.shutdown();

    std::vector<EngineEvent> journaled;
    ASSERT_TRUE(ome::tools::read_tape(journal_path, journaled)) << "failed to read " << journal_path;
    const std::uint64_t hash = ome::tools::fnv1a_event_tape(journaled);
    EXPECT_EQ(hash, ExpectedHashFor(name))
        << name << ": runtime-replayed event tape (" << journaled.size()
        << " events) diverged from the direct single-threaded replay (golden_test.cpp)";
}

// clang-format off
TEST(RuntimeGoldenTapes, E1_PartialMaker)       { CheckGoldenTapeThroughRuntime("e1_partial_maker.tape"); }
TEST(RuntimeGoldenTapes, E2_Sweep3Levels)       { CheckGoldenTapeThroughRuntime("e2_sweep_3_levels.tape"); }
TEST(RuntimeGoldenTapes, E2_MarketEmptiesBook)  { CheckGoldenTapeThroughRuntime("e2_market_empties_book.tape"); }
TEST(RuntimeGoldenTapes, E3_StpCancelNewest)    { CheckGoldenTapeThroughRuntime("e3_stp_cancel_newest.tape"); }
TEST(RuntimeGoldenTapes, E3_StpCancelOldest)    { CheckGoldenTapeThroughRuntime("e3_stp_cancel_oldest.tape"); }
TEST(RuntimeGoldenTapes, E3_StpCancelBoth)      { CheckGoldenTapeThroughRuntime("e3_stp_cancel_both.tape"); }
TEST(RuntimeGoldenTapes, E3_StpDecrementCancel) { CheckGoldenTapeThroughRuntime("e3_stp_decrement_cancel.tape"); }
TEST(RuntimeGoldenTapes, E4_OutOfBand)          { CheckGoldenTapeThroughRuntime("e4_out_of_band.tape"); }
TEST(RuntimeGoldenTapes, E5_CancelEdgeCases)    { CheckGoldenTapeThroughRuntime("e5_cancel_edge_cases.tape"); }
TEST(RuntimeGoldenTapes, E6_ReplaceShapes)      { CheckGoldenTapeThroughRuntime("e6_replace_shapes.tape"); }
TEST(RuntimeGoldenTapes, E7_CapacityExhausted)  { CheckGoldenTapeThroughRuntime("e7_capacity_exhausted.tape"); }
TEST(RuntimeGoldenTapes, E8_EmptyBookMarket)    { CheckGoldenTapeThroughRuntime("e8_empty_book_market.tape"); }
TEST(RuntimeGoldenTapes, E9_MalformedQty)       { CheckGoldenTapeThroughRuntime("e9_malformed_qty.tape"); }
// clang-format on

// --- Gateway-level tests: deterministic, no real threads -------------------

struct GatewayFixture {
    std::unique_ptr<IngressRing> ingress = std::make_unique<IngressRing>();
    std::unique_ptr<AckRing> acks = std::make_unique<AckRing>();
    Gateway gw{0, *ingress, *acks, /*band_base=*/0, /*tick_size=*/1};
};

ClientRequest MakeNew(std::uint64_t client_ref, Side side, Ticks price, Lots qty,
                       std::uint32_t account = 1) {
    ClientRequest r;
    r.client_ref = client_ref;
    r.side = side;
    r.type = OrdType::Limit;
    r.price = price;
    r.qty = qty;
    r.account = account;
    r.op = Op::New;
    return r;
}

// E7: ingress ring full NACKs Throttled, increments a counter, drops
// nothing silently, and never blocks -- fill the ring with nothing
// draining it (no matcher attached), then confirm the next submit fails
// cleanly rather than hanging.
TEST(RuntimeGateway, E7_FullIngressRingThrottles) {
    GatewayFixture f;
    for (std::size_t i = 0; i < kIngressRingCapacity; ++i) {
        const SubmitResult r = f.gw.submit(MakeNew(i + 1, Side::Bid, 100, 1));
        ASSERT_TRUE(r.accepted) << "ring should not be full yet at i=" << i;
    }
    ASSERT_EQ(f.gw.throttled_count(), 0u);

    const SubmitResult overflow = f.gw.submit(MakeNew(999'999, Side::Bid, 100, 1));
    EXPECT_FALSE(overflow.accepted);
    EXPECT_EQ(overflow.reason, Reason::Throttled);
    EXPECT_EQ(f.gw.throttled_count(), 1u);
}

// E5: a New reusing a client_ref already seen is rejected at the gateway,
// never reaching the ring.
TEST(RuntimeGateway, E5_DuplicateClientRefRejected) {
    GatewayFixture f;
    const SubmitResult first = f.gw.submit(MakeNew(42, Side::Bid, 100, 5));
    ASSERT_TRUE(first.accepted);

    const SubmitResult dup = f.gw.submit(MakeNew(42, Side::Ask, 101, 3));
    EXPECT_FALSE(dup.accepted);
    EXPECT_EQ(dup.reason, Reason::DuplicateClientRef);
    EXPECT_EQ(f.gw.rejected_count(), 1u);

    // Exactly one message -- the accepted first New -- should have reached
    // the ring; the rejected duplicate must never have touched it.
    InboundMsg first_from_ring;
    ASSERT_TRUE(f.ingress->try_pop(first_from_ring));
    EXPECT_EQ(first_from_ring.client_ref, 42u);
    InboundMsg unexpected;
    EXPECT_FALSE(f.ingress->try_pop(unexpected));
}

// Gateway-level pre-validation (CLAUDE.md E4/E9) rejects before the ring.
TEST(RuntimeGateway, PreValidationRejectsBadQtyAndOutOfBand) {
    GatewayFixture f;
    const SubmitResult bad_qty = f.gw.submit(MakeNew(1, Side::Bid, 100, 0));
    EXPECT_FALSE(bad_qty.accepted);
    EXPECT_EQ(bad_qty.reason, Reason::BadQty);

    const SubmitResult out_of_band = f.gw.submit(MakeNew(2, Side::Bid, 65536, 5));
    EXPECT_FALSE(out_of_band.accepted);
    EXPECT_EQ(out_of_band.reason, Reason::OutOfBand);

    InboundMsg leaked;
    EXPECT_FALSE(f.ingress->try_pop(leaked));
}

// Client-ref -> engine-id translation round-trip: a New's fresh id is fed
// back to the gateway via the ack ring once the matcher processes it
// (MatcherLoop::poll_once() drives this synchronously, no real threads),
// after which a Cancel naming the SAME client_ref the client originally
// used correctly resolves to the real order.
TEST(RuntimeGateway, ClientRefTranslationRoundTrip) {
    auto events = std::make_unique<EventRing>();
    auto ingress = std::make_unique<IngressRing>();
    auto acks = std::make_unique<AckRing>();
    OrderBook book(64, *events, /*band_base=*/0, /*tick_size=*/1);
    Gateway gw(0, *ingress, *acks, /*band_base=*/0, /*tick_size=*/1);
    MatcherLoop matcher(book, {MatcherRingBinding{ingress.get(), acks.get()}});

    const SubmitResult submitted = gw.submit(MakeNew(7, Side::Bid, 100, 5));
    ASSERT_TRUE(submitted.accepted);

    ASSERT_TRUE(matcher.poll_once());  // synchronously processes the New, feeds the ack ring

    ClientRequest cancel;
    cancel.client_ref = 7;  // the ORIGINAL New's client_ref -- gateway must translate it
    cancel.op = Op::Cancel;
    const SubmitResult cancelled = gw.submit(cancel);
    EXPECT_TRUE(cancelled.accepted);

    ASSERT_TRUE(matcher.poll_once());
    EngineEvent ev;
    bool saw_cancel_ok = false;
    while (events->try_pop(ev)) {
        if (ev.kind == Ev::CancelOk) saw_cancel_ok = true;
    }
    EXPECT_TRUE(saw_cancel_ok) << "translated cancel should have reached and canceled the real order";
}

// A Cancel/Replace naming a client_ref the gateway has never seen an Ack
// for is rejected as UnknownOrder, not silently misrouted.
TEST(RuntimeGateway, UnknownClientRefRejected) {
    GatewayFixture f;
    ClientRequest cancel;
    cancel.client_ref = 12345;
    cancel.op = Op::Cancel;
    const SubmitResult r = f.gw.submit(cancel);
    EXPECT_FALSE(r.accepted);
    EXPECT_EQ(r.reason, Reason::UnknownOrder);
}

// --- Multi-gateway concurrency: genuine cross-thread submission ------------

// Two gateways, each driven from its own std::thread, submitting
// concurrently while the matcher round-robins between their ingress
// rings on a third thread -- exercises real SPSC cross-thread traffic on
// more than one ring at once, not just single-gateway replay.
TEST(RuntimeMultiGateway, TwoGatewaysConcurrentSubmissionAllProcessed) {
    RuntimeConfig config;
    // Comfortably above 2*kPerGateway: every order in this test rests
    // (same side, both gateways -- Bid vs Bid never crosses), so pool
    // exhaustion is a real possibility to avoid here, not something this
    // particular test means to exercise (that's E7_FullIngressRingThrottles
    // and the e7_capacity_exhausted golden tape).
    config.pool_capacity = 1u << 13;
    config.band_base = 0;
    config.tick_size = 1;
    config.num_gateways = 2;
    config.journal_path = std::string(OME_RUNTIME_SCRATCH_DIR) + "/rt_multi_gateway.tape";
    Runtime rt(std::move(config));
    rt.start();

    constexpr int kPerGateway = 2000;
    std::atomic<int> accepted{0};

    auto driver = [&](std::uint32_t gw_idx, std::uint32_t account_base) {
        Gateway& gw = rt.gateway(gw_idx);
        for (int i = 0; i < kPerGateway; ++i) {
            ClientRequest req = MakeNew(static_cast<std::uint64_t>(gw_idx) * 1'000'000 + i, Side::Bid,
                                         100 + (i % 50), 1, account_base);
            if (gw.submit(req).accepted) accepted.fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::thread t0([&] { driver(0, 10); });
    std::thread t1([&] { driver(1, 20); });
    t0.join();
    t1.join();

    WaitForDrain(rt);
    const std::uint64_t journaled_before_shutdown = rt.events_journaled();
    rt.shutdown();

    EXPECT_EQ(accepted.load(), 2 * kPerGateway);
    // Both gateways submit Bids only, so nothing ever crosses (Bid vs Bid
    // never matches) or hits STP -- every accepted New therefore produces
    // exactly one terminal event (an Ack if it rests, a Reject if the pool
    // is ever exhausted; either way, exactly one). A simple, robust way to
    // confirm nothing was silently dropped between "gateway accepted it"
    // and "journal recorded it", regardless of interleaving.
    EXPECT_EQ(journaled_before_shutdown, static_cast<std::uint64_t>(2 * kPerGateway));
}

}  // namespace
