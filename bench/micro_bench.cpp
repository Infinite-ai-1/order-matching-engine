// Google Benchmark micro suite (BLUEPRINT.md 3.2): "what does one
// add_order cost against a book in state X". Good for regressions and A/B
// on data-structure changes -- not adequate for tails (see
// bench/replay_bench.cpp for that).
//
// Fixture rules per BLUEPRINT.md 3.2: seed the book OUTSIDE the timed
// loop, pre-generate the message stream so RNG cost never pollutes
// samples, and cycle cancels/sweeps over pre-planted state. Where an
// iteration would otherwise consume state the next iteration needs (a
// cancel removes an order; a sweep drains a level), replenishment happens
// under PauseTiming()/ResumeTiming() -- Google Benchmark's own idiom for
// keeping setup-between-iterations out of the measured region -- rather
// than inside the timed body.
//
// NOTE on what these numbers mean here: BLUEPRINT.md's benchmark protocol
// ("Numbers are only comparable when produced by tools/perfrun.sh") and
// its indicative per-op targets assume the full pinned/isolated/hugepage/
// mlockall Linux topology. This dev machine has none of that (WSL is
// unavailable this session; see project memory). These benchmarks compile
// and run correctly here and are useful for relative A/B comparisons on
// THIS machine, but are not official BLUEPRINT.md-protocol numbers.

#include <cstdint>
#include <memory>
#include <vector>

#include <benchmark/benchmark.h>

#include "book.hpp"

namespace {

using namespace ome;

constexpr std::uint32_t kPoolCapacity = 1u << 20;
constexpr Ticks kBandBase = 0;
constexpr Ticks kTickSize = 1;
constexpr Ticks kMid = 30'000;  // well inside the band, away from both edges

// EventRing is ~4 MiB: the fixture (and hence this) must be heap-allocated,
// never a stack local (default thread stacks can't hold it -- see project
// memory on this exact mistake being made twice already this project).
struct EngineFixture {
    EventRing events;
    OrderBook book{kPoolCapacity, events, kBandBase, kTickSize};

