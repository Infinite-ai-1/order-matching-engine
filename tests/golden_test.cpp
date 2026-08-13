// Golden tape suite (CLAUDE.md testing doctrine item 3): each checked-in
// tape in tests/golden/ replays to a byte-identical event tape, verified by
// comparing its FNV-1a hash (hard constraint #5: determinism) against a
// checked-in expected value. Regenerate tapes via tools/gen_golden_tapes.cpp
// and refresh the hashes below via `tapetool replay <tape>` if the engine's
// intentional behavior ever changes.
//
// OME_GOLDEN_DIR is injected by CMake as an absolute path (tests/golden/):
// ctest runs test binaries from their own build directory, not the repo
// root, so a relative path wouldn't resolve.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "book.hpp"
#include "golden_tapes.hpp"
#include "tape.hpp"

namespace {

using namespace ome;
using ome::testing::kGoldenTapes;

std::vector<EngineEvent> Replay(const std::vector<InboundMsg>& tape) {
    auto events = std::make_unique<EventRing>();
    OrderBook book(/*pool_capacity=*/64, *events, /*band_base=*/0, /*tick_size=*/1);
    // Fixed convention for golden tapes needing non-default STP policy
    // (see tools/gen_golden_tapes.cpp): accounts 0-3 -> StpPolicy 0-3.
    for (std::uint32_t a = 0; a < 4; ++a) book.set_stp_policy(a, static_cast<StpPolicy>(a));

    std::vector<EngineEvent> out;
    for (const InboundMsg& m : tape) {
        book.on_msg(m);
        EngineEvent ev;
        while (events->try_pop(ev)) out.push_back(ev);
    }
    return out;
}

// Looks up the expected hash in the shared table (tests/golden_tapes.hpp)
// by name, so this file and runtime_test.cpp can never hardcode two
// copies that silently drift apart.
std::uint64_t ExpectedHashFor(const std::string& name) {
    for (const auto& tape : kGoldenTapes) {
        if (name == tape.name) return tape.expected_hash;
    }
    ADD_FAILURE() << "no expected hash registered for golden tape: " << name;
    return 0;
}

void CheckGoldenTape(const std::string& name) {
    const std::string path = std::string(OME_GOLDEN_DIR) + "/" + name;
    std::vector<InboundMsg> tape;
    ASSERT_TRUE(ome::tools::read_tape(path, tape)) << "failed to read " << path;

    const std::vector<EngineEvent> events = Replay(tape);
    const std::uint64_t hash = ome::tools::fnv1a_event_tape(events);
    EXPECT_EQ(hash, ExpectedHashFor(name))
        << name << ": event tape hash mismatch (" << events.size() << " events) -- run `tapetool diff "
        << path << " <expected_events.tape>` for a turn-by-turn explanation";
}

// clang-format off
TEST(GoldenTapes, E1_PartialMaker)        { CheckGoldenTape("e1_partial_maker.tape"); }
TEST(GoldenTapes, E2_Sweep3Levels)        { CheckGoldenTape("e2_sweep_3_levels.tape"); }
TEST(GoldenTapes, E2_MarketEmptiesBook)   { CheckGoldenTape("e2_market_empties_book.tape"); }
TEST(GoldenTapes, E3_StpCancelNewest)     { CheckGoldenTape("e3_stp_cancel_newest.tape"); }
TEST(GoldenTapes, E3_StpCancelOldest)     { CheckGoldenTape("e3_stp_cancel_oldest.tape"); }
TEST(GoldenTapes, E3_StpCancelBoth)       { CheckGoldenTape("e3_stp_cancel_both.tape"); }
TEST(GoldenTapes, E3_StpDecrementCancel)  { CheckGoldenTape("e3_stp_decrement_cancel.tape"); }
TEST(GoldenTapes, E4_OutOfBand)           { CheckGoldenTape("e4_out_of_band.tape"); }
TEST(GoldenTapes, E5_CancelEdgeCases)     { CheckGoldenTape("e5_cancel_edge_cases.tape"); }
TEST(GoldenTapes, E6_ReplaceShapes)       { CheckGoldenTape("e6_replace_shapes.tape"); }
TEST(GoldenTapes, E7_CapacityExhausted)   { CheckGoldenTape("e7_capacity_exhausted.tape"); }
TEST(GoldenTapes, E8_EmptyBookMarket)     { CheckGoldenTape("e8_empty_book_market.tape"); }
TEST(GoldenTapes, E9_MalformedQty)        { CheckGoldenTape("e9_malformed_qty.tape"); }
// clang-format on

}  // namespace
