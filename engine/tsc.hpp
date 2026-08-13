#pragma once

// Minimal TSC stamp helper for EngineEvent::ts_match (BLUEPRINT.md 1.6,
// 2.6). Plain __rdtsc(), no lfence: this stamps a moment for LATER
// interval computation by an external harness (send-to-emission spans a
// ring hop and thread scheduling -- thousands of cycles at least), not a
// precisely fenced micro-interval boundary. That stricter discipline
// (lfence+rdtsc / rdtscp+lfence, BLUEPRINT.md 3.1) is a bench/-side
// concern for measuring one code region's own duration; see
// bench/tsc.hpp.
//
// CLAUDE.md hard constraint #3: "Nothing on the hot path reads a wall
// clock; TSC stamps are instrumentation-only and must never influence a
// matching decision." RDTSC is the sanctioned mechanism here (as opposed
// to the forbidden std::chrono wall-clock APIs) precisely because it's
// instrumentation: ts_match is written after every matching decision for
// a message is already final, purely for observability, and nothing
// downstream in engine/ ever reads it back.

#include <cstdint>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace ome {

inline std::uint64_t now_tsc() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    return __rdtsc();
#else
    return 0;  // non-x86: no TSC-equivalent wired up here; ts_match stays 0
#endif
}

}  // namespace ome
