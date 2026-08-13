#include "book.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>

#include "tsc.hpp"

namespace ome {

OrderBook::OrderBook(std::uint32_t pool_capacity, EventRing& events, Ticks band_base,
                      Ticks tick_size, EventRing* md_events)
    : bid_storage_(std::make_unique<PriceLevel[]>(BAND_TICKS)),
      ask_storage_(std::make_unique<PriceLevel[]>(BAND_TICKS)),
      pool_(pool_capacity),
      events_(&events),
      md_events_(md_events),
      band_base_(band_base),
      tick_size_(tick_size) {
    bid_.levels = bid_storage_.get();
    bid_.band_base = band_base_;
    ask_.levels = ask_storage_.get();
    ask_.band_base = band_base_;
}

void OrderBook::on_msg(const InboundMsg& m, AckInfo* ack_info) noexcept {
    switch (m.op) {
        case Op::New:     on_new(m, ack_info);     return;
        case Op::Cancel:  on_cancel(m);             return;
        case Op::Replace: on_replace(m, ack_info); return;
    }
}

void OrderBook::on_new(const InboundMsg& m, AckInfo* ack_info) noexcept {
    process_new(m.price, m.qty, m.side, m.type, m.account, m.client_ref, kNoReplace, ack_info);
}

void OrderBook::on_cancel(const InboundMsg& m) noexcept {
    if (!pool_.is_live(m.target_id)) [[unlikely]] {
        emit(Ev::Reject, m.side, Reason::UnknownOrder, m.account, m.target_id, m.client_ref, 0, 0);
        return;
    }
    const std::uint32_t slot = static_cast<std::uint32_t>(m.target_id);
    Order& o = pool_.at(slot);
    const Side side_kind = o.side;
    const Ticks px = o.price;
    const Lots remaining = o.qty_open;
    const std::uint32_t account = o.account;

    BookSide& side = (side_kind == Side::Bid) ? bid_ : ask_;
    const std::uint32_t idx = level_index(side, px);
    PriceLevel& lvl = side.levels[idx];

    unlink_free(lvl, slot);
    drain_check(side, side_kind, idx, lvl);
    emit(Ev::CancelOk, side_kind, Reason::None, account, m.target_id, m.client_ref, px, remaining);
}

void OrderBook::on_replace(const InboundMsg& m, AckInfo* ack_info) noexcept {
    if (!pool_.is_live(m.target_id)) [[unlikely]] {
        emit(Ev::Reject, m.side, Reason::UnknownOrder, m.account, m.target_id, m.client_ref, 0, 0);
        return;
    }
    const std::uint32_t slot = static_cast<std::uint32_t>(m.target_id);
    Order& o = pool_.at(slot);
    const Side side_kind = o.side;
    const OrdType type = o.type;
    const std::uint32_t account = o.account;
    const Ticks old_price = o.price;
    const Lots old_total = o.qty_total;
    const Lots old_open = o.qty_open;
    const Lots filled = old_total - old_open;

    // Validate the NEW (price, qty) before touching anything: a malformed
    // replace must reject cleanly, leaving the original order live and
    // untouched, not destroy it and then fail to create the replacement.
    const Reason bad = validate(m.price, m.qty, type);
    if (bad != Reason::None) [[unlikely]] {
        emit(Ev::Reject, side_kind, bad, account, m.target_id, m.client_ref, m.price, m.qty);
        return;
    }

    const bool price_changes = (m.price != old_price);
    const bool qty_increases = (m.qty > old_total);

    if (!price_changes && !qty_increases) {
        // Qty decrease (or unchanged): in place, priority kept, same ID.
        if (m.qty < filled) [[unlikely]] {
            emit(Ev::Reject, side_kind, Reason::BadQty, account, m.target_id, m.client_ref, old_price,
                 m.qty);
            return;
        }
        const Lots new_open = m.qty - filled;
        BookSide& side = (side_kind == Side::Bid) ? bid_ : ask_;
        const std::uint32_t idx = level_index(side, old_price);
        PriceLevel& lvl = side.levels[idx];
        lvl.total_qty = fixed::sub_qty(lvl.total_qty, old_open);
        lvl.total_qty = fixed::add_qty(lvl.total_qty, new_open);
        emit_level_delta(side_kind, old_price, lvl.total_qty);
        o.qty_open = new_open;
        o.qty_total = m.qty;
        emit(Ev::Ack, side_kind, Reason::None, account, m.target_id, m.client_ref, old_price, m.qty);
        return;
    }

    // Qty increase or price change: atomic cancel + new, fresh ID/priority.
    BookSide& side = (side_kind == Side::Bid) ? bid_ : ask_;
    const std::uint32_t idx = level_index(side, old_price);
    PriceLevel& lvl = side.levels[idx];
    unlink_free(lvl, slot);
    drain_check(side, side_kind, idx, lvl);
    emit(Ev::CancelOk, side_kind, Reason::ReplacedAway, account, m.target_id, m.client_ref, old_price,
         old_open);

    process_new(m.price, m.qty, side_kind, type, account, m.client_ref, m.target_id, ack_info);
}

void OrderBook::process_new(Ticks price, Lots qty_total, Side side, OrdType type,
                             std::uint32_t account, std::uint64_t client_ref,
                             std::uint64_t replaced_from, AckInfo* ack_info) noexcept {
    // id_b is documented as "client_ref echo" (EngineEvent), except when
    // this call is the new-half of a replace, where E6 requires it to
    // carry the old id instead -- every emit in this function (Reject
    // included) uses the same rule, not just the success-path Ack.
    const std::uint64_t id_b = (replaced_from == kNoReplace) ? client_ref : replaced_from;

    const Reason bad = validate(price, qty_total, type);
    if (bad != Reason::None) [[unlikely]] {
        emit(Ev::Reject, side, bad, account, client_ref, id_b, price, qty_total);
        return;
    }

    const std::uint32_t slot = pool_.alloc();
    if (slot == NIL) [[unlikely]] {
        emit(Ev::Reject, side, Reason::Capacity, account, client_ref, id_b, price, qty_total);
        return;
    }

    Order& taker = pool_.at(slot);
    const std::uint64_t taker_id = taker.id;  // pool seeds id = {gen|slot} at alloc/free time
    if (ack_info != nullptr) {
        ack_info->has_new_id = true;
        ack_info->client_ref = client_ref;
        ack_info->engine_id = taker_id;
    }
    taker.price = price;
    taker.qty_total = qty_total;
    taker.qty_open = qty_total;
    taker.next = NIL;
    taker.prev = NIL;
    taker.account = account;
    taker.side = side;
    taker.type = type;
    taker.flags = 1;  // bit0 = live

    BookSide& contra = (side == Side::Bid) ? ask_ : bid_;
    const Side contra_kind = (side == Side::Bid) ? Side::Ask : Side::Bid;

    // 1. Cross while marketable (BLUEPRINT.md 2.4).
    while (taker.qty_open > 0 && contra.best != NIL) {
        const Ticks best_px = level_price(contra, contra.best);
        const bool marketable =
            (type == OrdType::Market) || (side == Side::Bid ? best_px <= price : best_px >= price);
        if (!marketable) [[likely]] break;

        const std::uint32_t lvl_idx = contra.best;
        PriceLevel& lvl = contra.levels[lvl_idx];
        std::uint32_t cur = lvl.head;
        while (taker.qty_open > 0 && cur != NIL) {
            Order& mk = pool_.at(cur);

            if (mk.account == account) [[unlikely]] {  // STP: CLAUDE.md E3
                cur = stp_resolve(contra_kind, side, lvl, cur, taker.qty_open, taker_id);
                continue;
            }

            const Lots fill = std::min(taker.qty_open, mk.qty_open);
            emit(Ev::Trade, side, Reason::None, account, taker_id, mk.id, best_px, fill);
            mk.qty_open = fixed::sub_qty(mk.qty_open, fill);
            taker.qty_open = fixed::sub_qty(taker.qty_open, fill);
            lvl.total_qty = fixed::sub_qty(lvl.total_qty, fill);
            emit_level_delta(contra_kind, best_px, lvl.total_qty);

            if (mk.qty_open == 0) {
                const std::uint32_t nx = mk.next;
                unlink_free(lvl, cur);
                cur = nx;
            }
        }
        drain_check(contra, contra_kind, lvl_idx, lvl);
    }

    // 2. Rest residual (limit) or expire it (market == IOC, E2/E8).
    if (taker.qty_open > 0) {
        if (type == OrdType::Limit) {
            BookSide& own = (side == Side::Bid) ? bid_ : ask_;
            const std::uint32_t idx = level_index(own, price);
            rest(slot, own, side, idx);
        } else {
            emit(Ev::Expired, side, Reason::Expired, account, taker_id, client_ref, price,
                 taker.qty_open);
            pool_.free(slot);
        }
    } else {
        // Fully filled: never rested, free the slot now.
        pool_.free(slot);
    }

    emit(Ev::Ack, side, Reason::None, account, taker_id, id_b, price, qty_total);
}

void OrderBook::rest(std::uint32_t slot, BookSide& side, Side side_kind, std::uint32_t idx) noexcept {
    PriceLevel& lvl = side.levels[idx];
    Order& o = pool_.at(slot);
    const bool was_empty = (lvl.count == 0);
    o.next = NIL;
    if (was_empty) {
        // A never-touched level's tail is zero-initialized, not NIL -- must
        // not be read as a real predecessor slot.
        o.prev = NIL;
        lvl.head = slot;
    } else {
        o.prev = lvl.tail;
        pool_.at(lvl.tail).next = slot;
    }
    lvl.tail = slot;
    lvl.count += 1;
    lvl.total_qty = fixed::add_qty(lvl.total_qty, o.qty_open);
    emit_level_delta(side_kind, level_price(side, idx), lvl.total_qty);

    if (was_empty) {
        bm_set(side, idx);
        if (side.best == NIL || price_better(side_kind, idx, side.best)) side.best = idx;
    }
}

void OrderBook::unlink_free(PriceLevel& lvl, std::uint32_t slot) noexcept {
    Order& o = pool_.at(slot);
    // Skip the subtract-and-emit when qty_open is already 0: that's
    // exactly the fully-filled-maker path (matching loop zeroes qty_open
    // right before calling this), where the fill loop's own
    // emit_level_delta already reported this level's post-fill total --
    // sub_qty(total, 0) would be a numeric no-op anyway, so this also
    // avoids a redundant duplicate MD write, not just redundant work.
    if (o.qty_open != 0) {
        lvl.total_qty = fixed::sub_qty(lvl.total_qty, o.qty_open);
        emit_level_delta(o.side, o.price, lvl.total_qty);
    }
    if (o.prev != NIL) pool_.at(o.prev).next = o.next; else lvl.head = o.next;
    if (o.next != NIL) pool_.at(o.next).prev = o.prev; else lvl.tail = o.prev;
    lvl.count -= 1;
    pool_.free(slot);
}

void OrderBook::drain_check(BookSide& side, Side kind, std::uint32_t idx, PriceLevel& lvl) noexcept {
    if (lvl.count == 0) {
        bm_clear(side, idx);
        if (side.best == idx) side.best = bm_next(side, kind);
    }
}

std::uint32_t OrderBook::stp_resolve(Side maker_kind, Side taker_kind, PriceLevel& lvl,
                                      std::uint32_t mk_slot, Lots& qty,
                                      std::uint64_t taker_id) noexcept {
    Order& mk = pool_.at(mk_slot);
    const std::uint32_t account = mk.account;  // == taker's account, by the STP trigger
    const std::uint64_t mk_id = mk.id;
    const Ticks px = mk.price;
    const StpPolicy policy = stp_policy_of(account);

    switch (policy) {
        case StpPolicy::CancelNewest: {
            // Cancel the entire incoming (taker) remainder; maker untouched.
            emit(Ev::CancelOk, taker_kind, Reason::StpCancelNewest, account, taker_id, mk_id, px, qty);
            qty = 0;
            return NIL;
        }
        case StpPolicy::CancelOldest: {
            // Cancel the resting maker; continue matching against the next one.
            const std::uint32_t nx = mk.next;
            emit(Ev::CancelOk, maker_kind, Reason::StpCancelOldest, account, mk_id, taker_id, px,
                 mk.qty_open);
            unlink_free(lvl, mk_slot);
            return nx;
        }
        case StpPolicy::CancelBoth: {
            emit(Ev::CancelOk, maker_kind, Reason::StpCancelBoth, account, mk_id, taker_id, px,
                 mk.qty_open);
            unlink_free(lvl, mk_slot);
            emit(Ev::CancelOk, taker_kind, Reason::StpCancelBoth, account, taker_id, mk_id, px, qty);
            qty = 0;
            return NIL;
        }
        case StpPolicy::DecrementAndCancel: {
            if (mk.qty_open > qty) {
                // Maker (larger) decremented by the taker's (smaller) qty;
                // taker's remainder is fully canceled.
                lvl.total_qty = fixed::sub_qty(lvl.total_qty, qty);
                mk.qty_open = fixed::sub_qty(mk.qty_open, qty);
                emit_level_delta(maker_kind, px, lvl.total_qty);
                emit(Ev::CancelOk, taker_kind, Reason::StpDecrementCancel, account, taker_id, mk_id, px,
                     qty);
                qty = 0;
                return NIL;
            }
            if (mk.qty_open < qty) {
                // Maker (smaller) fully canceled; taker's remainder is
                // decremented by the maker's qty and keeps matching.
                const std::uint32_t nx = mk.next;
                const Lots mk_qty = mk.qty_open;
                emit(Ev::CancelOk, maker_kind, Reason::StpDecrementCancel, account, mk_id, taker_id, px,
                     mk_qty);
                unlink_free(lvl, mk_slot);
                qty = fixed::sub_qty(qty, mk_qty);
                return nx;
            }
            // Equal: both fully canceled.
            emit(Ev::CancelOk, maker_kind, Reason::StpDecrementCancel, account, mk_id, taker_id, px,
                 mk.qty_open);
            unlink_free(lvl, mk_slot);
            emit(Ev::CancelOk, taker_kind, Reason::StpDecrementCancel, account, taker_id, mk_id, px,
                 qty);
            qty = 0;
            return NIL;
        }
    }
    return NIL;  // unreachable
}

Reason OrderBook::validate(Ticks price, Lots qty, OrdType type) const noexcept {
    if (qty <= 0) [[unlikely]] return Reason::BadQty;
    if (type == OrdType::Market) return Reason::None;  // no limit price to check
    if (!fixed::in_band(price, band_base_, BAND_TICKS)) [[unlikely]] return Reason::OutOfBand;
    if (!fixed::tick_aligned(price, band_base_, tick_size_)) [[unlikely]] return Reason::NotTickAligned;
    return Reason::None;
}

void OrderBook::emit(Ev kind, Side side, Reason reason, std::uint32_t account, std::uint64_t id_a,
                      std::uint64_t id_b, Ticks price, Lots qty) noexcept {
    // Explicit zero-fill, not `EngineEvent ev{};`: alignas(64) pads the 56
    // named bytes out to 64, and aggregate value-initialization zeroing
    // that trailing padding is not something codegen reliably guarantees
    // in practice across translation units -- and CLAUDE.md hard
    // constraint #5 (byte-identical event tapes, verified by FNV-1a hash
    // of the raw bytes) means stray padding content is a determinism bug,
    // not a harmless don't-care.
    EngineEvent ev;
    std::memset(&ev, 0, sizeof(ev));
    ev.seq = next_seq_++;
    ev.kind = kind;
    ev.side = side;
    ev.reason = static_cast<std::uint8_t>(reason);
    ev._r0 = 0;
    ev.account = account;
    ev.id_a = id_a;
    ev.id_b = id_b;
    ev.price = price;
    ev.qty = qty;
    ev.ts_match = now_tsc();  // instrumentation only (CLAUDE.md hard constraint #3); see engine/tsc.hpp
    [[maybe_unused]] const bool pushed = events_->try_push(ev);
    assert(pushed && "event ring overflow -- size EventRing larger for this workload");

    // M5 (docs/decisions/003): mirror every non-Reject event onto the MD
    // ring too, so the L3 fanout (md/l3_fanout.hpp) sees the full order
    // lifecycle -- Reject never touched book state, so it carries nothing
    // an MD subscriber needs. Same fields, no reformatting (BLUEPRINT
    // [D6]/"zero-copy"): this is a second physical SPSC ring, so it is a
    // second 64B write, not a second consumer of the report ring (which
    // would violate the single-consumer SPSC contract).
    //
    // The MD copy gets its OWN seq (next_md_seq_), not a reuse of the
    // report-ring seq just assigned above: whether md_events_ is wired at
    // all must never perturb the report ring's own seq numbering, which
    // every checked-in golden-tape hash constant (tests/golden_tapes.hpp)
    // was derived from with no MD ring in the picture. Two independent
    // rings, two independent monotonic sequences -- BLUEPRINT.md 2.6 only
    // requires each egress stream be internally monotonic, not that
    // different physical rings share one global counter.
    //
    // memcpy, not `EngineEvent md_ev = ev;`: a plain struct copy of a
    // padded alignas(64) type is not guaranteed to propagate every byte on
    // this toolchain (see project memory: this exact class of bug, twice
    // already). memcpy first, then overwrite just .seq.
    if (md_events_ != nullptr && kind != Ev::Reject) {
        EngineEvent md_ev;
        std::memcpy(&md_ev, &ev, sizeof(EngineEvent));
        md_ev.seq = next_md_seq_++;
        [[maybe_unused]] const bool pushed_md = md_events_->try_push(md_ev);
        assert(pushed_md && "MD event ring overflow -- size the MD ring larger for this workload");
    }
}

void OrderBook::emit_level_delta(Side side, Ticks price, Lots new_total_qty) noexcept {
    if (md_events_ == nullptr) return;
    EngineEvent ev;
    std::memset(&ev, 0, sizeof(ev));
    ev.seq = next_md_seq_++;  // MD ring's own private sequence; see emit()'s comment
    ev.kind = Ev::LevelDelta;
    ev.side = side;
    ev.reason = static_cast<std::uint8_t>(Reason::None);
    ev._r0 = 0;
    ev.account = 0;    // book-level event, not order-specific
    ev.id_a = 0;
    ev.id_b = 0;
    ev.price = price;
    ev.qty = new_total_qty;
    ev.ts_match = now_tsc();
    [[maybe_unused]] const bool pushed = md_events_->try_push(ev);
    assert(pushed && "MD event ring overflow -- size the MD ring larger for this workload");
}

void OrderBook::set_stp_policy(std::uint32_t account, StpPolicy policy) noexcept {
    assert(account < kMaxAccounts);
    if (account < kMaxAccounts) stp_policy_[account] = policy;
}

std::optional<Ticks> OrderBook::best_price(Side s) const noexcept {
    const BookSide& side = (s == Side::Bid) ? bid_ : ask_;
    if (side.best == NIL) return std::nullopt;
    return level_price(side, side.best);
}

const PriceLevel& OrderBook::level_at(Side s, Ticks price) const noexcept {
    const BookSide& side = (s == Side::Bid) ? bid_ : ask_;
    return side.levels[level_index(side, price)];
}

const Order* OrderBook::find(std::uint64_t id) const noexcept {
    if (!pool_.is_live(id)) return nullptr;
    return &pool_.at(static_cast<std::uint32_t>(id));
}

std::uint32_t OrderBook::level_head_slot(Side s, Ticks price) const noexcept {
    const BookSide& side = (s == Side::Bid) ? bid_ : ask_;
    return side.levels[level_index(side, price)].head;
}

std::uint32_t OrderBook::level_tail_slot(Side s, Ticks price) const noexcept {
    const BookSide& side = (s == Side::Bid) ? bid_ : ask_;
    return side.levels[level_index(side, price)].tail;
}

bool OrderBook::level_bit_set(Side s, Ticks price) const noexcept {
    const BookSide& side = (s == Side::Bid) ? bid_ : ask_;
    return bm_test(side, level_index(side, price));
}

bool OrderBook::bitmap_consistent(Side s) const noexcept {
    return bitmap_internally_consistent(s == Side::Bid ? bid_ : ask_);
}

}  // namespace ome
