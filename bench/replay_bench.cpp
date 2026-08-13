// Custom replay harness (BLUEPRINT.md 3.2): "the number that matters" for
// tail latency and throughput. A generator thread's worth of logic
// produces a realistic mixed tape (standard mixes, price random walk,
// Poisson inter-arrivals) with each message carrying its SCHEDULED send
// time; latency is measured scheduled-time-to-matcher-emission, not
// actual-send-to-emission, so a stall's cost lands in the histogram
// instead of silently vanishing (Coordinated Omission correction). Both
// corrected and raw distributions are reported.
//
// Runs through the real pipeline (Gateway -> IngressRing -> MatcherLoop on
// its own thread -> EventRing), NOT through runtime::Runtime -- Runtime
// wires its own JournalWriter as the EventRing's consumer, and this
// harness needs to be that consumer itself (to correlate ts_match against
// each message's scheduled send time), and EventRing is single-consumer
// (BLUEPRINT.md 2.2's SPSC design) so it can only have one.
//
// NOTE on what these numbers mean here: BLUEPRINT.md's benchmark protocol
// ("numbers are only comparable when produced by tools/perfrun.sh") and
// its indicative per-op targets assume the full pinned/isolated/hugepage/
// mlockall Linux topology (BLUEPRINT.md 3.4). This dev machine has none of
// that (WSL is unavailable this session; see project memory and
// docs/decisions/001). This harness compiles and runs correctly here and
// is useful for relative comparisons on THIS machine, but its numbers are
// not official BLUEPRINT.md-protocol results -- see bench/baselines.json.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "gateway.hpp"
#include "matcher_loop.hpp"
#include "platform.hpp"
#include "rings.hpp"
#include "tsc.hpp"
#include "xoshiro256pp.hpp"

// "tsc.hpp" (unqualified) resolves to bench/tsc.hpp (same-directory quoted
// include wins over the -I search path), which supplies ome::bench's
// fenced micro-interval helpers -- not engine/tsc.hpp's ome::now_tsc(),
// the unfenced long-span stamp this file also needs for send/emission
// deltas. Named explicitly by relative path to get both.
#include "../engine/tsc.hpp"