    // Drains whatever the last on_msg() produced. A benchmark can run
    // millions of iterations; EventRing must never be allowed to fill.
    void drain() noexcept {
        EngineEvent ev;
        while (events.try_pop(ev)) {
            // discarded: this suite measures matching cost, not egress
        }
    }
};

InboundMsg NewMsg(std::uint64_t client_ref, Side side, Ticks price, Lots qty,
                   std::uint32_t account) {
    InboundMsg m{};
    m.client_ref = client_ref;
    m.price = price;
    m.qty = qty;
    m.account = account;
    m.op = Op::New;
    m.side = side;
    m.type = OrdType::Limit;
    return m;
}

InboundMsg CancelMsg(std::uint64_t client_ref, std::uint64_t target_id, Side side,
                      std::uint32_t account) {
    InboundMsg m{};
    m.client_ref = client_ref;
    m.target_id = target_id;
    m.account = account;
    m.op = Op::Cancel;
    m.side = side;
    return m;
}

// Rests `count` non-crossing bids spread across `count` distinct price
// levels below kMid, and `count` non-crossing asks above kMid -- a "book
// warm" starting state (BLUEPRINT.md 3.2) touched by every benchmark below.
void SeedBook(EngineFixture& f, int count, std::uint64_t& client_ref) {
    for (int i = 0; i < count; ++i) {
        f.book.on_msg(NewMsg(client_ref++, Side::Bid, kMid - 100 - i, 10, 1));
        f.book.on_msg(NewMsg(client_ref++, Side::Ask, kMid + 100 + i, 10, 1));
    }
    f.drain();
}

// add_passive: inserts at an already-occupied level (D1's steady-state
// fast path), never crosses (own side only touches resting same-side
// liquidity below the seeded range, opposite side is far away).
void BM_AddPassive(benchmark::State& st) {
    auto f = std::make_unique<EngineFixture>();
    std::uint64_t client_ref = 1;
    SeedBook(*f, 64, client_ref);

    // Unlike the other benchmarks below, a plain insert has no natural
    // per-iteration replenishment step to piggyback bookkeeping on, but it
    // still needs two things kept bounded regardless of how many
    // iterations Google Benchmark decides to run: EventRing (fixed 65536
    // capacity -- WILL overflow) and OrderPool (fixed kPoolCapacity --
    // WILL exhaust, silently turning "insert" into "insert, rejected for
    // Capacity" partway through and skewing the measurement). Periodically
    // (excluded from timing via Pause/ResumeTiming) drain the ring and
    // cancel a rolling window of this benchmark's own previously-inserted
    // orders, so resting depth at this level stays bounded instead of
    // growing for the lifetime of the run.
    std::vector<std::uint64_t> pending_ids;
    std::vector<std::uint64_t> to_cancel;
    std::uint64_t i = 0;
    for (auto _ : st) {
        f->book.on_msg(NewMsg(client_ref++, Side::Bid, kMid - 100, 1, 1));
        benchmark::ClobberMemory();
        if (++i % 1000 == 0) {
            st.PauseTiming();
            EngineEvent ev;
            while (f->events.try_pop(ev)) {
                if (ev.kind == Ev::Ack) pending_ids.push_back(ev.id_a);
            }
            for (std::uint64_t id : to_cancel) {
                f->book.on_msg(CancelMsg(client_ref++, id, Side::Bid, 1));
            }
            f->drain();
            to_cancel = std::move(pending_ids);
            pending_ids.clear();
            st.ResumeTiming();
        }
    }
    f->drain();
    st.SetItemsProcessed(st.iterations());
}
BENCHMARK(BM_AddPassive);

// cancel: cancels a live resting order. Replenished (new rest, same
// price) between measured iterations under PauseTiming so the cancel path
// alone is what's timed, not cancel+replenish.
void BM_CancelRandom(benchmark::State& st) {
    auto f = std::make_unique<EngineFixture>();
    std::uint64_t client_ref = 1;
    SeedBook(*f, 64, client_ref);

    // Rests one order and returns the real engine id from its Ack (ids are
    // {generation|slot} per BLUEPRINT.md [D3] -- not derivable from
    // client_ref, must be read back from the event it produced).
    auto plant = [&]() -> std::uint64_t {
        f->book.on_msg(NewMsg(client_ref++, Side::Bid, kMid - 200, 1, 1));
        std::uint64_t id = 0;
        EngineEvent ev;
        while (f->events.try_pop(ev)) {
            if (ev.kind == Ev::Ack) id = ev.id_a;
        }
        return id;
    };
    std::uint64_t live_id = plant();

    for (auto _ : st) {
        f->book.on_msg(CancelMsg(client_ref++, live_id, Side::Bid, 1));
        benchmark::ClobberMemory();
        st.PauseTiming();
        f->drain();
        live_id = plant();
        st.ResumeTiming();
    }
    f->drain();
    st.SetItemsProcessed(st.iterations());
}
BENCHMARK(BM_CancelRandom);

// cross_1lvl: a small aggressive order that fully consumes the head of one
// resting level in a single fill, isolating the single-level cross path.
void BM_Cross1Level(benchmark::State& st) {
    auto f = std::make_unique<EngineFixture>();
    std::uint64_t client_ref = 1;
    SeedBook(*f, 64, client_ref);

    auto plant_ask = [&]() {
        f->book.on_msg(NewMsg(client_ref++, Side::Ask, kMid, 1, 1));
        f->drain();
    };
    plant_ask();

    for (auto _ : st) {
        f->book.on_msg(NewMsg(client_ref++, Side::Bid, kMid, 1, 2));
        benchmark::ClobberMemory();
        st.PauseTiming();
        f->drain();
        plant_ask();
        st.ResumeTiming();
    }
    f->drain();
    st.SetItemsProcessed(st.iterations());
}
BENCHMARK(BM_Cross1Level);

// sweep_3lvl: an aggressive order that sweeps three distinct ask levels
// completely (BLUEPRINT.md op class "sweep_3lvl").
void BM_AggressiveSweep3Levels(benchmark::State& st) {
    auto f = std::make_unique<EngineFixture>();
    std::uint64_t client_ref = 1;
    SeedBook(*f, 64, client_ref);

    auto plant_three_levels = [&]() {
        f->book.on_msg(NewMsg(client_ref++, Side::Ask, kMid, 1, 1));
        f->book.on_msg(NewMsg(client_ref++, Side::Ask, kMid + 1, 1, 1));
        f->book.on_msg(NewMsg(client_ref++, Side::Ask, kMid + 2, 1, 1));
        f->drain();
    };
    plant_three_levels();

    for (auto _ : st) {
        f->book.on_msg(NewMsg(client_ref++, Side::Bid, kMid + 2, 3, 2));
        benchmark::ClobberMemory();
        st.PauseTiming();
        f->drain();
        plant_three_levels();
        st.ResumeTiming();
    }
    f->drain();
    st.SetItemsProcessed(st.iterations());
}
BENCHMARK(BM_AggressiveSweep3Levels);

}  // namespace

BENCHMARK_MAIN();
