// matchd: the runtime binary (CLAUDE.md repo layout). Wires up a real
// Runtime (gateway + matcher + journal threads over genuine SPSC rings)
// and runs a small built-in demonstration flow -- v1 has no real network
// client transport yet ("sim clients" per BLUEPRINT.md 2.1), so this is a
// minimal smoke demonstration that the pipeline works end to end, not a
// production entry point.

#include <chrono>
#include <cstdio>
#include <thread>
#include <utility>

#include "gateway.hpp"
#include "runtime.hpp"

int main() {
    using namespace ome;
    using namespace ome::runtime;

    RuntimeConfig config;
    config.pool_capacity = 1u << 16;
    config.band_base = 0;
    config.tick_size = 1;
    config.num_gateways = 1;
    config.journal_path = "matchd_journal.tape";
    // Unpinned by default: real core numbers are deployment-specific (see
    // runtime/platform.hpp for the Linux-vs-Windows pinning story). A real
    // deployment would set these from a topology config, not hardcode
    // BLUEPRINT.md's illustrative core numbers here.
    config.matcher_core = -1;
    config.journal_core = -1;
    config.md_core = -1;

    Runtime rt(std::move(config));
    rt.start();

    Gateway& gw = rt.gateway(0);

    ClientRequest ask{};
    ask.client_ref = 1;
    ask.side = Side::Ask;
    ask.type = OrdType::Limit;
    ask.price = 100;
    ask.qty = 10;
    ask.account = 1;
    const SubmitResult r1 = gw.submit(ask);
    std::printf("submit ask:    accepted=%d reason=%u\n", r1.accepted ? 1 : 0,
                static_cast<unsigned>(r1.reason));

    ClientRequest bid{};
    bid.client_ref = 2;
    bid.side = Side::Bid;
    bid.type = OrdType::Limit;
    bid.price = 100;
    bid.qty = 4;
    bid.account = 2;
    const SubmitResult r2 = gw.submit(bid);
    std::printf("submit bid:    accepted=%d reason=%u\n", r2.accepted ? 1 : 0,
                static_cast<unsigned>(r2.reason));

    // Bounded wait for the matcher/journal threads to process and journal
    // the handful of demo messages above -- fine for a one-shot demo
    // binary; not a pattern to copy onto any latency-sensitive path.
    for (int i = 0; i < 200 && rt.events_journaled() < 3; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    // The MD publisher thread drains an independent ring from the journal
    // (BLUEPRINT.md 2.1's separate --M-> / --R-> egress arrows), so it can
    // lag or lead the journal count above -- wait for its shadow ladder to
    // reach the expected converged state too: ask@100 rested 10, the
    // bid@100x4 above partially crossed it, so 6 should remain.
    for (int i = 0; i < 200 && rt.publisher().shadow().total_qty_at(Side::Ask, 100) != 6; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    std::printf("events journaled=%llu dropped_acks=%llu gateway_throttled=%llu\n",
                static_cast<unsigned long long>(rt.events_journaled()),
                static_cast<unsigned long long>(rt.dropped_acks()),
                static_cast<unsigned long long>(gw.throttled_count()));
    std::printf("MD shadow book: ask@100 qty=%lld (matcher book: %lld) -- L2/L3 pipeline live\n",
                static_cast<long long>(rt.publisher().shadow().total_qty_at(Side::Ask, 100)),
                static_cast<long long>(rt.book().level_at(Side::Ask, 100).total_qty));

    rt.shutdown();
    return 0;
}
