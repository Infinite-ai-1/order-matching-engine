#pragma once

// The matcher thread (BLUEPRINT.md 2.1, 2.3, 2.4): owns the OrderBook,
// drains N ingress rings round-robin with a bounded batch, and reports
// fresh engine ids back to the originating gateway's ack-feedback ring so
// its client_ref->engine_id map (runtime/gateway.hpp) stays current.

#include <atomic>
#include <cstdint>
#include <vector>

#include "book.hpp"
#include "rings.hpp"

namespace ome::runtime {

// BLUEPRINT.md 2.3: "bounded batch (B = 16 per ring per pass)... 8-32 is
// the sane range."
inline constexpr int kIngressBatch = 16;

// One gateway's ingress ring paired with the ack ring its New-acks get
// reported back to.
struct MatcherRingBinding {
    IngressRing* ingress;
    AckRing* acks;
};

class MatcherLoop {
public:
    MatcherLoop(OrderBook& book, std::vector<MatcherRingBinding> bindings);

    MatcherLoop(const MatcherLoop&) = delete;
    MatcherLoop& operator=(const MatcherLoop&) = delete;

    // Runs BLUEPRINT.md 2.4's poll loop until stop() is called from
    // another thread. Pins to `pin_core` first if >= 0 (best-effort; see
    // runtime/platform.hpp for what that means per platform).
    void run(int pin_core = -1);

    // Thread-safe: signals a concurrently-running run() to return after
    // its current pass.
    void stop() noexcept { stop_.store(true, std::memory_order_relaxed); }

    // Drains and processes whatever is currently available across all
    // bindings, once, bounded by kIngressBatch per ring -- no pausing, no
    // looping. run() calls this in a loop; tests needing deterministic,
    // synchronous "pump until idle" semantics can call it directly instead
    // of spinning up a real background thread. Returns true iff any
    // message was processed.
    bool poll_once() noexcept;

    // Count of {client_ref, engine_id} feedback records the matcher
    // couldn't deliver because a gateway's ack ring was momentarily full
    // (CLAUDE.md's "drops nothing silently" ethos, extended to this
    // feedback path too: rare, and not retried -- retrying/blocking here
    // would let a slow gateway back-pressure the matcher -- but always
    // counted, never invisible).
    std::uint64_t dropped_acks() const noexcept { return dropped_acks_.load(std::memory_order_relaxed); }

private:
    OrderBook* book_;
    std::vector<MatcherRingBinding> bindings_;
    std::atomic<bool> stop_{false};
    std::atomic<std::uint64_t> dropped_acks_{0};
};

}  // namespace ome::runtime
