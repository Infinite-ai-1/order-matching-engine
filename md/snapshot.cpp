#include "snapshot.hpp"

#include <cstddef>
#include <cstring>

#include "ladder.hpp"

#if defined(__AVX2__)
#include <immintrin.h>
#define OME_MD_HAVE_AVX2_STREAM 1
#endif

namespace ome::md {

namespace {

// Copies `n` bytes from `src` to `dst` using non-temporal (streaming) 32B
// stores plus a trailing sfence (BLUEPRINT.md [D6]). Falls back to a plain
// memcpy when AVX2 isn't available at compile time -- NT stores are a
// cache-pollution optimization on top of an otherwise-identical byte
// sequence, not something correctness depends on. Any tail not a multiple
// of 32B is copied with a regular memcpy either way.
void stream_copy(void* dst, const void* src, std::size_t n) noexcept {
#if defined(OME_MD_HAVE_AVX2_STREAM)
    auto* d = static_cast<__m256i*>(dst);
    const auto* s = static_cast<const __m256i*>(src);
    const std::size_t blocks = n / 32;
    for (std::size_t i = 0; i < blocks; ++i) {
        const __m256i v = _mm256_loadu_si256(s + i);
        _mm256_stream_si256(d + i, v);
    }
    _mm_sfence();
    const std::size_t done = blocks * 32;
    if (done < n) {
        std::memcpy(static_cast<unsigned char*>(dst) + done,
                    static_cast<const unsigned char*>(src) + done, n - done);
    }
#else
    std::memcpy(dst, src, n);
#endif
}

// Walks `ladder`'s side `s` best-to-worst (via a LOCAL copy of its
// occupancy bitmap, so the walk's destructive bm_clear()s never touch the
// ladder itself) and fills up to kSnapshotDepthLevels entries into `dst`.
// bm_next/bm_clear/level_price only ever read/write .bm and .band_base on
// the BookSide they're given (never .levels or .best), so a bare
// zero-initialized BookSide with just those two fields set is a complete,
// safe stand-in for this walk.
void collect_top_levels(const ShadowLadder& ladder, ome::Side s, SnapshotFrame::Entry* dst,
                         std::uint32_t& count) noexcept {
    ome::BookSide walk{};
    walk.band_base = ladder.band_base();
    walk.bm = ladder.raw_side(s).bm;

    count = 0;
    while (count < kSnapshotDepthLevels) {
        const std::uint32_t idx = ome::bm_next(walk, s);
        if (idx == ome::NIL) break;
        const ome::Ticks price = ome::level_price(walk, idx);
        dst[count].price = price;
        dst[count].qty = ladder.total_qty_at(s, price);
        ++count;
        ome::bm_clear(walk, idx);
    }
}

}  // namespace

void serialize_snapshot_nt(const ShadowLadder& ladder, SnapshotFrame& out) noexcept {
    // Built up with ordinary stores in a local staging frame first, then
    // handed to stream_copy() in one shot -- one true streaming burst for
    // the whole frame, not one per level.
    SnapshotFrame staging;
    staging.seq = ladder.last_seq();
    collect_top_levels(ladder, ome::Side::Bid, staging.bids, staging.bid_count);
    collect_top_levels(ladder, ome::Side::Ask, staging.asks, staging.ask_count);

    stream_copy(&out, &staging, sizeof(SnapshotFrame));
}

void load_snapshot(const SnapshotFrame& frame, ShadowLadder& ladder) noexcept {
    ladder.reset();
    for (std::uint32_t i = 0; i < frame.bid_count; ++i) {
        ladder.set_level(ome::Side::Bid, frame.bids[i].price, frame.bids[i].qty);
    }
    for (std::uint32_t i = 0; i < frame.ask_count; ++i) {
        ladder.set_level(ome::Side::Ask, frame.asks[i].price, frame.asks[i].qty);
    }
    ladder.set_last_seq(frame.seq);
}

RecoveringL2Consumer::RecoveringL2Consumer(ome::Ticks band_base) : ladder_(band_base) {}

bool RecoveringL2Consumer::apply_delta(const ome::EngineEvent& ev) noexcept {
    if (awaiting_snapshot_) return false;  // still desynced, waiting for a snapshot
    if (ev.seq != expected_next_) {
        awaiting_snapshot_ = true;
        ++gaps_detected_;
        return false;
    }
    ladder_.apply(ev);
    expected_next_ = ev.seq + 1;
    return true;
}

void RecoveringL2Consumer::apply_snapshot(const SnapshotFrame& frame) noexcept {
    load_snapshot(frame, ladder_);
    expected_next_ = frame.seq + 1;
    awaiting_snapshot_ = false;
}

}  // namespace ome::md
