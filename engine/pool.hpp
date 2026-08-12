#pragma once

// OrderPool: matcher-owned slab + LIFO free list with generation-tagged IDs
// (BLUEPRINT.md 1.5, [D3]). Single-threaded, no atomics -- only the matcher
// thread ever touches it (CLAUDE.md hard constraint #6). alloc()/free() are
// O(1) and allocate nothing; the only heap allocation happens once, in the
// constructor, before HotPathGuard is armed (CLAUDE.md hard constraint #1;
// "ownership lives in the pool and in std::unique_ptr during init only" per
// hard constraint #2).

#include <cassert>
#include <cstdint>
#include <memory>

#include "types.hpp"

namespace ome {

class OrderPool {
public:
    explicit OrderPool(std::uint32_t capacity)
        : slab_(std::make_unique<Order[]>(capacity)), cap_(capacity) {
        // Touch every slot once at init: seeds id = {generation:0 | slot} so
        // both the bump-allocation path and the free-list path can rely on
        // slab_[s].id already holding the correct token, and (as a side
        // effect) faults every page in now rather than on the hot path.
        for (std::uint32_t s = 0; s < cap_; ++s) {
            slab_[s].id = s;
        }
    }

    OrderPool(const OrderPool&) = delete;
    OrderPool& operator=(const OrderPool&) = delete;

    // O(1). Prefers the free list: a just-freed slot is hot in L1/L2 (LIFO
    // temporal locality). Returns NIL on exhaustion -- a business reject,
    // never an allocation (CLAUDE.md E7).
    std::uint32_t alloc() noexcept {
        if (free_head_ != NIL) [[likely]] {
            const std::uint32_t s = free_head_;
            free_head_ = slab_[s].next;
            return s;  // slab_[s].id already holds {gen|s}
        }
        if (high_water_ < cap_) return high_water_++;  // slab_[s].id already holds {gen|s}
        return NIL;  // exhaustion => business reject, never allocate
    }

    // O(1). Bumps generation so every stale reference to this slot dies on
    // one compare (ABA-safe for 2^32 generations per slot).
    void free(std::uint32_t s) noexcept {
        assert(s < cap_);
        slab_[s].id += (std::uint64_t{1} << 32);
        slab_[s].flags = 0;
        slab_[s].next = free_head_;
        free_head_ = s;
    }

    // The entire cancel/replace lookup: one 8-byte load, one compare. `id`
    // is untrusted wire input, so the slot bound is checked unconditionally
    // (not just in debug) -- an out-of-range slot must reject, never read
    // out of bounds (CLAUDE.md E5).
    bool is_live(std::uint64_t id) const noexcept {
        const std::uint32_t slot = static_cast<std::uint32_t>(id);
        if (slot >= cap_) [[unlikely]] return false;
        return slab_[slot].id == id;
    }

    // Internal accessor: caller must already hold a validated slot (via
    // is_live, or a FIFO next/prev pointer the matcher itself maintains).
    Order& at(std::uint32_t s) noexcept {
        assert(s < cap_);
        return *std::assume_aligned<64>(slab_.get() + s);
    }
    const Order& at(std::uint32_t s) const noexcept {
        assert(s < cap_);
        return *std::assume_aligned<64>(slab_.get() + s);
    }

    std::uint32_t capacity() const noexcept { return cap_; }

private:
    std::unique_ptr<Order[]> slab_;
    std::uint32_t free_head_ = NIL;
    std::uint32_t high_water_ = 0;
    std::uint32_t cap_;
};

}  // namespace ome
