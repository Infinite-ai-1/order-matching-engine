// tapetool: dump/replay/diff inbound and event tapes (CLAUDE.md repo
// layout: "tools/ tape dump/diff, journal replayer, perf run scripts").
//
// Usage:
//   tapetool dump <in.tape>
//   tapetool replay <in.tape> [out_events.tape]   -- prints the FNV-1a hash
//   tapetool verify <in.tape> <expected_hash_hex>  -- exit 0 iff it matches
//   tapetool diff <in.tape> <expected_events.tape> -- turn-by-turn mismatch report
//
// Golden-tape config (band_base=0, tick_size=1, pool capacity 64) is fixed
// here to match how tests/golden/*.tape were generated
// (tools/gen_golden_tapes.cpp) and how tests/golden_test.cpp replays them.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "book.hpp"
#include "tape.hpp"

namespace {

using namespace ome;

constexpr std::uint32_t kGoldenPoolCapacity = 64;
constexpr Ticks kGoldenBandBase = 0;
constexpr Ticks kGoldenTickSize = 1;

const char* EvName(Ev k) {
    switch (k) {
        case Ev::Ack: return "Ack";
        case Ev::Reject: return "Reject";
        case Ev::Trade: return "Trade";
        case Ev::CancelOk: return "CancelOk";
        case Ev::LevelDelta: return "LevelDelta";
        case Ev::Expired: return "Expired";
    }
    return "?";
}

const char* OpName(Op o) {
    switch (o) {
        case Op::New: return "New";
        case Op::Cancel: return "Cancel";
        case Op::Replace: return "Replace";
    }
    return "?";
}

void PrintMsg(std::size_t i, const InboundMsg& m) {
    std::printf("%6zu  %-7s side=%d type=%d price=%lld qty=%lld account=%u client_ref=%llu target_id=%llu\n",
                i, OpName(m.op), static_cast<int>(m.side), static_cast<int>(m.type),
                static_cast<long long>(m.price), static_cast<long long>(m.qty), m.account,
                static_cast<unsigned long long>(m.client_ref), static_cast<unsigned long long>(m.target_id));
}

void PrintEvent(std::size_t i, const EngineEvent& e) {
    std::printf(
        "%6zu  %-9s side=%d reason=%u account=%u id_a=%llu id_b=%llu price=%lld qty=%lld\n", i,
        EvName(e.kind), static_cast<int>(e.side), e.reason, e.account,
        static_cast<unsigned long long>(e.id_a), static_cast<unsigned long long>(e.id_b),
        static_cast<long long>(e.price), static_cast<long long>(e.qty));
}

// STP golden tapes can't carry policy config on the wire (it's OrderBook-
// level, not a message field per CLAUDE.md E3), so golden tapes use a
// fixed convention instead: accounts 0-3 are pre-configured to
// StpPolicy 0-3 (CN/CO/CB/DC) directly, matching the enum's own values.
// gen_golden_tapes.cpp picks accounts accordingly for its STP scenarios.
void ConfigureStpAccounts(OrderBook& book) {
    for (std::uint32_t a = 0; a < 4; ++a) book.set_stp_policy(a, static_cast<StpPolicy>(a));
}

std::vector<EngineEvent> Replay(const std::vector<InboundMsg>& tape) {
    auto events = std::make_unique<EventRing>();
    OrderBook book(kGoldenPoolCapacity, *events, kGoldenBandBase, kGoldenTickSize);
    ConfigureStpAccounts(book);
    std::vector<EngineEvent> out;
    for (const InboundMsg& m : tape) {
        book.on_msg(m);
        EngineEvent ev;
        while (events->try_pop(ev)) out.push_back(ev);
    }
    return out;
}

int CmdDump(const std::string& path) {
    std::vector<InboundMsg> tape;
    if (!ome::tools::read_tape(path, tape)) {
        std::fprintf(stderr, "tapetool: failed to read %s\n", path.c_str());
        return 1;
    }
    for (std::size_t i = 0; i < tape.size(); ++i) PrintMsg(i, tape[i]);
    return 0;
}

int CmdDumpEvents(const std::string& path) {
    std::vector<EngineEvent> tape;
    if (!ome::tools::read_tape(path, tape)) {
        std::fprintf(stderr, "tapetool: failed to read %s\n", path.c_str());
        return 1;
    }
    for (std::size_t i = 0; i < tape.size(); ++i) PrintEvent(i, tape[i]);
    return 0;
}

int CmdReplay(const std::string& in_path, const std::string* out_path) {
    std::vector<InboundMsg> tape;
    if (!ome::tools::read_tape(in_path, tape)) {
        std::fprintf(stderr, "tapetool: failed to read %s\n", in_path.c_str());
        return 1;
    }
    const std::vector<EngineEvent> events = Replay(tape);
    const std::uint64_t hash = ome::tools::fnv1a_event_tape(events);
    std::printf("%zu inbound -> %zu events, fnv1a=%016llx\n", tape.size(), events.size(),
                static_cast<unsigned long long>(hash));
    if (out_path && !ome::tools::write_tape(*out_path, events)) {
        std::fprintf(stderr, "tapetool: failed to write %s\n", out_path->c_str());
        return 1;
    }
    return 0;
}

int CmdVerify(const std::string& in_path, const std::string& expected_hex) {
    std::vector<InboundMsg> tape;
    if (!ome::tools::read_tape(in_path, tape)) {
        std::fprintf(stderr, "tapetool: failed to read %s\n", in_path.c_str());
        return 1;
    }
    const std::vector<EngineEvent> events = Replay(tape);
    const std::uint64_t hash = ome::tools::fnv1a_event_tape(events);
    const std::uint64_t expected = std::strtoull(expected_hex.c_str(), nullptr, 16);
    if (hash != expected) {
        std::fprintf(stderr, "tapetool: hash mismatch: got %016llx, expected %016llx\n",
                     static_cast<unsigned long long>(hash), static_cast<unsigned long long>(expected));
        return 1;
    }
    std::printf("OK %016llx\n", static_cast<unsigned long long>(hash));
    return 0;
}

int CmdDiff(const std::string& in_path, const std::string& expected_path) {
    std::vector<InboundMsg> tape;
    std::vector<EngineEvent> expected;
    if (!ome::tools::read_tape(in_path, tape)) {
        std::fprintf(stderr, "tapetool: failed to read %s\n", in_path.c_str());
        return 1;
    }
    if (!ome::tools::read_tape(expected_path, expected)) {
        std::fprintf(stderr, "tapetool: failed to read %s\n", expected_path.c_str());
        return 1;
    }
    const std::vector<EngineEvent> actual = Replay(tape);

    bool any = false;
    const std::size_t n = std::min(actual.size(), expected.size());
    for (std::size_t i = 0; i < n; ++i) {
        const EngineEvent& a = actual[i];
        const EngineEvent& e = expected[i];
        const bool eq = a.kind == e.kind && a.side == e.side && a.reason == e.reason &&
                        a.account == e.account && a.id_a == e.id_a && a.id_b == e.id_b &&
                        a.price == e.price && a.qty == e.qty;
        if (!eq) {
            any = true;
            std::printf("turn %zu differs:\n  actual:   ", i);
            PrintEvent(i, a);
            std::printf("  expected: ");
            PrintEvent(i, e);
        }
    }
    if (actual.size() != expected.size()) {
        any = true;
        std::printf("event count differs: actual=%zu expected=%zu\n", actual.size(), expected.size());
    }
    if (!any) {
        std::printf("identical (%zu events)\n", actual.size());
        return 0;
    }
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr,
                      "usage:\n"
                      "  tapetool dump <in.tape>\n"
                      "  tapetool dump-events <events.tape>\n"
                      "  tapetool replay <in.tape> [out_events.tape]\n"
                      "  tapetool verify <in.tape> <expected_hash_hex>\n"
                      "  tapetool diff <in.tape> <expected_events.tape>\n");
        return 2;
    }
    const std::string cmd = argv[1];
    const std::string in_path = argv[2];

    if (cmd == "dump" && argc == 3) return CmdDump(in_path);
    if (cmd == "dump-events" && argc == 3) return CmdDumpEvents(in_path);
    if (cmd == "replay" && (argc == 3 || argc == 4)) {
        const std::string out_path = argc == 4 ? argv[3] : std::string();
        return CmdReplay(in_path, argc == 4 ? &out_path : nullptr);
    }
    if (cmd == "verify" && argc == 4) return CmdVerify(in_path, argv[3]);
    if (cmd == "diff" && argc == 4) return CmdDiff(in_path, argv[3]);

    std::fprintf(stderr, "tapetool: bad arguments for '%s'\n", cmd.c_str());
    return 2;
}