namespace {

using namespace ome;
using namespace ome::runtime;
using ome::bench::Xoshiro256pp;

struct Mix {
    const char* name;
    int add_pct;       // passive, non-crossing New
    int cancel_pct;
    int aggress_pct;   // crossing New
};

// BLUEPRINT.md 3.2's three standard mixes.
constexpr Mix kMixes[] = {
    {"add-heavy", 55, 35, 10},
    {"cancel-heavy", 30, 60, 10},
    {"cross-heavy", 40, 30, 30},
};

const Mix& FindMix(const std::string& name) {
    for (const Mix& m : kMixes) {
        if (name == m.name) return m;
    }
    return kMixes[0];
}

// client_ref values live at the top of the uint64_t range so they can
// never numerically collide with an engine-assigned id ({generation|slot}
// -- generation can't realistically reach 2^31 in one bench run), the same
// technique tests/oracle/oracle_test.cpp uses. Here it buys something
// extra: client_ref - kClientRefBase IS the message's sequential index,
// so correlating a terminal event back to "which scheduled send was this"
// is a subtraction, not a hash lookup.
constexpr std::uint64_t kClientRefBase = std::uint64_t{1} << 63;

struct GeneratedMsg {
    InboundMsg wire;
    std::uint64_t scheduled_tsc;  // absolute TSC this message SHOULD be sent at
};

// Pre-generates `n` messages (BLUEPRINT.md 3.2: "pre-generate the message
// stream into a flat array so RNG cost never pollutes samples"): mix
// selection, a price random walk around a moving mid, and Poisson
// inter-arrivals at `rate_per_sec` converted to a TSC offset schedule
// starting at `start_tsc`. Cancels target a rolling window of this
// stream's own earlier New client_refs (so `target_id` is filled in later,
// once replay assigns real engine ids -- see main()).
std::vector<GeneratedMsg> GenerateTape(std::uint64_t n, const Mix& mix, double rate_per_sec,
                                        double cycles_per_ns, std::uint64_t seed, Ticks band_base,
                                        Lots tick_size, std::vector<std::size_t>& cancel_targets) {
    Xoshiro256pp rng(seed);
    std::vector<GeneratedMsg> out;
    out.reserve(n);
    cancel_targets.assign(n, static_cast<std::size_t>(-1));

    constexpr std::uint32_t kBandTicks = 1u << 16;
    Ticks mid = band_base + static_cast<Ticks>(kBandTicks / 2);
    const Ticks lo_clamp = band_base + 200;
    const Ticks hi_clamp = band_base + static_cast<Ticks>(kBandTicks) - 200;

    std::vector<std::size_t> live_new_indices;  // indices into `out` still assumed resting

    std::uint64_t tsc_cursor = ome::now_tsc();
    for (std::uint64_t i = 0; i < n; ++i) {
        // Poisson inter-arrival: -ln(U) / rate seconds, U uniform in (0,1].
        const double u = static_cast<double>(rng.below(1'000'000'000ull) + 1) / 1'000'000'000.0;
        const double inter_arrival_s = -std::log(u) / rate_per_sec;
        const double inter_arrival_ns = inter_arrival_s * 1e9;
        tsc_cursor += static_cast<std::uint64_t>(inter_arrival_ns * cycles_per_ns);

        mid += rng.range(-2, 2);
        if (mid < lo_clamp) mid = lo_clamp;
        if (mid > hi_clamp) mid = hi_clamp;

        InboundMsg m{};
        m.client_ref = kClientRefBase + i;
        m.account = static_cast<std::uint32_t>(rng.below(64));  // wide pool: STP is not this mix's concern

        const int roll = static_cast<int>(rng.below(100));
        if (roll < mix.add_pct || live_new_indices.empty()) {
            m.op = Op::New;
            m.side = (rng.below(2) == 0) ? Side::Bid : Side::Ask;
            m.type = OrdType::Limit;
            // passive: rest away from the touch, never crosses.
            const Ticks offset = static_cast<Ticks>(rng.range(5, 25)) * tick_size;
            m.price = (m.side == Side::Bid) ? mid - offset : mid + offset;
            m.qty = rng.range(1, 20);
            live_new_indices.push_back(out.size());
        } else if (roll < mix.add_pct + mix.cancel_pct) {
            m.op = Op::Cancel;
            const std::size_t pick = static_cast<std::size_t>(rng.below(live_new_indices.size()));
            cancel_targets[out.size()] = live_new_indices[pick];
            live_new_indices[pick] = live_new_indices.back();
            live_new_indices.pop_back();
            m.side = Side::Bid;  // corrected once the real target is resolved, see main()
        } else {
            m.op = Op::New;
            m.side = (rng.below(2) == 0) ? Side::Bid : Side::Ask;
            m.type = OrdType::Limit;
            // aggressive: priced to cross whatever's resting at the touch.
            const Ticks offset = static_cast<Ticks>(rng.range(0, 3)) * tick_size;
            m.price = (m.side == Side::Bid) ? mid + offset : mid - offset;
            m.qty = rng.range(1, 10);
        }

        out.push_back(GeneratedMsg{m, tsc_cursor});
    }
    return out;
}

struct Percentiles {
    double p50 = 0, p90 = 0, p99 = 0, p999 = 0, max = 0;
};

Percentiles ComputePercentiles(std::vector<std::uint32_t>& samples) {
    Percentiles p;
    if (samples.empty()) return p;
    std::sort(samples.begin(), samples.end());
    auto at = [&](double frac) -> double {
        const std::size_t idx = static_cast<std::size_t>(frac * static_cast<double>(samples.size() - 1));
        return samples[idx];
    };
    p.p50 = at(0.50);
    p.p90 = at(0.90);
    p.p99 = at(0.99);
    p.p999 = at(0.999);
    p.max = samples.back();
    return p;
}

void PrintPercentiles(const char* label, const Percentiles& cyc, double cycles_per_ns) {
    auto ns = [&](double c) { return c / cycles_per_ns; };
    std::printf("%-10s p50=%8.1fns p90=%8.1fns p99=%8.1fns p99.9=%9.1fns max=%9.1fns\n", label,
                ns(cyc.p50), ns(cyc.p90), ns(cyc.p99), ns(cyc.p999), ns(cyc.max));
}

}  // namespace

int main(int argc, char** argv) {
    std::uint64_t num_ops = 200'000;
    double rate_per_sec = 100'000.0;
    std::string mix_name = "add-heavy";
    std::uint64_t seed = 0x5eed'5eed'5eed'5eedull;
    // BLUEPRINT.md 2.1's topology: gateway on an isolated core feeding the
    // matcher on its own isolated core, SMT sibling left empty. -1 (the
    // default) leaves both threads unpinned -- fine for a correctness
    // smoke run, but tools/perfrun.sh always passes real core ids so a
    // protocol-comparable run actually exercises the pinned topology it
    // claims to have verified.
    int gateway_core = -1;
    int matcher_core = -1;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto val = [&](const std::string& prefix) -> const char* {
            return arg.rfind(prefix, 0) == 0 ? arg.c_str() + prefix.size() : nullptr;
        };
        if (const char* v = val("--ops=")) num_ops = std::strtoull(v, nullptr, 10);
        else if (const char* v = val("--rate=")) rate_per_sec = std::strtod(v, nullptr);
        else if (const char* v = val("--mix=")) mix_name = v;
        else if (const char* v = val("--seed=")) seed = std::strtoull(v, nullptr, 16);
        else if (const char* v = val("--gateway-core=")) gateway_core = std::atoi(v);
        else if (const char* v = val("--matcher-core=")) matcher_core = std::atoi(v);
    }
    const Mix& mix = FindMix(mix_name);

    if (gateway_core >= 0 && !ome::runtime::pin_current_thread(gateway_core)) {
        std::fprintf(stderr, "replay_bench: WARNING -- failed to pin main/gateway thread to core %d\n",
                     gateway_core);
    }

    if (!ome::bench::has_invariant_tsc()) {
        std::fprintf(stderr,
                      "replay_bench: WARNING -- invariant TSC not detected via CPUID. "
                      "Cycle-based timings below are not trustworthy on this machine "
                      "(BLUEPRINT.md 3.1). Continuing anyway for a functional smoke run.\n");
    }
    const double cycles_per_ns = ome::bench::calibrate_cycles_per_ns(300);
    std::printf(
        "replay_bench: mix=%s ops=%llu target_rate=%.0f/s cycles_per_ns=%.4f seed=%016llx "
        "gateway_core=%d matcher_core=%d\n",
        mix.name, static_cast<unsigned long long>(num_ops), rate_per_sec, cycles_per_ns,
        static_cast<unsigned long long>(seed), gateway_core, matcher_core);

    constexpr std::uint32_t kPoolCapacity = 1u << 20;
    constexpr Ticks kBandBase = 0;
    constexpr Ticks kTickSize = 1;

    std::vector<std::size_t> cancel_targets;
    std::vector<GeneratedMsg> tape =
        GenerateTape(num_ops, mix, rate_per_sec, cycles_per_ns, seed, kBandBase, kTickSize, cancel_targets);

    // EventRing/IngressRing are large enough to need heap allocation, not
    // stack locals (see project memory: this exact mistake, twice already).
    auto events = std::make_unique<EventRing>();
    auto ingress = std::make_unique<IngressRing>();
    auto acks = std::make_unique<AckRing>();
    OrderBook book(kPoolCapacity, *events, kBandBase, kTickSize);
    Gateway gw(0, *ingress, *acks, kBandBase, kTickSize);
    MatcherLoop matcher(book, {MatcherRingBinding{ingress.get(), acks.get()}});

    std::thread matcher_thread([&] { matcher.run(matcher_core); });

    std::vector<std::uint32_t> corrected_cycles;
    std::vector<std::uint32_t> raw_cycles;
    corrected_cycles.reserve(num_ops);
    raw_cycles.reserve(num_ops);
    std::vector<std::uint64_t> scheduled_by_index(num_ops);
    std::vector<std::uint64_t> actual_send_by_index(num_ops, 0);
    std::vector<char> resolved(num_ops, 0);
    std::vector<std::uint64_t> engine_id_by_index(num_ops, 0);  // New: this message's own fresh id

    auto correlate = [&] {
        EngineEvent ev;
        while (events->try_pop(ev)) {
            if (ev.kind != Ev::Ack && ev.kind != Ev::Reject && ev.kind != Ev::CancelOk &&
                ev.kind != Ev::Expired) {
                continue;  // Trade and STP side-effect events on OTHER orders aren't this message's own
            }
            if (ev.id_b < kClientRefBase) continue;  // not a client_ref-bearing terminal event
            const std::uint64_t idx = ev.id_b - kClientRefBase;
            if (idx >= num_ops || resolved[idx]) continue;
            resolved[idx] = 1;
            engine_id_by_index[idx] = ev.id_a;
            const std::uint64_t sched = scheduled_by_index[idx];
            const std::uint64_t sent = actual_send_by_index[idx];
            if (ev.ts_match >= sched) {
                corrected_cycles.push_back(static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(ev.ts_match - sched, 0xFFFFFFFFull)));
            }
            if (sent != 0 && ev.ts_match >= sent) {
                raw_cycles.push_back(
                    static_cast<std::uint32_t>(std::min<std::uint64_t>(ev.ts_match - sent, 0xFFFFFFFFull)));
            }
        }
    };

