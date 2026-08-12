#include "gateway.hpp"

#include "fixed.hpp"
#include "ladder.hpp"

namespace ome::runtime {

Gateway::Gateway(std::uint32_t gateway_id, IngressRing& ingress, AckRing& acks, Ticks band_base,
                  Ticks tick_size, const std::string& inbound_journal_path)
    : gateway_id_(gateway_id), ingress_(&ingress), acks_(&acks), band_base_(band_base), tick_size_(tick_size) {
    if (!inbound_journal_path.empty()) {
        inbound_journal_.open(inbound_journal_path, std::ios::binary | std::ios::trunc);
    }
}

Reason Gateway::validate_price_qty(Ticks price, Lots qty, OrdType type) const noexcept {
    if (qty <= 0) return Reason::BadQty;
    if (type == OrdType::Market) return Reason::None;
    if (!fixed::in_band(price, band_base_, BAND_TICKS)) return Reason::OutOfBand;
    if (!fixed::tick_aligned(price, band_base_, tick_size_)) return Reason::NotTickAligned;
    return Reason::None;
}

SubmitResult Gateway::push(const InboundMsg& m) noexcept {
    if (!ingress_->try_push(m)) {
        ++throttled_count_;
        return {false, Reason::Throttled};
    }
    if (inbound_journal_.is_open()) {
        inbound_journal_.write(reinterpret_cast<const char*>(&m), sizeof(m));
    }
    return {true, Reason::None};
}

void Gateway::drain_acks() noexcept {
    ClientAck ack;
    while (acks_->try_pop(ack)) {
        client_to_engine_id_[ack.client_ref] = ack.engine_id;
    }
}

SubmitResult Gateway::submit(const ClientRequest& req) noexcept {
    drain_acks();

    if (req.op == Op::New) {
        if (seen_client_refs_.count(req.client_ref) != 0) {
            ++rejected_count_;
            return {false, Reason::DuplicateClientRef};
        }
        const Reason bad = validate_price_qty(req.price, req.qty, req.type);
        if (bad != Reason::None) {
            ++rejected_count_;
            return {false, bad};
        }
        InboundMsg m{};
        m.client_ref = req.client_ref;
        m.price = req.price;
        m.qty = req.qty;
        m.account = req.account;
        m.op = Op::New;
        m.side = req.side;
        m.type = req.type;
        const SubmitResult r = push(m);
        if (r.accepted) seen_client_refs_.insert(req.client_ref);
        return r;
    }

    // Cancel/Replace: translate client_ref -> engine id. Whether a
    // Replace's new price/qty is legal is the matcher's call (on_replace
    // already validates against the order's actual, currently-live
    // type/state, which the gateway doesn't track) -- this layer's job is
    // translation and ring-admission, not re-deriving matcher logic.
    auto it = client_to_engine_id_.find(req.client_ref);
    if (it == client_to_engine_id_.end()) {
        ++rejected_count_;
        return {false, Reason::UnknownOrder};
    }
    InboundMsg m{};
    m.client_ref = req.client_ref;
    m.target_id = it->second;
    m.price = req.price;
    m.qty = req.qty;
    m.account = req.account;
    m.op = req.op;
    m.side = req.side;
    return push(m);
}

SubmitResult Gateway::submit_raw(const InboundMsg& m) noexcept {
    // Deliberately no band/tick/qty pre-validation here, unlike submit():
    // this path exists specifically so tape replay reaches the matcher
    // byte-for-byte unchanged, including intentionally-malformed messages
    // a golden tape uses to exercise the MATCHER's own rejection logic
    // (E4/E9). Pre-validating here would let the gateway silently
    // intercept those cases, producing an empty event tape instead of the
    // matcher's own Reject -- breaking "reproduce M2 tapes byte-
    // identically" (CLAUDE.md M3 DoD) rather than fulfilling it.
    drain_acks();
    return push(m);
}

}  // namespace ome::runtime
