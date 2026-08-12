#pragma once

// Ring types shared across the runtime layer (BLUEPRINT.md 1.7, 2.1).
// engine/book.hpp already defines EventRing (the egress/report ring); this
// header adds the ingress side and the small gateway ack-feedback ring.

#include <cstddef>
#include <cstdint>

#include "book.hpp"
#include "spsc.hpp"
#include "types.hpp"

namespace ome::runtime {

// BLUEPRINT.md 1.7: "Ingress rings 4 x (2^14 x 64B)".
inline constexpr std::size_t kIngressRingCapacity = 1u << 14;
using IngressRing = ome::SpscRing<ome::InboundMsg, kIngressRingCapacity>;

// Per-gateway feedback channel: the matcher reports {client_ref, engine_id}
// back to the originating gateway for every accepted New, so the gateway
// can populate its client_ref->engine_id map (BLUEPRINT.md [D3]: "Client-
// side order references... map to engine IDs in a hash table on the
// gateway thread"). Far lower volume than the main event stream (one
// entry per accepted New, not per Trade/Cancel/etc.), so a much smaller
// ring than EventRing is sufficient.
struct ClientAck {
    std::uint64_t client_ref;
    std::uint64_t engine_id;
};
inline constexpr std::size_t kAckRingCapacity = 1u << 12;
using AckRing = ome::SpscRing<ClientAck, kAckRingCapacity>;

}  // namespace ome::runtime
