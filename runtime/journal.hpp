#pragma once

// Async journal writer (BLUEPRINT.md 2.6): drains the egress EventRing and
// appends to an on-disk event tape with buffered writes, off the
// matcher's hot path. Uses the same flat-binary-records format as
// tools/tape.hpp, so `tapetool` can dump/diff/verify the result directly.

#include <atomic>
#include <cstdint>
#include <fstream>
#include <string>

#include "book.hpp"

namespace ome::runtime {

class JournalWriter {
public:
    explicit JournalWriter(EventRing& events, const std::string& path);

    JournalWriter(const JournalWriter&) = delete;
    JournalWriter& operator=(const JournalWriter&) = delete;

    // Runs until stop() is called from another thread, then flushes and
    // returns. Pins to `pin_core` first if >= 0.
    void run(int pin_core = -1);

    // Thread-safe: signals a concurrently-running run() to return (after
    // flushing) once it next observes this.
    void stop() noexcept { stop_.store(true, std::memory_order_relaxed); }

    // Drains whatever is currently available, once, writing it out (not
    // flushed -- see run()'s "buffered writes"). Returns true iff
    // anything was written. Exposed for tests wanting synchronous "pump
    // until idle" semantics, matching MatcherLoop::poll_once.
    bool poll_once() noexcept;

    // Flushes buffered writes to the OS. Cheap to call defensively (tests
    // that want to read the file back before calling stop()).
    void flush() noexcept { out_.flush(); }

    std::uint64_t events_written() const noexcept {
        return events_written_.load(std::memory_order_relaxed);
    }

private:
    EventRing* events_;
    std::ofstream out_;
    std::atomic<bool> stop_{false};
    std::atomic<std::uint64_t> events_written_{0};
};

}  // namespace ome::runtime
