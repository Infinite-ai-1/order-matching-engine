#pragma once

// Top-level runtime wiring (BLUEPRINT.md 2.1): owns the OrderBook, the
// egress EventRing, N gateways (each with its own IngressRing + AckRing),
// the matcher thread, and the journal writer thread.
//
// Gateways do not own threads themselves: BLUEPRINT.md's topology pins a
// gateway per client session doing real network I/O, which doesn't exist
// in this v1 simulated system (no real client connections yet). What
// matters for the concurrency model is genuine cross-thread ring traffic
// between whoever calls Runtime::submit()/submit_raw() and the matcher
// thread draining it -- that's real regardless of whether the caller is
// the test's own thread or a dedicated simulator thread it spawns, so
// callers (tests, matchd's main) choose how many threads drive submission.

#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "book.hpp"
#include "gateway.hpp"
#include "journal.hpp"
#include "matcher_loop.hpp"
#include "publisher.hpp"  // md::Publisher -- BLUEPRINT.md 2.1's core-4 MD Publisher thread
#include "rings.hpp"

namespace ome::runtime {

struct RuntimeConfig {
    std::uint32_t pool_capacity = 1u << 20;
    Ticks band_base = 0;
    Ticks tick_size = 1;
    std::uint32_t num_gateways = 1;
    std::string journal_path;                                  // required
    std::vector<std::string> gateway_inbound_journal_paths;     // optional; empty entry disables that gateway's
    int matcher_core = -1;                                      // -1 = don't pin
    int journal_core = -1;
    int md_core = -1;                                           // -1 = don't pin
};

class Runtime {
public:
    explicit Runtime(RuntimeConfig config);
    ~Runtime();

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    // Cold-path config; call before start().
    void set_stp_policy(std::uint32_t account, StpPolicy policy);

    Gateway& gateway(std::uint32_t index) { return *gateways_.at(index); }
    std::uint32_t num_gateways() const noexcept { return static_cast<std::uint32_t>(gateways_.size()); }

    // Starts the matcher and journal writer threads (pinned if configured).
    void start();

    // Signals the matcher and journal writer to stop, joins them, and
    // flushes the journal. Idempotent; the destructor calls it if the
    // caller didn't.
    void shutdown();

    std::uint64_t events_journaled() const noexcept { return journal_->events_written(); }
    std::uint64_t dropped_acks() const noexcept { return matcher_->dropped_acks(); }

    // Read-only access for tests wanting to inspect final book state
    // directly (invariant checks, etc.) after shutdown().
    const OrderBook& book() const { return *book_; }

    // Read-only access to the MD publisher -- its shadow ladder should
    // equal book() after every message has drained through both (M5 DoD,
    // exercised end-to-end here rather than only via the synchronous
    // poll_once() path tests/md_test.cpp uses).
    const ome::md::Publisher& publisher() const { return *publisher_; }

private:
    RuntimeConfig config_;
    std::unique_ptr<EventRing> events_;
    std::unique_ptr<EventRing> md_events_;
    std::vector<std::unique_ptr<IngressRing>> ingress_rings_;
    std::vector<std::unique_ptr<AckRing>> ack_rings_;
    std::vector<std::unique_ptr<Gateway>> gateways_;
    std::unique_ptr<OrderBook> book_;
    std::unique_ptr<MatcherLoop> matcher_;
    std::unique_ptr<JournalWriter> journal_;
    std::unique_ptr<ome::md::Publisher> publisher_;
    std::thread matcher_thread_;
    std::thread journal_thread_;
    std::thread md_thread_;
    bool started_ = false;
    bool stopped_ = false;
};

}  // namespace ome::runtime
