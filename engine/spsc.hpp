#pragma once

// SpscRing<T,N>: single-producer/single-consumer ring with cached counterpart
// indices (BLUEPRINT.md 2.2). Four separate cache lines is where the padding
// budget saved by PriceLevel's D1 gets spent: tail_/head_ are the lines the
// two cores genuinely write, and head_cache_/tail_cache_ are private scratch
// so steady-state operation touches only private lines. Acquire/release only,
// power-of-two masking, no CAS, no seq_cst.

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ome {

template <typename T, std::size_t N>
class SpscRing {
    static_assert(std::has_single_bit(N), "N must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>, "ring slots must be trivially copyable");

public:
    SpscRing() = default;
    SpscRing(const SpscRing&) = delete;
    SpscRing& operator=(const SpscRing&) = delete;

    // Producer thread only.
    bool try_push(const T& v) noexcept {
        const std::uint64_t t = tail_.load(std::memory_order_relaxed);
        if (t - head_cache_ == N) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (t - head_cache_ == N) return false;  // full: caller NACKs upstream
        }
        // memcpy, not `buf_[...] = v;`: a plain copy-assignment of a struct
        // with tail padding (e.g. EngineEvent, 56 named bytes padded to 64
        // for alignas(64)) is not guaranteed to touch those padding bytes,
        // so the ring could otherwise retain stale content there. That
        // breaks CLAUDE.md hard constraint #5 (byte-identical event tapes,
        // verified by an FNV-1a hash of the raw bytes) the moment a
        // consumer serializes what it read -- memcpy copies the full
        // sizeof(T) unconditionally, padding included.
        std::memcpy(&buf_[t & (N - 1)], &v, sizeof(T));
        tail_.store(t + 1, std::memory_order_release);
        return true;
    }

    // Consumer thread only.
    bool try_pop(T& out) noexcept {
        const std::uint64_t h = head_.load(std::memory_order_relaxed);
        if (h == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (h == tail_cache_) return false;  // empty
        }
        std::memcpy(&out, &buf_[h & (N - 1)], sizeof(T));
        head_.store(h + 1, std::memory_order_release);
        return true;
    }

    static constexpr std::size_t capacity() noexcept { return N; }

private:
    alignas(64) std::atomic<std::uint64_t> tail_{0};        // line A: producer writes
    alignas(64) std::uint64_t head_cache_{0};                // line B: producer-private
    alignas(64) std::atomic<std::uint64_t> head_{0};         // line C: consumer writes
    alignas(64) std::uint64_t tail_cache_{0};                 // line D: consumer-private
    alignas(64) T buf_[N];
};

}  // namespace ome