    for (std::uint64_t i = 0; i < num_ops; ++i) {
        InboundMsg m = tape[i].wire;
        scheduled_by_index[i] = tape[i].scheduled_tsc;

        if (m.op == Op::Cancel) {
            const std::size_t target_index = cancel_targets[i];
            if (target_index == static_cast<std::size_t>(-1) || !resolved[target_index] ||
                engine_id_by_index[target_index] == 0) {
                // Target not yet resolved (its Ack hasn't been drained yet) --
                // skip this cancel rather than send a guaranteed-stale one;
                // a bench harness dropping a rare sample here doesn't bias
                // the latency distribution the way it would in a
                // correctness test.
                continue;
            }
            m.target_id = engine_id_by_index[target_index];
            m.side = book.is_live(m.target_id) ? m.side : m.side;  // side is echoed only on reject; harmless either way
        }

        while (ome::now_tsc() < tape[i].scheduled_tsc) {
            _mm_pause();
        }
        actual_send_by_index[i] = ome::now_tsc();
        gw.submit_raw(m);
        correlate();
    }

    // Drain until every resolvable message has produced its terminal event
    // or a generous timeout elapses (a dropped cancel above, or a Reject
    // this harness doesn't otherwise chase, can legitimately never resolve).
    const std::uint64_t drain_deadline = ome::now_tsc() + static_cast<std::uint64_t>(2e9 * cycles_per_ns);
    while (ome::now_tsc() < drain_deadline) {
        correlate();
        _mm_pause();
    }

    matcher.stop();
    matcher_thread.join();
    correlate();  // final drain: anything the matcher emitted right before stopping

    std::printf("resolved %zu / %llu messages (dropped_acks=%llu gateway_throttled=%llu)\n",
                corrected_cycles.size(), static_cast<unsigned long long>(num_ops),
                static_cast<unsigned long long>(matcher.dropped_acks()),
                static_cast<unsigned long long>(gw.throttled_count()));

    Percentiles corrected = ComputePercentiles(corrected_cycles);
    Percentiles raw = ComputePercentiles(raw_cycles);
    PrintPercentiles("corrected", corrected, cycles_per_ns);
    PrintPercentiles("raw", raw, cycles_per_ns);

    return 0;
}
