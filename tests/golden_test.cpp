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
#include "tape.hpp"

namespace {

using namespace ome;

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

void CheckGoldenTape(const std::string& name, std::uint64_t expected_hash) {
    const std::string path = std::string(OME_GOLDEN_DIR) + "/" + name;
    std::vector<InboundMsg> tape;
    ASSERT_TRUE(ome::tools::read_tape(path, tape)) << "failed to read " << path;

    const std::vector<EngineEvent> events = Replay(tape);
    const std::uint64_t hash = ome::tools::fnv1a_tape(events);
    EXPECT_EQ(hash, expected_hash) << name << ": event tape hash mismatch (" << events.size()
                                    << " events) -- run `tapetool diff " << path
                                    << " <expected_events.tape>` for a turn-by-turn explanation";
}

// clang-format off
TEST(GoldenTapes, E1_PartialMaker)        { CheckGoldenTape("e1_partial_maker.tape",        0xb9884ca757929011ull); }
TEST(GoldenTapes, E2_Sweep3Levels)        { CheckGoldenTape("e2_sweep_3_levels.tape",        0xa98cbda839a9c54bull); }
TEST(GoldenTapes, E2_MarketEmptiesBook)   { CheckGoldenTape("e2_market_empties_book.tape",   0x1782ab489745ac3cull); }
TEST(GoldenTapes, E3_StpCancelNewest)     { CheckGoldenTape("e3_stp_cancel_newest.tape",     0x2cc08797968c2baeull); }
TEST(GoldenTapes, E3_StpCancelOldest)     { CheckGoldenTape("e3_stp_cancel_oldest.tape",     0x668492ed3d26cd16ull); }
TEST(GoldenTapes, E3_StpCancelBoth)       { CheckGoldenTape("e3_stp_cancel_both.tape",       0xc648a414e40ece33ull); }
TEST(GoldenTapes, E3_StpDecrementCancel)  { CheckGoldenTape("e3_stp_decrement_cancel.tape",  0xe040ec29c940318full); }
TEST(GoldenTapes, E4_OutOfBand)           { CheckGoldenTape("e4_out_of_band.tape",           0xb6a368527fb3c746ull); }
TEST(GoldenTapes, E5_CancelEdgeCases)     { CheckGoldenTape("e5_cancel_edge_cases.tape",     0x0bc45abc834a44f0ull); }
TEST(GoldenTapes, E6_ReplaceShapes)       { CheckGoldenTape("e6_replace_shapes.tape",        0x78051ac4fcec0fd9ull); }
TEST(GoldenTapes, E7_CapacityExhausted)   { CheckGoldenTape("e7_capacity_exhausted.tape",    0x404ce3bfe3e2f04eull); }
TEST(GoldenTapes, E8_EmptyBookMarket)     { CheckGoldenTape("e8_empty_book_market.tape",     0x96800a85b2db985cull); }
TEST(GoldenTapes, E9_MalformedQty)        { CheckGoldenTape("e9_malformed_qty.tape",         0x1d09b5f5655e06daull); }
// clang-format on

}  // namespace
