#pragma once

// OrderBook: single-writer, in-memory limit order book (BLUEPRINT.md 1, 2.4).
// Owns two BookSides (bid/ask) and an OrderPool, and drives match/rest/
// cancel/replace with full event emission per CLAUDE.md's edge-case ledger
// E1-E6, E8-E9. No allocation once construction returns (hard constraint
// #1); this translation unit compiles with -fno-exceptions -fno-rtti (hard
// constraint #2, applied to the `engine` target specifically in
// CMakeLists.txt, not propagated to consumers).

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

#include "fixed.hpp"
#include "ladder.hpp"
#include "pool.hpp"
#include "spsc.hpp"
#include "types.hpp"

namespace ome {

// MD/report egress ring. BLUEPRINT.md 2.1 splits MD vs report onto separate
// physical rings; that split is thread wiring, deferred to M3. M2 is
// single-threaded, so one consumer-agnostic event stream is sufficient here.
inline constexpr std::size_t kEventRingCapacity = 1u << 16;
using EventRing = SpscRing<EngineEvent, kEventRingCapacity>;

// Dense per-account STP policy table (CLAUDE.md E3: "config per account").
// This bounds the config table, not the account value space: an account at
// or past this bound simply gets the specified default (CN) instead of a
// configured override -- it is never rejected on that basis.
inline constexpr std::uint32_t kMaxAccounts = 4096;

// Sentinel for process_new's `replaced_from` parameter meaning "this is a
// genuine New, not the second half of a replace's cancel+new." 0 can't be
// used (generation 0, slot 0 is a legitimate id); NIL as the low 32 bits
// can, because OrderPool::alloc() never returns NIL for a live slot.
inline constexpr std::uint64_t kNoReplace = std::uint64_t{NIL};

// Reports a fresh engine id assigned to a New (or a replace's cancel+new
// half), keyed by the request's own client_ref -- BLUEPRINT.md [D3]'s
// gateway-side client_ref->engine_id map (runtime/gateway.hpp) is
// populated from exactly this, since the matcher is the only thread that
// ever assigns an id. Left untouched (has_new_id stays false) for every
// other outcome: a Reject, a replace-in-place (same id, nothing to
// update), and Cancel. Purely additive/opt-in (default nullptr) so it
// never affects M2-era call sites.
struct AckInfo {
    bool has_new_id = false;
    std::uint64_t client_ref = 0;
    std::uint64_t engine_id = 0;
};

class OrderBook {
public:
    // band_base/tick_size together with the fixed BAND_TICKS width define
    // the valid price band for New/Replace (CLAUDE.md E4). pool_capacity
    // sizes the OrderPool (BLUEPRINT.md 1.5); `events` is the egress sink
    // this book emits into, owned by the caller (test fixture / runtime).
    // `md_events`, if non-null, is a SECOND physical ring (BLUEPRINT.md
    // 2.1's separate --M-> arrow to the MD Publisher, distinct from --R->'s
    // report/journal ring) that additionally receives every LevelDelta
    // (M5; see docs/decisions/003) plus a copy of every non-Reject event.
    // Default nullptr so every M2-M4 call site is unaffected: no second
    // ring, no second write, identical cost to before this parameter
    // existed.
    OrderBook(std::uint32_t pool_capacity, EventRing& events, Ticks band_base = 0,
              Ticks tick_size = 1, EventRing* md_events = nullptr);

    OrderBook(const OrderBook&) = delete;
    OrderBook& operator=(const OrderBook&) = delete;

    // BLUEPRINT.md 2.4 matching-loop entry point. `ack_info`, if non-null,
    // is populated iff this call assigned a fresh engine id (see AckInfo).
    void on_msg(const InboundMsg& m, AckInfo* ack_info = nullptr) noexcept;

    void on_new(const InboundMsg& m, AckInfo* ack_info = nullptr) noexcept;
    void on_cancel(const InboundMsg& m) noexcept;
    void on_replace(const InboundMsg& m, AckInfo* ack_info = nullptr) noexcept;

    // Cold-path config: STP policy per account (default CancelNewest for
    // every account until overridden). Never called from the hot path.
    void set_stp_policy(std::uint32_t account, StpPolicy policy) noexcept;

    // --- Accessors: tests and invariant checks only, never the hot path ---
    std::optional<Ticks> best_price(Side s) const noexcept;
    const PriceLevel& level_at(Side s, Ticks price) const noexcept;
    bool is_live(std::uint64_t id) const noexcept { return pool_.is_live(id); }
    const Order* find(std::uint64_t id) const noexcept;
    Ticks band_base() const noexcept { return band_base_; }
    Ticks tick_size() const noexcept { return tick_size_; }
    static constexpr std::uint32_t band_ticks() noexcept { return BAND_TICKS; }

