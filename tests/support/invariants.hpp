#pragma once

// Invariant suite (CLAUDE.md testing doctrine item 1): structural checks on
// OrderBook's CURRENT state, meant to run after every operation in dev test
// builds. Conservation (item 4: filled+open+canceled == qty_total) is a
// history-based invariant, not a state invariant -- it's tracked by
// whoever is watching the event stream over time (see oracle_test.cpp's
// ConservationLedger), not here.
//
// Returns ::testing::AssertionResult (GTest's idiomatic predicate-assertion
// type) so callers can write EXPECT_TRUE(check_level(book, ...)) and get a
// descriptive failure message for free.

#include <cstdint>

#include <gtest/gtest.h>

#include "book.hpp"

namespace ome::testing {

// Book never crossed: best_bid < best_ask whenever both sides are non-empty.
inline ::testing::AssertionResult check_not_crossed(const OrderBook& book) {
    const auto bid = book.best_price(Side::Bid);
    const auto ask = book.best_price(Side::Ask);
    if (bid.has_value() && ask.has_value() && !(*bid < *ask)) {
        return ::testing::AssertionFailure()
               << "book crossed: best_bid=" << *bid << " best_ask=" << *ask;
    }
    return ::testing::AssertionSuccess();
}

// Per touched level: sum(qty_open) == total_qty, count matches a walk of
// the FIFO chain, the chain is a consistent doubly-linked list (head ..
// tail, each node's prev correctly points to its predecessor), and the
// leaf bitmap bit mirrors occupancy (count != 0).
inline ::testing::AssertionResult check_level(const OrderBook& book, Side side, Ticks price) {
    const PriceLevel& lvl = book.level_at(side, price);
    const std::uint32_t head = book.level_head_slot(side, price);
    const std::uint32_t tail = book.level_tail_slot(side, price);
    const bool bit = book.level_bit_set(side, price);

    if (lvl.count == 0) {
        if (head != NIL || tail != NIL) {
            return ::testing::AssertionFailure()
                   << "level " << price << " has count 0 but head/tail not NIL";
        }
        if (bit) {
            return ::testing::AssertionFailure()
                   << "level " << price << " has count 0 but bitmap bit is set";
        }
        if (lvl.total_qty != 0) {
            return ::testing::AssertionFailure()
                   << "level " << price << " has count 0 but total_qty=" << lvl.total_qty;
        }
        return ::testing::AssertionSuccess();
    }

    if (!bit) {
        return ::testing::AssertionFailure()
               << "level " << price << " has count " << lvl.count << " but bitmap bit is clear";
    }

    std::uint32_t prev_slot = NIL;
    std::uint32_t cur = head;
    std::uint32_t n = 0;
    std::int64_t sum = 0;
    while (cur != NIL) {
        const Order& o = book.order_at_slot(cur);
        if (o.prev != prev_slot) {
            return ::testing::AssertionFailure()
                   << "level " << price << " FIFO broken at slot " << cur << ": prev=" << o.prev
                   << " expected " << prev_slot;
        }
        sum += o.qty_open;
        ++n;
        prev_slot = cur;
        cur = o.next;
        if (n > lvl.count) {
            return ::testing::AssertionFailure()
                   << "level " << price << " FIFO walk exceeds count " << lvl.count << " (cycle?)";
        }
    }
    if (prev_slot != tail) {
        return ::testing::AssertionFailure()
               << "level " << price << " walk ended at " << prev_slot << " but tail=" << tail;
    }
    if (n != lvl.count) {
        return ::testing::AssertionFailure()
               << "level " << price << " FIFO walk visited " << n << " orders, count=" << lvl.count;
    }
    if (sum != lvl.total_qty) {
        return ::testing::AssertionFailure()
               << "level " << price << " sum(qty_open)=" << sum << " != total_qty=" << lvl.total_qty;
    }
    return ::testing::AssertionSuccess();
}

// Full 3-tier bitmap consistency scan, both sides. O(occupied words), not
// O(BAND_TICKS) -- cheap, but still meant to run periodically rather than
// after literally every op in a multi-million-op run (see oracle_test.cpp).
inline ::testing::AssertionResult check_bitmap_full(const OrderBook& book) {
    if (!book.bitmap_consistent(Side::Bid)) {
        return ::testing::AssertionFailure() << "bid bitmap internally inconsistent";
    }
    if (!book.bitmap_consistent(Side::Ask)) {
        return ::testing::AssertionFailure() << "ask bitmap internally inconsistent";
    }
    return ::testing::AssertionSuccess();
}

}  // namespace ome::testing
