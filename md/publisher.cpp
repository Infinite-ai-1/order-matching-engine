#include "publisher.hpp"

#include <immintrin.h>  // _mm_pause

#include "platform.hpp"

namespace ome::md {

Publisher::Publisher(ome::EventRing& md_events, ome::Ticks band_base, DepthFrameRing* depth_out,
                      std::uint32_t flush_every)
    : md_events_(&md_events),
      shadow_(band_base),
      conflator_(band_base),
      depth_out_(depth_out),
      flush_every_(flush_every) {}

void Publisher::process(const ome::EngineEvent& ev) noexcept {
    // Updates last_seq_ for every kind (a gap can fall entirely within a
    // run of non-LevelDelta events and must still be detectable), but only
    // mutates ladder state for LevelDelta -- see ShadowLadder::apply().
    shadow_.apply(ev);
    if (ev.kind == ome::Ev::LevelDelta) {
        conflator_.mark_dirty(ev.side, ev.price);
    } else {
        fanout_.publish(ev);
    }
}

void Publisher::maybe_flush() noexcept {
    if (depth_out_ == nullptr) return;
    DepthFrame frame;
    while (conflator_.any_dirty()) {
        conflator_.flush(shadow_, frame);
        // Dropped, not retried/blocked, if the depth ring is momentarily
        // full -- same "never let a slow consumer backpressure the
        // publisher" ethos as L3Fanout. A dropped frame is superseded by
        // the next one (which carries every level's now-even-more-current
        // aggregate), not lost information the way a dropped delta would
        // be.
        [[maybe_unused]] const bool pushed = depth_out_->try_push(frame);
    }
}

bool Publisher::poll_once() noexcept {
    bool any = false;
    ome::EngineEvent ev;
    while (md_events_->try_pop(ev)) {
        any = true;
        process(ev);
        events_processed_.fetch_add(1, std::memory_order_relaxed);
        if (++since_flush_ >= flush_every_) {
            maybe_flush();
            since_flush_ = 0;
        }
    }
    return any;
}

void Publisher::run(int pin_core) {
    if (pin_core >= 0) ome::runtime::pin_current_thread(pin_core);
    while (!stop_.load(std::memory_order_relaxed)) {
        if (!poll_once()) _mm_pause();
    }
    // Same reasoning as MatcherLoop/JournalWriter::run(): stop() may land
    // in the gap between a producer's last push and our last poll_once();
    // one more unconditional pass (plus a final flush) ensures nothing
    // already on the MD ring is left unprocessed or unpublished.
    poll_once();
    maybe_flush();
}

}  // namespace ome::md
