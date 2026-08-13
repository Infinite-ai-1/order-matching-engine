#pragma once

// The MD thread (BLUEPRINT.md 2.1, 2.5): drains the MD egress ring and
// routes each event to its consumer -- Ev::LevelDelta into the shadow
// ladder + conflator (L2 depth), everything else into the L3 fanout
// (docs/decisions/003). Periodically flushes the conflator into a
// DepthFrame and hands it to a depth-frame consumer ring.
//
// Mirrors runtime/matcher_loop.hpp and runtime/journal.hpp's shape
// (run()/poll_once()/stop()) so it can be driven the same way: a real
// background thread via run(), or synchronous "pump until idle" via
// poll_once() in a test.

#include <atomic>
#include <cstdint>

#include "conflator.hpp"
#include "l3_fanout.hpp"
#include "shadow_ladder.hpp"
#include "spsc.hpp"
#include "types.hpp"

namespace ome::md {

// A frame-sized SPSC ring for conflated depth output (BLUEPRINT.md 2.5
// point 3's snapshot/depth frames are far larger than one EngineEvent, so
// they need their own ring type rather than reusing EventRing's 64B
// slots).
inline constexpr std::size_t kDepthFrameRingCapacity = 1u << 8;
using DepthFrameRing = ome::SpscRing<DepthFrame, kDepthFrameRingCapacity>;

class Publisher {
public:
    // `md_events` is the matcher's MD egress ring (engine/book.hpp's
    // OrderBook, constructed with a non-null md_events, is this ring's
    // producer). `depth_out`, if non-null, receives a conflated DepthFrame
    // every `flush_every` processed events -- a count-based trigger, not a
    // wall-clock timer (CLAUDE.md forbids std::chrono clocks on the hot
    // path); this is the same "count elapsed work, not elapsed time" idiom
    // BLUEPRINT.md's own poll loops use elsewhere.
    explicit Publisher(ome::EventRing& md_events, ome::Ticks band_base = 0,
                        DepthFrameRing* depth_out = nullptr, std::uint32_t flush_every = 256);

    Publisher(const Publisher&) = delete;
    Publisher& operator=(const Publisher&) = delete;

    // Cold path: registers an L3 subscriber ring (see L3Fanout::subscribe).
    bool subscribe_l3(ome::EventRing& ring) noexcept { return fanout_.subscribe(ring); }

    // Runs until stop() is called from another thread. Pins to `pin_core`
    // first if >= 0 (runtime/platform.hpp, same helper matcher/gateway/
    // journal threads use).
    void run(int pin_core = -1);

    // Thread-safe: signals a concurrently-running run() to return after
    // its current pass.
    void stop() noexcept { stop_.store(true, std::memory_order_relaxed); }

    // Drains and processes whatever is currently available, once, with no
    // pausing/looping -- run() calls this in a loop; tests wanting
    // deterministic synchronous "pump until idle" semantics (matching
    // MatcherLoop::poll_once/JournalWriter::poll_once) call it directly.
    // Returns true iff any event was processed.
    bool poll_once() noexcept;

    // Forces a conflator flush regardless of the flush_every counter --
    // tests use this to observe depth output without processing exactly
    // flush_every events first.
    void flush_now() noexcept { maybe_flush(); }

    const ShadowLadder& shadow() const noexcept { return shadow_; }
    const Conflator& conflator() const noexcept { return conflator_; }
    const L3Fanout& fanout() const noexcept { return fanout_; }

    // Thread-safe progress counter (mirrors JournalWriter::events_written()):
    // lets another thread poll "has the MD thread made progress" without a
    // data race on shadow_'s internal state, which has no synchronization
    // of its own (single-writer, like OrderBook).
    std::uint64_t events_processed() const noexcept {
        return events_processed_.load(std::memory_order_relaxed);
    }

private:
    void process(const ome::EngineEvent& ev) noexcept;
    void maybe_flush() noexcept;

    ome::EventRing* md_events_;
    ShadowLadder shadow_;
    Conflator conflator_;
    L3Fanout fanout_;
    DepthFrameRing* depth_out_;
    std::uint32_t flush_every_;
    std::uint32_t since_flush_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<std::uint64_t> events_processed_{0};
};

}  // namespace ome::md
