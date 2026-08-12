#pragma once

// The price ladder: flat PriceLevel array + 3-level occupancy bitmap
// (BLUEPRINT.md 1.4, [D7]). Per side, per instrument. Insert/cancel at a
// known price is idx = price - band_base, one bounds check, direct array
// hit (the bounds check lives once at the validation boundary in book.cpp,
// not duplicated per ladder call -- callers here must already have a
// validated in-band index). Best-price discovery and next-level-after-
// depletion are three dependent L1 loads plus three single-cycle bit scans
// (tzcnt/lzcnt under -march=native).

#include <bit>
#include <cstdint>

#include "fixed.hpp"
#include "types.hpp"

namespace ome {

// 65,536 ticks per side, per-instrument config (BLUEPRINT.md 1.4).
inline constexpr std::uint32_t BAND_TICKS = 1u << 16;

struct LevelBitmap {         // occupancy summary, per side
    std::uint64_t l0;        // 16 bits used: one per l1 word
    std::uint64_t l1[16];    // one bit per l2 word
    std::uint64_t l2[1024];  // one bit per price level (8 KiB)
};
static_assert(sizeof(LevelBitmap) == 8 + 16 * 8 + 1024 * 8);

// levels is a non-owning view: ownership of the BAND_TICKS-length array is
// std::unique_ptr, held by OrderBook (init-time only, CLAUDE.md hard
// constraint #2). The blueprint types this as a raw pointer rather than a
// pool-style index because it is a single base address fixed for the
// lifetime of the book, not a per-operation reference.
struct BookSide {
    PriceLevel* levels = nullptr;  // BAND_TICKS * 32B = 2 MiB
    LevelBitmap bm{};
    std::uint32_t best = NIL;  // cached best level index, NIL if side empty
    Ticks band_base = 0;       // tick value of index 0
};

inline std::uint32_t level_index(const BookSide& side, Ticks price) noexcept {
    return static_cast<std::uint32_t>(price - side.band_base);
}

inline Ticks level_price(const BookSide& side, std::uint32_t idx) noexcept {
    return side.band_base + static_cast<Ticks>(idx);
}

// Sets bit `idx`. Cascades upward through l1/l0 only on a zero-to-nonzero
// word transition, so steady-state inserts (landing on an already-occupied
// level) touch one l2 word -- the [[unlikely]] matches a liquid book, where
// a brand-new price level is the minority case.
inline void bm_set(BookSide& side, std::uint32_t idx) noexcept {
    const std::uint32_t i2 = idx >> 6;
    const std::uint32_t b2 = idx & 63u;
    LevelBitmap& bm = side.bm;
    const bool was_empty2 = (bm.l2[i2] == 0);
    bm.l2[i2] |= (std::uint64_t{1} << b2);
    if (was_empty2) [[unlikely]] {
        const std::uint32_t i1 = i2 >> 6;
        const std::uint32_t b1 = i2 & 63u;
        const bool was_empty1 = (bm.l1[i1] == 0);
        bm.l1[i1] |= (std::uint64_t{1} << b1);
        if (was_empty1) bm.l0 |= (std::uint64_t{1} << i1);
    }
}

// Clears bit `idx`, cascading downward the same way bm_set cascades up.
inline void bm_clear(BookSide& side, std::uint32_t idx) noexcept {
    const std::uint32_t i2 = idx >> 6;
    const std::uint32_t b2 = idx & 63u;
    LevelBitmap& bm = side.bm;
    bm.l2[i2] &= ~(std::uint64_t{1} << b2);
    if (bm.l2[i2] == 0) [[unlikely]] {
        const std::uint32_t i1 = i2 >> 6;
        const std::uint32_t b1 = i2 & 63u;
        bm.l1[i1] &= ~(std::uint64_t{1} << b1);
        if (bm.l1[i1] == 0) bm.l0 &= ~(std::uint64_t{1} << i1);
    }
}

// Lowest set index (best ask: lowest price wins), or NIL if the side is
// empty. Checks l0 first and returns before touching l1/l2 when empty
// (CLAUDE.md E8: best-price derivation from an empty bitmap must never read
// level memory). Well-defined countr_zero calls on l1[i1]/l2[i2] rely on the
// bm_set/bm_clear cascade invariant: a set bit at one tier guarantees a
// nonzero word at the tier below.
inline std::uint32_t bm_next_ask(const BookSide& side) noexcept {
    const LevelBitmap& bm = side.bm;
    if (bm.l0 == 0) return NIL;
    const auto i1 = static_cast<std::uint32_t>(std::countr_zero(bm.l0));
    const auto i2 = i1 * 64u + static_cast<std::uint32_t>(std::countr_zero(bm.l1[i1]));
    return i2 * 64u + static_cast<std::uint32_t>(std::countr_zero(bm.l2[i2]));
}

// Highest set index (best bid: highest price wins), or NIL if empty.
inline std::uint32_t bm_next_bid(const BookSide& side) noexcept {
    const LevelBitmap& bm = side.bm;
    if (bm.l0 == 0) return NIL;
    const auto i1 = 63u - static_cast<std::uint32_t>(std::countl_zero(bm.l0));
    const auto i2 = i1 * 64u + (63u - static_cast<std::uint32_t>(std::countl_zero(bm.l1[i1])));
    return i2 * 64u + (63u - static_cast<std::uint32_t>(std::countl_zero(bm.l2[i2])));
}

inline std::uint32_t bm_next(const BookSide& side, Side s) noexcept {
    return s == Side::Ask ? bm_next_ask(side) : bm_next_bid(side);
}

// True iff level index `a` is strictly better than `b` on side `s` (lower
// index/price wins for Ask, higher wins for Bid).
inline bool price_better(Side s, std::uint32_t a, std::uint32_t b) noexcept {
    return s == Side::Ask ? a < b : a > b;
}

// Test-only: is the l2 (leaf) occupancy bit set for `idx`? Used by the
// invariant suite to check "bitmap mirrors level count != 0" without
// walking the whole array. Not used on the hot path (bm_next_ask/bid never
// need a single-bit test).
inline bool bm_test(const BookSide& side, std::uint32_t idx) noexcept {
    return ((side.bm.l2[idx >> 6] >> (idx & 63u)) & 1u) != 0;
}

// Test-only: walks every set bit across all three tiers (cost proportional
// to occupied words, not BAND_TICKS) and confirms the cascade invariant
// holds in both directions -- every set l0/l1 bit has a nonzero word below
// it, and no l1/l2 word is nonzero without its bit set above. CLAUDE.md's
// invariant suite item 5 ("bitmap bits exactly mirror level count != 0, all
// three tiers"); this checks internal bitmap consistency, the caller pairs
// it with per-touched-level count checks for the count-mirroring half.
inline bool bitmap_internally_consistent(const BookSide& side) noexcept {
    const LevelBitmap& bm = side.bm;
    std::uint64_t l0 = bm.l0;
    while (l0) {
        const auto i1 = static_cast<std::uint32_t>(std::countr_zero(l0));
        l0 &= l0 - 1;
        if (bm.l1[i1] == 0) return false;
        std::uint64_t l1w = bm.l1[i1];
        while (l1w) {
            const auto b1 = static_cast<std::uint32_t>(std::countr_zero(l1w));
            l1w &= l1w - 1;
            if (bm.l2[i1 * 64u + b1] == 0) return false;
        }
    }
    for (std::uint32_t i1 = 0; i1 < 16; ++i1) {
        if (bm.l1[i1] != 0 && ((bm.l0 >> i1) & 1u) == 0) return false;
    }
    for (std::uint32_t i2 = 0; i2 < 1024; ++i2) {
        if (bm.l2[i2] != 0 && ((bm.l1[i2 >> 6] >> (i2 & 63u)) & 1u) == 0) return false;
    }
    return true;
}

}  // namespace ome
