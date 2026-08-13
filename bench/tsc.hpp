#pragma once

// TSC discipline for interval measurement (BLUEPRINT.md 3.1): lfence+rdtsc
// for interval start, rdtscp+lfence for interval end -- the canonical
// pattern that stops the out-of-order core from hoisting work across the
// measurement boundary. Distinct from engine/tsc.hpp's now_tsc(), which is
// a plain unfenced stamp meant for a long-span delta (send-to-emission
// across a ring hop and thread scheduling), not a tightly-fenced
// micro-interval boundary around one code region.
//
// This is bench/ tooling, not engine/: std::chrono and the rest of the
// standard library are fair game for cold-path calibration here (BLUEPRINT
// 3.1's calibration step explicitly runs once at harness init, not per
// sample).

#include <chrono>
#include <cstdint>
#include <thread>

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#include <immintrin.h>
#endif

namespace ome::bench {

// lfence before start: stops prior out-of-order work from being hoisted
// past the boundary.
inline std::uint64_t tsc_begin() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    _mm_lfence();
    return __rdtsc();
#else
    return 0;
#endif
}

// rdtscp waits for prior in-flight instructions to retire before reading;
// the trailing lfence stops SUBSEQUENT work from being hoisted backward
// past the boundary. `aux` (the IA32_TSC_AUX-derived core/socket id) is
// discarded here -- BLUEPRINT.md 3.1 notes it "lets the harness discard
// samples that migrated cores," a per-sample concern for replay_bench,
// not this shared primitive.
inline std::uint64_t tsc_end() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    unsigned aux = 0;
    const std::uint64_t t = __rdtscp(&aux);
    _mm_lfence();
    return t;
#else
    return 0;
#endif
}

// Like tsc_end() but also reports the aux value, so callers can detect a
// sample that migrated cores mid-measurement (BLUEPRINT.md 3.1: "a
// nonzero count is itself a config failure signal" once genuinely pinned).
inline std::uint64_t tsc_end_aux(unsigned& aux) noexcept {
#if defined(__x86_64__) || defined(__i386__)
    const std::uint64_t t = __rdtscp(&aux);
    _mm_lfence();
    return t;
#else
    aux = 0;
    return 0;
#endif
}

// True iff the CPU reports an invariant TSC (CPUID leaf 0x80000007, EDX
// bit 8) -- the hardware-level fact Linux's /proc/cpuinfo constant_tsc /
// nonstop_tsc flags are themselves derived from. Checked directly via
// CPUID here (portable across Linux and Windows) rather than parsing
// /proc/cpuinfo, which doesn't exist off Linux; BLUEPRINT.md 3.1: "Startup
// checks... and aborts the bench if absent -- without the invariant TSC
// the numbers are fiction."
inline bool has_invariant_tsc() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (!__get_cpuid(0x80000000u, &eax, &ebx, &ecx, &edx)) return false;
    if (eax < 0x80000007u) return false;  // extended leaf unsupported
    if (!__get_cpuid(0x80000007u, &eax, &ebx, &ecx, &edx)) return false;
    return (edx & (1u << 8)) != 0;
#else
    return false;
#endif
}

// Cycles-per-nanosecond, calibrated against std::chrono::steady_clock (a
// portable monotonic clock) over roughly `window_ms` milliseconds. Call
// once at harness startup, off any measured interval.
inline double calibrate_cycles_per_ns(int window_ms = 1000) noexcept {
    const auto wall_start = std::chrono::steady_clock::now();
    const std::uint64_t cycle_start = tsc_begin();
    std::this_thread::sleep_for(std::chrono::milliseconds(window_ms));
    const std::uint64_t cycle_end = tsc_end();
    const auto wall_end = std::chrono::steady_clock::now();

    const double ns = std::chrono::duration<double, std::nano>(wall_end - wall_start).count();
    const double cycles = static_cast<double>(cycle_end - cycle_start);
    return ns > 0.0 ? cycles / ns : 0.0;
}

}  // namespace ome::bench
