#pragma once

// Gateway (BLUEPRINT.md 2.1, [D3], [D4]; CLAUDE.md E4/E5/E7/E9): validates
// and translates client-facing requests, then forwards them onto its own
// private ingress ring for the matcher to drain. Off the matcher's hot
// path -- this file is runtime/, not engine/, so the full standard
// library (exceptions, containers, file I/O) is fair game per CLAUDE.md's
// scoping of hard constraint #2 to engine/ only.
//
// Threading contract: a Gateway is single-producer, matching its ingress
// ring -- submit()/submit_raw()/drain_acks() must all be called from one
// thread at a time (its internal maps aren't synchronized). Which thread
// that is is the caller's choice (BLUEPRINT.md's topology pins one
// per client session; a test can just as validly drive it from its own
// thread) -- see runtime/runtime.hpp's class comment.

#include <cstdint>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "rings.hpp"
#include "types.hpp"

namespace ome::runtime {

// What a real client submits: New identifies itself by its own client_ref;
// Cancel/Replace name the ORIGINAL New's client_ref as `client_ref` too
// (a real client doesn't know the engine's internal {gen|slot} id) --
// the gateway translates that into InboundMsg::target_id via its
// client_ref->engine_id map before forwarding.
struct ClientRequest {
    std::uint64_t client_ref = 0;
    Ticks price = 0;
    Lots qty = 0;
    std::uint32_t account = 0;
    Op op = Op::New;
    Side side = Side::Bid;
    OrdType type = OrdType::Limit;
};

struct SubmitResult {
    bool accepted = false;
    Reason reason = Reason::None;  // meaningful iff !accepted
};

class Gateway {
public:
    // band_base/tick_size mirror the matcher's own instrument config, so
    // the gateway can reject out-of-band/misaligned prices before they
    // ever reach the ring (CLAUDE.md E4). inbound_journal_path may be
    // empty to disable inbound journaling (tests that don't care about
    // it, e.g. golden-tape reproduction, which only checks the egress
    // journal).
    Gateway(std::uint32_t gateway_id, IngressRing& ingress, AckRing& acks, Ticks band_base,
            Ticks tick_size, const std::string& inbound_journal_path = std::string());

    Gateway(const Gateway&) = delete;
    Gateway& operator=(const Gateway&) = delete;

    // Full client-facing path: validates, translates Cancel/Replace's
    // client_ref into the real engine target_id (rejecting UnknownOrder if
    // not yet known), rejects duplicate New client_refs (E5), and forwards
    // onto the ingress ring -- NACKing Throttled if it's full (E7) rather
    // than blocking. Drains pending acks first so a translation for a very
    // recently accepted New is available as soon as possible.
    SubmitResult submit(const ClientRequest& req) noexcept;

    // True pass-through for tape replay / internal tooling: forwards `m`
    // onto the ring completely unchanged (still NACKing Throttled if it's
    // full, E7) -- no band/tick/qty pre-validation, no client_ref
    // translation, no duplicate detection. Deliberately so: replaying a
    // tape that includes a message the MATCHER is supposed to reject
    // (E4/E9) needs that message to actually reach the matcher, so it
    // produces the matcher's own Reject event rather than being
    // intercepted here -- required for "reproduce M2 tapes byte-
    // identically" (CLAUDE.md M3 DoD). target_id, if a Cancel/Replace, is
    // trusted as-is (assumed to already be a real engine id).
    SubmitResult submit_raw(const InboundMsg& m) noexcept;

    // Pulls any {client_ref, engine_id} pairs the matcher has reported for
    // New requests this gateway forwarded, updating the translation map.
    // Called internally by submit(); exposed so the gateway's own thread
    // can also drain during idle cycles.
    void drain_acks() noexcept;

    std::uint32_t gateway_id() const noexcept { return gateway_id_; }
    std::uint64_t throttled_count() const noexcept { return throttled_count_; }
    std::uint64_t rejected_count() const noexcept { return rejected_count_; }

private:
    Reason validate_price_qty(Ticks price, Lots qty, OrdType type) const noexcept;
    SubmitResult push(const InboundMsg& m) noexcept;

    std::uint32_t gateway_id_;
    IngressRing* ingress_;
    AckRing* acks_;
    Ticks band_base_;
    Ticks tick_size_;
    std::uint64_t throttled_count_ = 0;
    std::uint64_t rejected_count_ = 0;
    std::unordered_set<std::uint64_t> seen_client_refs_;       // New-side duplicate detection
    std::unordered_map<std::uint64_t, std::uint64_t> client_to_engine_id_;  // Cancel/Replace translation
    std::ofstream inbound_journal_;
};

}  // namespace ome::runtime
