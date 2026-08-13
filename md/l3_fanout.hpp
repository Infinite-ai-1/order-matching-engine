#pragma once

// Zero-copy L3 order-event fanout (docs/decisions/003): relays the raw
// mirrored EngineEvent stream (Ack/Trade/CancelOk/Expired -- everything
// except LevelDelta, which is L2's concern, handled by shadow_ladder.hpp/
// conflator.hpp instead) out to N subscriber rings, unchanged, with no
// reformatting or intermediate buffering. "Zero-copy" here means exactly
// that: the same 64B POD that arrived on the MD ring is the same 64B POD
// written into each subscriber ring's slot, with nothing in between.
//
// Subscriber count is bounded at construction time (BLUEPRINT.md's
// topology has a fixed, small number of downstream consumers per
// instrument, not an open-ended set) -- CLAUDE.md hard constraint #1
// names the publisher thread explicitly, so subscribe() is a cold-path/
// init-time call and publish() (the steady-state per-event call) never
// allocates.

#include <cstdint>

#include "book.hpp"  // ome::EventRing
#include "types.hpp"

namespace ome::md {

inline constexpr std::uint32_t kMaxL3Subscribers = 8;

class L3Fanout {
public:
    L3Fanout() = default;

    L3Fanout(const L3Fanout&) = delete;
    L3Fanout& operator=(const L3Fanout&) = delete;

    // Cold path: registers a subscriber ring, owned by the caller (mirrors
    // OrderBook's own non-owning EventRing& pattern). Returns false (a
    // no-op, not an abort) once kMaxL3Subscribers is already reached.
    bool subscribe(ome::EventRing& ring) noexcept;

    // Steady-state: pushes `ev` into every subscribed ring, unchanged. A
    // subscriber whose ring is momentarily full has this individual push
    // dropped for it (counted per-subscriber, never blocking -- matches
    // CLAUDE.md's "drops nothing silently" ethos: it IS counted, just not
    // retried, since retrying here would let one slow subscriber
    // back-pressure the publisher and, transitively, the matcher).
    void publish(const ome::EngineEvent& ev) noexcept;

    std::uint32_t subscriber_count() const noexcept { return count_; }
    std::uint64_t dropped(std::uint32_t subscriber_idx) const noexcept;

private:
    ome::EventRing* subscribers_[kMaxL3Subscribers] = {};
    std::uint64_t dropped_[kMaxL3Subscribers] = {};
    std::uint32_t count_ = 0;
};

}  // namespace ome::md
