// Full-system end-to-end verification: all four BLUEPRINT.md 2.1 threads
// (gateway-role submitter, matcher, journal writer, MD publisher) driven
// together through a real Runtime, under both a light "smoke" flow and a
// heavier concurrent "stress" flow, with post-run correctness checked via
// the same invariant suite the oracle differential test uses plus the M5
// shadow-book-equals-matcher-book check.
//
// TSan itself remains unavailable in this toolchain (see project memory /
// docs/decisions/001's precedent) -- this is not a substitute for it, but
// it IS genuine concurrent, multi-threaded, cross-ring traffic under real
// std::thread scheduling, not a synchronous/single-threaded simulation.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "gateway.hpp"
#include "invariants.hpp"
#include "runtime.hpp"

namespace {

using namespace ome;
using namespace ome::runtime;

// Polls until BOTH the journal and the MD publisher stop making progress
// for several consecutive short checks, or a generous timeout elapses.
// Reading events_journaled()/publisher().events_processed() from the test
// thread is race-free (both are relaxed atomics -- see JournalWriter and
// md::Publisher), unlike reading the shadow ladder or book state directly,
// which must only happen after shutdown() has joined every thread.
void WaitForDrain(Runtime& rt) {
    std::uint64_t last_journal = rt.events_journaled();
    std::uint64_t last_md = rt.publisher().events_processed();
    int stable = 0;
    for (int i = 0; i < 5000 && stable < 5; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const std::uint64_t now_journal = rt.events_journaled();
        const std::uint64_t now_md = rt.publisher().events_processed();
        if (now_journal == last_journal && now_md == last_md) {
            ++stable;
        } else {
            stable = 0;
            last_journal = now_journal;
            last_md = now_md;
        }
    }
}

// Full-band, both-sides pass over the real book: every occupied level
// obeys the invariant suite (CLAUDE.md testing doctrine item 1), and the
// MD shadow ladder's aggregate matches the real book's at every level
// (M5 DoD, now checked after genuine concurrent multi-thread traffic
// rather than only synchronous poll_once() replay as in tests/md_test.cpp).
void VerifyFullSystemConsistency(const Runtime& rt) {
    const OrderBook& book = rt.book();
    EXPECT_TRUE(ome::testing::check_not_crossed(book));
    EXPECT_TRUE(ome::testing::check_bitmap_full(book));

    for (std::uint32_t idx = 0; idx < OrderBook::band_ticks(); ++idx) {
        const Ticks px = static_cast<Ticks>(idx);
        for (Side s : {Side::Bid, Side::Ask}) {
            if (book.level_bit_set(s, px)) {
                ASSERT_TRUE(ome::testing::check_level(book, s, px)) << "side=" << static_cast<int>(s)
                                                                      << " price=" << px;
            }
            ASSERT_EQ(rt.publisher().shadow().total_qty_at(s, px), book.level_at(s, px).total_qty)
                << "MD shadow diverged from matcher book: side=" << static_cast<int>(s) << " price=" << px;
        }
    }
    EXPECT_EQ(rt.publisher().shadow().best_price(Side::Bid), book.best_price(Side::Bid));
    EXPECT_EQ(rt.publisher().shadow().best_price(Side::Ask), book.best_price(Side::Ask));
}

// --- Smoke: light, fast, always-run sanity that the full pipeline starts,
// processes a modest realistic mixed flow through TWO gateways from one
// submitter thread, and shuts down clean with a fully consistent final
// state across matcher/journal/MD. ------------------------------------

TEST(EndToEnd, SmokeAllFourThreadsProcessAMixedFlowCorrectly) {
    RuntimeConfig config;
    config.pool_capacity = 1u << 14;
    config.band_base = 0;
    config.tick_size = 1;
    config.num_gateways = 2;
    config.journal_path = std::string(OME_RUNTIME_SCRATCH_DIR) + "/e2e_smoke_journal.tape";

    Runtime rt(std::move(config));
    for (std::uint32_t a = 0; a < 4; ++a) rt.set_stp_policy(a, static_cast<StpPolicy>(a));
    rt.start();

    std::mt19937_64 rng(42);
    std::vector<std::uint64_t> live_refs[2];
    Ticks mid = 30'000;
    constexpr int kOps = 4000;
    std::uint64_t accepted = 0;

    for (int i = 0; i < kOps; ++i) {
        const int g = static_cast<int>(rng() % 2);
        Gateway& gw = rt.gateway(g);

        mid += static_cast<Ticks>(static_cast<std::int64_t>(rng() % 5) - 2);
        if (mid < 200) mid = 200;
        if (mid > 65000) mid = 65000;

        ClientRequest req{};
        req.client_ref = (static_cast<std::uint64_t>(g) << 32) | static_cast<std::uint64_t>(i);
        req.account = static_cast<std::uint32_t>(g);

        if (rng() % 100 < 70 || live_refs[g].empty()) {
            req.op = Op::New;
            req.side = (rng() % 2 == 0) ? Side::Bid : Side::Ask;
            req.type = OrdType::Limit;
            const Ticks offset = static_cast<Ticks>(5 + rng() % 20);
            req.price = (req.side == Side::Bid) ? mid - offset : mid + offset;
            req.qty = static_cast<Lots>(1 + rng() % 20);
            const SubmitResult r = gw.submit(req);
            if (r.accepted) {
                live_refs[g].push_back(req.client_ref);
                ++accepted;
            }
        } else {
            req.op = Op::Cancel;
            const std::size_t idx = rng() % live_refs[g].size();
            req.client_ref = live_refs[g][idx];
            live_refs[g][idx] = live_refs[g].back();
            live_refs[g].pop_back();
            gw.submit(req);  // may legitimately reject UnknownOrder if already filled
        }
    }

    WaitForDrain(rt);
    rt.shutdown();

    std::printf("[e2e smoke] accepted=%llu journaled=%llu dropped_acks=%llu\n",
                static_cast<unsigned long long>(accepted),
                static_cast<unsigned long long>(rt.events_journaled()),
                static_cast<unsigned long long>(rt.dropped_acks()));

    EXPECT_GT(accepted, 0u);
    EXPECT_GT(rt.events_journaled(), 0u);
    // dropped_acks is a graceful, counted-not-fatal condition (CLAUDE.md
    // E7): under real contention it can legitimately be nonzero, so this
    // is reported above, not asserted to be zero -- that would make a
    // stress-flavored test flaky over a condition the system is designed
    // to tolerate, not a correctness bug.
    VerifyFullSystemConsistency(rt);
}

// --- Stress: heavier concurrent load, FOUR gateways each driven by its
// OWN submitter thread racing against the matcher's round-robin poll --
// genuine cross-thread contention, not sequential multi-gateway use, on
// top of the same journal + MD threads the smoke test exercises. -------

TEST(EndToEnd, StressSustainedConcurrentLoadAcrossAllFourThreads) {
    constexpr int kGateways = 4;
    constexpr std::uint64_t kOpsPerGateway = 25'000;  // 100,000 total

    RuntimeConfig config;
    config.pool_capacity = 1u << 19;
    config.band_base = 0;
    config.tick_size = 1;
    config.num_gateways = kGateways;
    config.journal_path = std::string(OME_RUNTIME_SCRATCH_DIR) + "/e2e_stress_journal.tape";

    Runtime rt(std::move(config));
    for (std::uint32_t a = 0; a < kGateways; ++a) rt.set_stp_policy(a, static_cast<StpPolicy>(a));
    rt.start();

    std::atomic<std::uint64_t> total_accepted{0};
    std::vector<std::thread> submitters;
    submitters.reserve(kGateways);

    const auto start_time = std::chrono::steady_clock::now();
    for (int g = 0; g < kGateways; ++g) {
        submitters.emplace_back([&, g] {
            Gateway& gw = rt.gateway(static_cast<std::uint32_t>(g));
            std::mt19937_64 rng(1000 + static_cast<std::uint64_t>(g));
            std::vector<std::uint64_t> live_refs;
            Ticks mid = 30'000;

            for (std::uint64_t i = 0; i < kOpsPerGateway; ++i) {
                mid += static_cast<Ticks>(static_cast<std::int64_t>(rng() % 5) - 2);
                if (mid < 200) mid = 200;
                if (mid > 65000) mid = 65000;

                ClientRequest req{};
                req.client_ref = (static_cast<std::uint64_t>(g) << 48) | i;
                req.account = static_cast<std::uint32_t>(g);

                if (rng() % 100 < 70 || live_refs.empty()) {
                    req.op = Op::New;
                    req.side = (rng() % 2 == 0) ? Side::Bid : Side::Ask;
                    req.type = OrdType::Limit;
                    const Ticks offset = static_cast<Ticks>(5 + rng() % 20);
                    req.price = (req.side == Side::Bid) ? mid - offset : mid + offset;
                    req.qty = static_cast<Lots>(1 + rng() % 20);
                    const SubmitResult r = gw.submit(req);
                    if (r.accepted) {
                        live_refs.push_back(req.client_ref);
                        total_accepted.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    req.op = Op::Cancel;
                    const std::size_t idx = rng() % live_refs.size();
                    req.client_ref = live_refs[idx];
                    live_refs[idx] = live_refs.back();
                    live_refs.pop_back();
                    gw.submit(req);
                }
            }
        });
    }
    for (std::thread& t : submitters) t.join();
    const auto submit_done_time = std::chrono::steady_clock::now();

    WaitForDrain(rt);
    const auto drain_done_time = std::chrono::steady_clock::now();
    rt.shutdown();

    const double submit_ms =
        std::chrono::duration<double, std::milli>(submit_done_time - start_time).count();
    const double drain_ms =
        std::chrono::duration<double, std::milli>(drain_done_time - submit_done_time).count();
    std::printf(
        "[e2e stress] gateways=%d ops/gw=%llu accepted=%llu journaled=%llu dropped_acks=%llu "
        "submit_wall=%.1fms drain_wall=%.1fms\n",
        kGateways, static_cast<unsigned long long>(kOpsPerGateway),
        static_cast<unsigned long long>(total_accepted.load()),
        static_cast<unsigned long long>(rt.events_journaled()),
        static_cast<unsigned long long>(rt.dropped_acks()), submit_ms, drain_ms);

    EXPECT_GT(total_accepted.load(), 0u);
    EXPECT_GT(rt.events_journaled(), 0u);
    // See the smoke test's comment: dropped_acks is graceful/tolerated
    // under contention (CLAUDE.md E7), reported above rather than asserted
    // to be zero.
    VerifyFullSystemConsistency(rt);
}

}  // namespace
