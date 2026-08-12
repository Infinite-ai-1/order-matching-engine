#pragma once

// Core POD types: Order, PriceLevel, and the wire structs that cross thread
// boundaries. Sizes and offsets here are load-bearing (BLUEPRINT.md 1.2/1.3/
// 1.6, CLAUDE.md hard constraint #4) -- the static_asserts below are part of
// the spec, not incidental checks. Moving them is a design change that needs
// a flagged decision, not a silent edit.

#include <cstdint>
#include <type_traits>

namespace ome {

inline constexpr std::uint32_t NIL = 0xFFFF'FFFFu;

enum class Side    : std::uint8_t { Bid = 0, Ask = 1 };
enum class OrdType : std::uint8_t { Limit = 0, Market = 1 };

// --- Order: exactly one cache line (BLUEPRINT.md 1.2) -----------------------
//
// One order touch = one cache line, always. FIFO links are intrusive (next/
// prev live inside the order), so unlink is O(1) with no side lookup and no
// node allocation. `ts_accept` is instrumentation-only and must never
// influence a matching decision (determinism, CLAUDE.md hard constraint #5).
struct alignas(64) Order {
    std::uint64_t id;         // off  0: {generation:32 | slot:32}, liveness token
    std::int64_t  price;      // off  8: ticks
    std::int64_t  qty_open;   // off 16: remaining
    std::int64_t  qty_total;  // off 24: original (fill reports, conservation checks)
    std::uint64_t ts_accept;  // off 32: TSC at acceptance (latency attribution only)
    std::uint32_t next;       // off 40: intrusive FIFO link, pool slot index
    std::uint32_t prev;       // off 44: intrusive FIFO link
    std::uint32_t account;    // off 48: STP key
    Side          side;       // off 52
    OrdType       type;       // off 53
    std::uint8_t  flags;      // off 54: bit0 = live
    std::uint8_t  _r0;        // off 55
    // 56..63: alignas padding, reserved
};
static_assert(sizeof(Order) == 64);
static_assert(alignof(Order) == 64);
static_assert(std::is_trivially_copyable_v<Order>);

// --- PriceLevel: 32 bytes, two per line [D1, D2] -----------------------------
//
// Not alignas(64): the book is single-writer, so false sharing across levels
// is structurally impossible. Price is implicit (px = band_base + index), so
// storing it would be 8 redundant bytes plus a driftable invariant.
struct PriceLevel {
    std::int64_t  total_qty;  // off  0: aggregate open qty at level (MD depth, FOK pre-check)
    std::uint32_t head;       // off  8: oldest order, matched first
    std::uint32_t tail;       // off 12: newest order, inserts here
    std::uint32_t count;      // off 16
    std::uint32_t _r0;        // off 20
    std::uint64_t _r1;        // off 24: reserved (iceberg display qty in v2)
};
static_assert(sizeof(PriceLevel) == 32);
static_assert(std::is_trivially_copyable_v<PriceLevel>);

// --- Wire structs: fixed 64-byte POD messages (BLUEPRINT.md 1.6) ------------
//
// Everything crossing a thread boundary is a trivially copyable, exactly-64B
// struct, copied by value into ring slots. No pointers ever cross threads.

enum class Op : std::uint8_t { New = 0, Cancel = 1, Replace = 2 };

struct alignas(64) InboundMsg {
    std::uint64_t client_ref;   // client's order reference (echoed in reports)
    std::uint64_t target_id;    // engine ID for Cancel/Replace, 0 for New
    std::int64_t  price;        // ticks; Replace: new price
    std::int64_t  qty;          // lots;  Replace: new total qty
    std::uint64_t ts_ingress;   // TSC stamped by gateway at enqueue
    std::uint32_t account;
    Op            op;
    Side          side;
    OrdType       type;
    std::uint8_t  flags;        // reserved: IOC/FOK bits for v2
    std::uint8_t  _pad[12];
};
static_assert(sizeof(InboundMsg) == 64);
static_assert(alignof(InboundMsg) == 64);
static_assert(std::is_trivially_copyable_v<InboundMsg>);

enum class Ev : std::uint8_t { Ack = 0, Reject = 1, Trade = 2, CancelOk = 3, LevelDelta = 4, Expired = 5 };

struct alignas(64) EngineEvent {   // one egress format for both consumers
    std::uint64_t seq;             // canonical sequence, assigned by matcher only
    Ev            kind;
    Side          side;
    std::uint8_t  reason;          // reject reason / STP action code
    std::uint8_t  _r0;
    std::uint32_t account;
    std::uint64_t id_a;            // taker id / subject id
    std::uint64_t id_b;            // maker id (Trade) or client_ref echo
    std::int64_t  price;           // trade px / level px
    std::int64_t  qty;             // trade qty / new level total (LevelDelta)
    std::uint64_t ts_match;        // TSC at emission
};
static_assert(sizeof(EngineEvent) == 64);
static_assert(alignof(EngineEvent) == 64);
static_assert(std::is_trivially_copyable_v<EngineEvent>);

}  // namespace ome
