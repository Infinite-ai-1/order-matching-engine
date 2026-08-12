#pragma once

// Mixed New/Cancel/Replace op generator for the differential-oracle
// property test (CLAUDE.md testing doctrine item 2). Roughly mirrors
// BLUEPRINT.md 3.2's bench mix shape (add-heavy, price random walk around
// a moving mid) but isn't required to match it exactly -- this drives a
// correctness property test, not a latency benchmark. A small account
// pool keeps self-trade collisions (E3) reasonably frequent, and a small
// chance of a deliberately negative qty exercises the BadQty reject path
// (E9) on both engines too.
//
// This module only decides WHAT to generate (New with these fields, or
// "cancel/replace one of the currently-live orders"); it does not know
// either engine's internal ids. The harness (oracle_test.cpp) already
// tracks live orders (it has to, to translate ids between the two
// engines), so `target_index` is resolved against the harness's own
// tracking, modulo `live_count`.

#include <cstdint>

#include "types.hpp"
#include "xoshiro256pp.hpp"

namespace ome::oracle {

struct GeneratedOp {
    Op kind = Op::New;
    Side side = Side::Bid;
    OrdType type = OrdType::Limit;
    Ticks price = 0;             // New: limit price (ignored for Market). Replace: new price.
    Lots qty = 0;                // New: qty. Replace: new total qty.
    std::uint32_t account = 0;
    std::uint32_t target_index = 0;  // Cancel/Replace only, mod the harness's live_count
};

class MixedFlowGenerator {
public:
    MixedFlowGenerator(std::uint64_t seed, Ticks band_base, Lots tick_size,
                        std::uint32_t num_accounts) noexcept
        : rng_(seed),
          band_base_(band_base),
          tick_size_(tick_size > 0 ? tick_size : 1),
          num_accounts_(num_accounts > 0 ? num_accounts : 1),
          mid_(band_base + static_cast<Ticks>(kBandTicks / 2)) {}

    // `live_count`: number of currently-resting orders the harness is
    // tracking. Forces a New when zero, regardless of the mix weights,
    // since there is nothing yet to cancel or replace.
    GeneratedOp next(std::uint32_t live_count) noexcept {
        GeneratedOp op{};
        op.account = static_cast<std::uint32_t>(rng_.below(num_accounts_));

        // Price random walk around a moving mid, clamped well inside the
        // band so New/Replace prices are valid far more often than not
        // (the point is realistic flow, not constant rejection).
        mid_ += rng_.range(-2, 2);
        const Ticks lo_clamp = band_base_ + 200;
        const Ticks hi_clamp = band_base_ + static_cast<Ticks>(kBandTicks) - 200;
        if (mid_ < lo_clamp) mid_ = lo_clamp;
        if (mid_ > hi_clamp) mid_ = hi_clamp;

        const std::uint64_t roll = (live_count == 0) ? 0 : rng_.below(100);
        if (live_count == 0 || roll < 55) {
            op.kind = Op::New;
            op.side = (rng_.below(2) == 0) ? Side::Bid : Side::Ask;
            op.type = (rng_.below(10) == 0) ? OrdType::Market : OrdType::Limit;
            op.price = clamp_and_align(mid_ + rng_.range(-20, 20) * tick_size_);
            op.qty = rng_.range(1, 50);
        } else if (roll < 90) {
            op.kind = Op::Cancel;
            op.target_index = static_cast<std::uint32_t>(rng_.below(live_count));
        } else {
            op.kind = Op::Replace;
            op.target_index = static_cast<std::uint32_t>(rng_.below(live_count));
            op.price = clamp_and_align(mid_ + rng_.range(-5, 5) * tick_size_);
            op.qty = rng_.range(1, 50);
        }

        // ~2% of New/Replace ops get a deliberately invalid qty, so the
        // two engines' Reason::BadQty rejection paths get compared too.
        if (op.kind != Op::Cancel && rng_.below(50) == 0) op.qty = -op.qty;

        return op;
    }

private:
    static constexpr std::uint32_t kBandTicks = 1u << 16;  // mirrors ome::BAND_TICKS

    Ticks clamp_and_align(Ticks px) const noexcept {
        if (px < band_base_) px = band_base_;
        const Ticks hi = band_base_ + static_cast<Ticks>(kBandTicks) - 1;
        if (px > hi) px = hi;
        return band_base_ + ((px - band_base_) / tick_size_) * tick_size_;
    }

    Xoshiro256pp rng_;
    Ticks band_base_;
    Lots tick_size_;
    std::uint32_t num_accounts_;
    Ticks mid_;
};

}  // namespace ome::oracle
