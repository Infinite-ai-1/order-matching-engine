#pragma once

// Fixed-point tick/lot arithmetic. Hard constraint (CLAUDE.md #3): the tokens
// `float` and `double` may never appear in engine/ sources. Every price is an
// int64_t tick count, every quantity an int64_t lot count, and every product
// (notional, qty accumulation) is range-checked in __int128 before narrowing
// back to int64_t. Debug builds assert on any narrowing; release trusts the
// gateway/matcher precondition that operands stay in band (BLUEPRINT.md 1.1).

#include <cstdint>
#include <climits>
#include <cassert>

namespace ome {

using Ticks = std::int64_t;  // price, in integer ticks
using Lots  = std::int64_t;  // quantity, in integer lots

namespace fixed {

inline constexpr __int128 kInt64Min = static_cast<__int128>(INT64_MIN);
inline constexpr __int128 kInt64Max = static_cast<__int128>(INT64_MAX);

// price * qty -> notional. __int128 intermediate, range-checked narrow.
inline int64_t notional(Ticks price, Lots qty) noexcept {
    const __int128 wide = static_cast<__int128>(price) * static_cast<__int128>(qty);
    assert(wide >= kInt64Min && wide <= kInt64Max);
    return static_cast<int64_t>(wide);
}

// Overflow-checked addition for qty aggregation (level totals, fill sums).
inline int64_t add_qty(int64_t a, int64_t b) noexcept {
    const __int128 wide = static_cast<__int128>(a) + static_cast<__int128>(b);
    assert(wide >= kInt64Min && wide <= kInt64Max);
    return static_cast<int64_t>(wide);
}

// Overflow-checked subtraction, symmetric with add_qty.
inline int64_t sub_qty(int64_t a, int64_t b) noexcept {
    const __int128 wide = static_cast<__int128>(a) - static_cast<__int128>(b);
    assert(wide >= kInt64Min && wide <= kInt64Max);
    return static_cast<int64_t>(wide);
}

// True iff `px` sits on a tick boundary of `tick_size` relative to `band_base`.
inline bool tick_aligned(Ticks px, Ticks band_base, int64_t tick_size) noexcept {
    return tick_size > 0 && ((px - band_base) % tick_size) == 0;
}

// True iff `px` falls inside the half-open band [band_base, band_base + band_ticks).
inline bool in_band(Ticks px, Ticks band_base, int64_t band_ticks) noexcept {
    return px >= band_base && px < band_base + static_cast<Ticks>(band_ticks);
}

}  // namespace fixed
}  // namespace ome
