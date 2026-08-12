#pragma once

// Shared golden-tape name + expected-FNV1a-hash table (CLAUDE.md testing
// doctrine item 3). Consumed by both golden_test.cpp (direct OrderBook
// replay) and runtime_test.cpp (replay through the real threaded
// runtime), so the two verification paths can't silently drift out of
// sync with each other by each hardcoding their own copy. Regenerate via
// tools/gen_golden_tapes.cpp + `tapetool replay <tape>` if the engine's
// intentional behavior ever changes.

#include <cstdint>

namespace ome::testing {

struct GoldenTape {
    const char* name;
    std::uint64_t expected_hash;
};

inline constexpr GoldenTape kGoldenTapes[] = {
    {"e1_partial_maker.tape", 0xb9884ca757929011ull},
    {"e2_sweep_3_levels.tape", 0xa98cbda839a9c54bull},
    {"e2_market_empties_book.tape", 0x1782ab489745ac3cull},
    {"e3_stp_cancel_newest.tape", 0x2cc08797968c2baeull},
    {"e3_stp_cancel_oldest.tape", 0x668492ed3d26cd16ull},
    {"e3_stp_cancel_both.tape", 0xc648a414e40ece33ull},
    {"e3_stp_decrement_cancel.tape", 0xe040ec29c940318full},
    {"e4_out_of_band.tape", 0xb6a368527fb3c746ull},
    {"e5_cancel_edge_cases.tape", 0x0bc45abc834a44f0ull},
    {"e6_replace_shapes.tape", 0x78051ac4fcec0fd9ull},
    {"e7_capacity_exhausted.tape", 0x404ce3bfe3e2f04eull},
    {"e8_empty_book_market.tape", 0x96800a85b2db985cull},
    {"e9_malformed_qty.tape", 0x1d09b5f5655e06daull},
};

inline constexpr std::size_t kNumGoldenTapes = sizeof(kGoldenTapes) / sizeof(kGoldenTapes[0]);

}  // namespace ome::testing
