#include "conflator.hpp"

#include <bit>

namespace ome::md {

Conflator::Conflator(ome::Ticks band_base) {
    bid_dirty_.band_base = band_base;
    ask_dirty_.band_base = band_base;
}

void Conflator::mark_dirty(ome::Side s, ome::Ticks price) noexcept {
    ome::BookSide& dirty = (s == ome::Side::Bid) ? bid_dirty_ : ask_dirty_;
    ome::bm_set(dirty, ome::level_index(dirty, price));
}

std::uint32_t Conflator::flush(const ShadowLadder& ladder, DepthFrame& out) noexcept {
    out.seq = ladder.last_seq();
    out.count = 0;
    flush_side(ome::Side::Bid, bid_dirty_, ladder, out);
    if (out.count < kMaxDepthFrameEntries) flush_side(ome::Side::Ask, ask_dirty_, ladder, out);
    return out.count;
}

void Conflator::flush_side(ome::Side s, ome::BookSide& dirty, const ShadowLadder& ladder,
                            DepthFrame& out) noexcept {
    ome::LevelBitmap& bm = dirty.bm;
    while (out.count < kMaxDepthFrameEntries && bm.l0 != 0) {
        const auto i1 = static_cast<std::uint32_t>(std::countr_zero(bm.l0));
        const auto b1 = static_cast<std::uint32_t>(std::countr_zero(bm.l1[i1]));
        const std::uint32_t i2 = i1 * 64u + b1;
        const auto b2 = static_cast<std::uint32_t>(std::countr_zero(bm.l2[i2]));
        const std::uint32_t idx = i2 * 64u + b2;

        const ome::Ticks price = ome::level_price(dirty, idx);
        out.entries[out.count++] = DepthFrame::Entry{s, price, ladder.total_qty_at(s, price)};

        ome::bm_clear(dirty, idx);  // cascades l2/l1/l0 correctly, re-read next iteration
    }
}

}  // namespace ome::md
