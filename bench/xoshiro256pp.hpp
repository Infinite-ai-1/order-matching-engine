#pragma once

// xoshiro256++ (Blackman & Vigna, public domain). Deterministic: same seed
// produces the same stream of draws, so a bench run is reproducible given
// its seed. Seeded via SplitMix64 to fill the 256-bit state from a single
// 64-bit seed, the standard practice for this generator family (avoids an
// all-zero state and decorrelates the initial words).
//
// A duplicate of tests/oracle/xoshiro256pp.hpp: bench/ deliberately
// doesn't depend on tests/ (production/tooling code shouldn't reach into
// test-only headers), so this small, self-contained utility is copied
// rather than shared across that boundary.

#include <cstdint>

namespace ome::bench {

class Xoshiro256pp {
public:
    explicit Xoshiro256pp(std::uint64_t seed) noexcept {
        std::uint64_t sm = seed;
        for (auto& word : s_) word = splitmix64(sm);
    }

    std::uint64_t next() noexcept {
        const std::uint64_t result = rotl(s_[0] + s_[3], 23) + s_[0];
        const std::uint64_t t = s_[1] << 17;
        s_[2] ^= s_[0];
        s_[3] ^= s_[1];
        s_[1] ^= s_[2];
        s_[0] ^= s_[3];
        s_[2] ^= t;
        s_[3] = rotl(s_[3], 45);
        return result;
    }

    // Uniform in [0, bound). Rejection-free biased modulo is fine here:
    // this drives a test generator, not a cryptographic or statistically
    // rigorous sampler.
    std::uint64_t below(std::uint64_t bound) noexcept { return bound == 0 ? 0 : next() % bound; }

    // Uniform in [lo, hi], inclusive both ends.
    std::int64_t range(std::int64_t lo, std::int64_t hi) noexcept {
        return lo + static_cast<std::int64_t>(below(static_cast<std::uint64_t>(hi - lo + 1)));
    }

private:
    static std::uint64_t rotl(std::uint64_t x, int k) noexcept { return (x << k) | (x >> (64 - k)); }

    static std::uint64_t splitmix64(std::uint64_t& state) noexcept {
        state += 0x9E3779B97F4A7C15ull;
        std::uint64_t z = state;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }

    std::uint64_t s_[4];
};

}  // namespace ome::bench
