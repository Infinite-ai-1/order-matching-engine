#include "journal.hpp"

#include <immintrin.h>  // _mm_pause

#include "platform.hpp"

namespace ome::runtime {

JournalWriter::JournalWriter(EventRing& events, const std::string& path)
    : events_(&events), out_(path, std::ios::binary | std::ios::trunc) {}

bool JournalWriter::poll_once() noexcept {
    bool worked = false;
    EngineEvent ev;
    while (events_->try_pop(ev)) {
        worked = true;
        out_.write(reinterpret_cast<const char*>(&ev), sizeof(ev));
        events_written_.fetch_add(1, std::memory_order_relaxed);
    }
    return worked;
}

void JournalWriter::run(int pin_core) {
    if (pin_core >= 0) pin_current_thread(pin_core);
    while (!stop_.load(std::memory_order_relaxed)) {
        if (!poll_once()) _mm_pause();
    }
    // stop() may have been observed in the gap between the producer's
    // last push and our last poll_once() -- drain once more,
    // unconditionally, so nothing already in the ring is left behind.
    poll_once();
    out_.flush();
}

}  // namespace ome::runtime
