#include "shadow_ladder.hpp"

#include <cstring>

namespace ome::md {

ShadowLadder::ShadowLadder(ome::Ticks band_base)
    : bid_storage_(std::make_unique<ome::PriceLevel[]>(ome::BAND_TICKS)),
      ask_storage_(std::make_unique<ome::PriceLevel[]>(ome::BAND_TICKS)),
      band_base_(band_base) {
    bid_.levels = bid_storage_.get();
    bid_.band_base = band_base_;
    ask_.levels = ask_storage_.get();
    ask_.band_base = band_base_;
}

void ShadowLadder::apply(const ome::EngineEvent& ev) noexcept {
    last_seq_ = ev.seq;
    if (ev.kind != ome::Ev::LevelDelta) return;
    set_level(ev.side, ev.price, ev.qty);
}

void ShadowLadder::set_level(ome::Side s, ome::Ticks price, ome::Lots total_qty) noexcept {
    ome::BookSide& side = side_of(s);
    const std::uint32_t idx = ome::level_index(side, price);
    ome::PriceLevel& lvl = side.levels[idx];
    const bool was_occupied = (lvl.total_qty != 0);
    lvl.total_qty = total_qty;
    const bool now_occupied = (lvl.total_qty != 0);

    if (now_occupied && !was_occupied) {
        ome::bm_set(side, idx);
        if (side.best == ome::NIL || ome::price_better(s, idx, side.best)) side.best = idx;
    } else if (!now_occupied && was_occupied) {
        ome::bm_clear(side, idx);
        if (side.best == idx) side.best = ome::bm_next(side, s);
    }
}

std::optional<ome::Ticks> ShadowLadder::best_price(ome::Side s) const noexcept {
    const ome::BookSide& side = side_of(s);
    if (side.best == ome::NIL) return std::nullopt;
    return ome::level_price(side, side.best);
}

ome::Lots ShadowLadder::total_qty_at(ome::Side s, ome::Ticks price) const noexcept {
    const ome::BookSide& side = side_of(s);
    return side.levels[ome::level_index(side, price)].total_qty;
}

bool ShadowLadder::occupied(ome::Side s, ome::Ticks price) const noexcept {
    return total_qty_at(s, price) != 0;
}

const ome::PriceLevel& ShadowLadder::level_at(ome::Side s, ome::Ticks price) const noexcept {
    const ome::BookSide& side = side_of(s);
    return side.levels[ome::level_index(side, price)];
}

void ShadowLadder::reset() noexcept {
    std::memset(bid_storage_.get(), 0, sizeof(ome::PriceLevel) * ome::BAND_TICKS);
    std::memset(ask_storage_.get(), 0, sizeof(ome::PriceLevel) * ome::BAND_TICKS);
    bid_.bm = ome::LevelBitmap{};
    ask_.bm = ome::LevelBitmap{};
    bid_.best = ome::NIL;
    ask_.best = ome::NIL;
}

}  // namespace ome::md
