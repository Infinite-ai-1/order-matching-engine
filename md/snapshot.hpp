#pragma once

// Full-depth snapshot serialization (BLUEPRINT.md 2.5 point 3, [D6]) and
// sequence-gap recovery (CLAUDE.md M5 DoD: "snapshot fuzz (drop/replay
// deltas) recovers via sequence detection").
//
// A SnapshotFrame is a complete point-in-time dump of a ShadowLadder's
// occupied levels (not a conflated delta batch -- every occupied level
// within depth, not just recently-touched ones), tagged with the matcher
// seq as of capture. It is what a consumer with no prior state (a
// brand-new subscriber, or one that gave up on incremental repair after a
// gap) uses to resynchronize: load the frame, then resume applying deltas
// whose seq is greater than the frame's own seq.
//
// Serialization uses non-temporal stores (BLUEPRINT.md [D6]): the frame is
// written once here and read once downstream ("the network stack," in
// BLUEPRINT.md's framing) -- streaming it bypasses the cache hierarchy so
// a full-depth snapshot burst cannot evict the publisher's own working
// set. Falls back to a plain memcpy on platforms/builds without AVX2
// (correctness first: the NT-store path is a performance optimization on
// top of a snapshot that is byte-identical either way, not something
// correctness depends on).

#include <cstdint>

#include "shadow_ladder.hpp"
#include "types.hpp"

namespace ome::md {

// BLUEPRINT.md 2.5's own example burst size ("a 50-level snapshot"); a
// full snapshot is capped to the top N levels per side, matching how real
// L2 feeds bound depth (a full BAND_TICKS=65536-wide dump per side would
// be megabytes per frame for what is usually a near-empty band).
inline constexpr std::uint32_t kSnapshotDepthLevels = 64;

struct alignas(32) SnapshotFrame {  // 32B alignment: a whole number of AVX2 stream-store lines
    std::uint64_t seq = 0;          // matcher seq as of capture -- the recovery anchor
    std::uint32_t bid_count = 0;
    std::uint32_t ask_count = 0;
    struct Entry {
        ome::Ticks price = 0;
        ome::Lots qty = 0;
    };
    Entry bids[kSnapshotDepthLevels]{};  // best-to-worst (highest price first)
    Entry asks[kSnapshotDepthLevels]{};  // best-to-worst (lowest price first)
};

// Walks `ladder`'s best kSnapshotDepthLevels per side and NT-store-copies
// them into `out`. `out` must already be a validly-addressed, distinct
// object (typically a pre-allocated frame the publisher reuses every
// call) -- this function only ever writes into it, never allocates.
void serialize_snapshot_nt(const ShadowLadder& ladder, SnapshotFrame& out) noexcept;

// Resets `ladder` and reloads every entry from `frame`, then sets
// ladder.last_seq() to frame.seq. After this call, `ladder` reflects
// exactly what the matcher's real book looked like (down to
// kSnapshotDepthLevels per side) at the instant the frame was captured.
void load_snapshot(const SnapshotFrame& frame, ShadowLadder& ladder) noexcept;

// Sequence-gap recovery consumer (CLAUDE.md M5 DoD). Applies deltas
// incrementally in the common case; the instant an out-of-order seq
// arrives (ev.seq != expected next), it stops trusting its own state and
// waits for a snapshot. This is the simple "drop until resynced" recovery
// strategy, not a buffer-and-replay one: deltas that arrive between gap
// detection and the next apply_snapshot() call are dropped, not queued --
// zero extra allocation, zero extra bookkeeping, at the cost of a slightly
// longer staleness window after a gap than a buffering design would have.
// The correctness property the DoD asks for still holds: once
// apply_snapshot() lands, the consumer is exactly correct as of the
// snapshot's own seq, and every delta from that point on (seq > frame.seq,
// by construction) is applied normally again.
class RecoveringL2Consumer {
public:
    explicit RecoveringL2Consumer(ome::Ticks band_base = 0);

    // Returns true if the delta was applied (in sync), false if it was
    // dropped because a gap is active (awaiting_snapshot() is now true, or
    // already was).
    bool apply_delta(const ome::EngineEvent& ev) noexcept;

    void apply_snapshot(const SnapshotFrame& frame) noexcept;

    bool awaiting_snapshot() const noexcept { return awaiting_snapshot_; }
    const ShadowLadder& ladder() const noexcept { return ladder_; }
    std::uint64_t gaps_detected() const noexcept { return gaps_detected_; }

private:
    ShadowLadder ladder_;
    std::uint64_t expected_next_ = 1;  // seq of the next delta this consumer expects
    bool awaiting_snapshot_ = false;
    std::uint64_t gaps_detected_ = 0;
};

}  // namespace ome::md
