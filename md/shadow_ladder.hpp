#pragma once

// L2 shadow ladder (BLUEPRINT.md 2.5 point 1): the MD thread's own copy of
// the price ladder, rebuilt purely from Ev::LevelDelta events -- never by
// reading the matcher's book memory (BLUEPRINT.md [D5]: "the MD thread
// never touches matcher cache lines"). Reuses engine/ladder.hpp's
// BookSide/LevelBitmap/bm_* primitives directly: "same flat-array
// structure" per BLUEPRINT.md 2.5, just populated from deltas instead of
// from live orders. Unlike OrderBook's PriceLevel entries, head/tail/count
// here are always 0/NIL -- L2 depth only ever needs the aggregate, never
// individual order identity (that's the L3 feed's job; see l3_fanout.hpp).
//
// Zero allocation after construction: CLAUDE.md hard constraint #1 names
// "the matcher, gateway, or publisher threads" explicitly, and this is
// publisher-thread state. Both side arrays are allocated once, here.

#include <cstdint>
#include <memory>
#include <optional>

#include "ladder.hpp"
#include "types.hpp"

namespace ome::md {

class ShadowLadder {
public:
    explicit ShadowLadder(ome::Ticks band_base = 0);

    ShadowLadder(const ShadowLadder&) = delete;
    ShadowLadder& operator=(const ShadowLadder&) = delete;

    // Applies one MD-ring event. Only Ev::LevelDelta changes ladder state;
    // every other kind (Ack/Trade/CancelOk/Expired -- see
    // docs/decisions/003) is relevant to the L3 feed, not L2, and is
    // ignored here. `last_seq()` still advances for every kind: seq is
    // assigned to the full mirrored stream, so a gap that falls entirely
    // within a run of non-LevelDelta events must still be detectable.
    void apply(const ome::EngineEvent& ev) noexcept;

    std::optional<ome::Ticks> best_price(ome::Side s) const noexcept;
    ome::Lots total_qty_at(ome::Side s, ome::Ticks price) const noexcept;
    bool occupied(ome::Side s, ome::Ticks price) const noexcept;
    const ome::PriceLevel& level_at(ome::Side s, ome::Ticks price) const noexcept;
    ome::Ticks band_base() const noexcept { return band_base_; }
    std::uint64_t last_seq() const noexcept { return last_seq_; }

    // Wipes every level back to empty (bitmap, best, and every total_qty)
    // without reallocating. The recovery path (md/snapshot.hpp) always
    // resets before loading a fresh snapshot rather than trusting a diff
    // against possibly-stale/gapped state. Does not touch last_seq_ --
    // callers that load a snapshot set it explicitly from the snapshot's
    // own seq afterward (see set_level()'s doc comment).
    void reset() noexcept;

    // Directly sets one level's aggregate, maintaining the bitmap/best
    // exactly like apply() would, but without requiring a synthetic
    // EngineEvent and without touching last_seq_ (a snapshot's entries
    // don't individually carry seq -- the snapshot as a whole does; the
    // recovery path sets last_seq_ once, from the snapshot's own seq,
    // after loading every entry). Used only by md/snapshot.hpp's
    // load-from-snapshot path.
    void set_level(ome::Side s, ome::Ticks price, ome::Lots total_qty) noexcept;

    // Recovery path sets this directly once a snapshot establishes a new
    // sequence position, rather than deriving it from set_level() calls.
    void set_last_seq(std::uint64_t seq) noexcept { last_seq_ = seq; }

    // Snapshot-serialization-only: the underlying BookSide, exposing the
    // same bitmap/best walk primitives engine/ladder.hpp provides (bm_next
    // and friends) so md/snapshot.hpp can walk "best N levels" without
    // this class needing its own duplicate best-to-worst iterator. Never
    // mutated through this accessor -- callers that need to walk without
    // disturbing this ladder's own state copy the returned .bm first.
    const ome::BookSide& raw_side(ome::Side s) const noexcept { return side_of(s); }

private:
    ome::BookSide& side_of(ome::Side s) noexcept { return s == ome::Side::Bid ? bid_ : ask_; }
    const ome::BookSide& side_of(ome::Side s) const noexcept { return s == ome::Side::Bid ? bid_ : ask_; }

    std::unique_ptr<ome::PriceLevel[]> bid_storage_;
    std::unique_ptr<ome::PriceLevel[]> ask_storage_;
    ome::BookSide bid_;
    ome::BookSide ask_;
    ome::Ticks band_base_;
    std::uint64_t last_seq_ = 0;
};

}  // namespace ome::md
