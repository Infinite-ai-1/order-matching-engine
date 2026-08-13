#pragma once

// Per-level conflation (BLUEPRINT.md 2.5 point 2): "only the latest
// aggregate per touched level survives into a depth snapshot frame. Bursts
// cost the publisher work, never the matcher." Tracks which levels have
// changed since the last flush using the same 3-tier bitmap ladder.hpp
// already provides -- a DIRTY bit set, distinct from ShadowLadder's
// OCCUPANCY bitmap (a level can be dirty while remaining occupied, or
// dirty by going from occupied to empty). At flush time, only the set
// dirty bits are walked (cost proportional to touched levels, not
// BAND_TICKS), reading each level's CURRENT aggregate from the
// ShadowLadder -- which the publisher keeps up to date in the same pass
// that marks levels dirty here -- so a level touched 50 times between
// flushes produces exactly one DepthFrame entry, not 50.
//
// Zero allocation after construction (publisher-thread state, CLAUDE.md
// hard constraint #1).

#include <cstdint>

#include "ladder.hpp"
#include "shadow_ladder.hpp"
#include "types.hpp"

namespace ome::md {

// Fixed capacity, not a growable container: BLUEPRINT.md's own example
// burst size is "a 50-level snapshot"; this is sized well above realistic
// single-flush bursts. If a flush would exceed capacity, flush() fills to
// capacity and leaves the remainder dirty -- the caller flush()es again
// (still zero-alloc) until nothing is left.
inline constexpr std::uint32_t kMaxDepthFrameEntries = 4096;

struct DepthFrame {
    std::uint64_t seq = 0;  // ShadowLadder::last_seq() as of this flush
    std::uint32_t count = 0;
    struct Entry {
        ome::Side side;
        ome::Ticks price;
        ome::Lots qty;  // 0 means the level is now empty
    };
    Entry entries[kMaxDepthFrameEntries];
};

class Conflator {
public:
    explicit Conflator(ome::Ticks band_base = 0);

    Conflator(const Conflator&) = delete;
    Conflator& operator=(const Conflator&) = delete;

    // Marks `price` on side `s` dirty. Idempotent -- marking an
    // already-dirty level costs one redundant bit-set, not a growing
    // list, so a level touched 50 times between flushes is still O(1)
    // dirty-tracking cost per touch.
    void mark_dirty(ome::Side s, ome::Ticks price) noexcept;

    // Walks every dirty bit (both sides), reads each level's CURRENT
    // aggregate from `ladder`, writes {side, price, qty} into `out`, and
    // clears the dirty bit. Returns the number of entries written.
    // out.count == kMaxDepthFrameEntries signals "dirty levels remain,
    // call again."
    std::uint32_t flush(const ShadowLadder& ladder, DepthFrame& out) noexcept;

    bool any_dirty() const noexcept { return bid_dirty_.bm.l0 != 0 || ask_dirty_.bm.l0 != 0; }

private:
    void flush_side(ome::Side s, ome::BookSide& dirty, const ShadowLadder& ladder,
                     DepthFrame& out) noexcept;

    // BookSide, not a bare LevelBitmap: bm_set/bm_clear/level_index/
    // level_price all take BookSide& (they read/write .bm and .band_base).
    // .levels stays nullptr and .best stays NIL -- never touched by
    // conflation, which only ever reads/writes .bm and .band_base.
    ome::BookSide bid_dirty_{};
    ome::BookSide ask_dirty_{};
};

}  // namespace ome::md