    // FIFO walk support for the invariant suite / oracle diffing: the head
    // slot of a level (NIL if none), and a raw slot->Order lookup (the
    // caller walks .next itself). Unlike find(), this does not require a
    // live id -- the invariant checker walks by slot while a level is
    // known to be occupied.
    std::uint32_t level_head_slot(Side s, Ticks price) const noexcept;
    std::uint32_t level_tail_slot(Side s, Ticks price) const noexcept;
    const Order& order_at_slot(std::uint32_t slot) const noexcept { return pool_.at(slot); }

    // Bitmap inspection for the invariant suite (CLAUDE.md: "bitmap bits
    // exactly mirror level count != 0, all three tiers").
    bool level_bit_set(Side s, Ticks price) const noexcept;
    bool bitmap_consistent(Side s) const noexcept;

private:
    // Shared by on_new and the cancel+new half of on_replace: runs the full
    // validate/match/rest-or-expire algorithm for a brand-new order.
    // `replaced_from` is kNoReplace for a genuine New, or the old id being
    // replaced away (echoed in the Ack's id_b per E6: "ack carries both
    // IDs").
    void process_new(Ticks price, Lots qty_total, Side side, OrdType type, std::uint32_t account,
                      std::uint64_t client_ref, std::uint64_t replaced_from, AckInfo* ack_info) noexcept;

    // Rests `slot` at the back of level `idx`'s FIFO queue and maintains
    // the bitmap/best (only touched when the level was previously empty).
    void rest(std::uint32_t slot, BookSide& side, Side side_kind, std::uint32_t idx) noexcept;

    // Unlinks `slot` from `lvl`'s FIFO, adjusts count/total_qty by
    // whatever qty_open remains on the order, and frees the pool slot.
    // Does not touch the bitmap/best -- that is a per-level concern the
    // caller resolves once via drain_check after it is done touching the
    // level (matches BLUEPRINT.md 2.4's structure: bitmap/best update once
    // per level visit, not once per order).
    void unlink_free(PriceLevel& lvl, std::uint32_t slot) noexcept;

    // If `lvl` (index `idx` on `side`) has drained to zero orders, clears
    // its bitmap bit and, if it was the cached best, re-derives best from
    // the bitmap. A no-op if the level still has orders.
    void drain_check(BookSide& side, Side kind, std::uint32_t idx, PriceLevel& lvl) noexcept;

    // Self-trade resolution (CLAUDE.md E3), invoked when maker.account ==
    // taker's account. `qty` is the taker's remaining quantity, mutated in
    // place (zeroed if the policy cancels the taker's remainder). Returns
    // the pool slot to resume the FIFO walk from (the maker's old `next`),
    // or NIL if matching against this level should stop. Never emits a
    // Trade.
    std::uint32_t stp_resolve(Side maker_kind, Side taker_kind, PriceLevel& lvl,
                               std::uint32_t mk_slot, Lots& qty, std::uint64_t taker_id) noexcept;

    // Gateway-shaped validation (CLAUDE.md E4, E9), run here because M2 has
    // no separate gateway thread yet (that wiring is M3): qty > 0, and for
    // Limit orders, price in-band and tick-aligned. Market orders have no
    // limit price to check.
    Reason validate(Ticks price, Lots qty, OrdType type) const noexcept;

    void emit(Ev kind, Side side, Reason reason, std::uint32_t account, std::uint64_t id_a,
              std::uint64_t id_b, Ticks price, Lots qty) noexcept;

    // M5: pushes an Ev::LevelDelta{side, price, new_total_qty} onto
    // md_events_ only (never events_ -- LevelDelta has no report/journal
    // consumer). A no-op (single null check) when md_events_ isn't wired,
    // so every M2-M4-era mutation call site pays nothing extra unless MD
    // is actually configured. `side`/`price` are always derivable from the
    // Order or BookSide already in hand at each of the four call sites
    // (rest, the fill loop, unlink_free, stp_resolve's DC branch), so no
    // level-index-to-price plumbing is needed beyond what those call sites
    // already have.
    void emit_level_delta(Side side, Ticks price, Lots new_total_qty) noexcept;

    StpPolicy stp_policy_of(std::uint32_t account) const noexcept {
        return account < kMaxAccounts ? stp_policy_[account] : StpPolicy::CancelNewest;
    }

    std::unique_ptr<PriceLevel[]> bid_storage_;
    std::unique_ptr<PriceLevel[]> ask_storage_;
    OrderPool pool_;
    BookSide bid_;
    BookSide ask_;
    EventRing* events_;
    EventRing* md_events_;
    Ticks band_base_;
    Ticks tick_size_;
    std::uint64_t next_seq_ = 1;
    // Independent of next_seq_ so wiring/unwiring md_events_ never changes
    // the report ring's own seq numbering (which every checked-in golden-
    // tape hash constant is derived from) -- see the comment on emit()'s
    // MD-mirroring block in book.cpp for why this had to be split out.
    std::uint64_t next_md_seq_ = 1;
    std::array<StpPolicy, kMaxAccounts> stp_policy_{};  // value-initialized: all CancelNewest (=0)
};

}  // namespace ome
