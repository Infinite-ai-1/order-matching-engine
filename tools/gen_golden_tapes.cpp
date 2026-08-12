// One-time generator for tests/golden/*.tape (CLAUDE.md testing doctrine
// item 3: "checked-in inbound tapes with checked-in expected event-tape
// hashes, covering every edge case in the ledger"). Run this manually to
// (re)produce the tape files; they are checked in, not regenerated at
// test/build time. After regenerating, update the expected hashes in
// tests/golden_test.cpp (run `tapetool replay <tape>` to get the new hash).
//
// Scenarios that cancel/replace a previously-created order can't hand-
// compute the target id: pool slots recycle LIFO and generation-tag on
// every free (including a taker that fully fills, which briefly allocates
// a slot before freeing it), so the same-looking sequence of New/New/New
// does not produce ids 0,1,2 in general. Instead this drives a REAL
// OrderBook (the same config Replay() in tapetool.cpp uses) while building
// each tape, capturing actual ids from the Ack events as they're emitted,
// so Cancel/Replace targets are always correct by construction.

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "book.hpp"
#include "tape.hpp"

namespace {
using namespace ome;

constexpr std::uint32_t kGoldenPoolCapacity = 64;
constexpr Ticks kGoldenBandBase = 0;
constexpr Ticks kGoldenTickSize = 1;

InboundMsg NewMsg(std::uint64_t client_ref, Side side, OrdType type, Ticks price, Lots qty,
                   std::uint32_t account) {
    InboundMsg m{};
    m.client_ref = client_ref;
    m.price = price;
    m.qty = qty;
    m.account = account;
    m.op = Op::New;
    m.side = side;
    m.type = type;
    return m;
}

InboundMsg CancelMsg(std::uint64_t client_ref, std::uint64_t target_id, std::uint32_t account, Side side) {
    InboundMsg m{};
    m.client_ref = client_ref;
    m.target_id = target_id;
    m.account = account;
    m.op = Op::Cancel;
    m.side = side;
    return m;
}

InboundMsg ReplaceMsg(std::uint64_t client_ref, std::uint64_t target_id, Ticks price, Lots qty,
                       std::uint32_t account, Side side) {
    InboundMsg m{};
    m.client_ref = client_ref;
    m.target_id = target_id;
    m.price = price;
    m.qty = qty;
    m.account = account;
    m.op = Op::Replace;
    m.side = side;
    return m;
}

// Drives a real OrderBook alongside the tape being built, so Cancel/Replace
// messages can target the ACTUAL id the engine assigned to a prior New
// (see file header). Mirrors tapetool.cpp's Replay() config exactly.
class TapeBuilder {
public:
    TapeBuilder() : events_(std::make_unique<EventRing>()), book_(kGoldenPoolCapacity, *events_, kGoldenBandBase, kGoldenTickSize) {
        for (std::uint32_t a = 0; a < 4; ++a) book_.set_stp_policy(a, static_cast<StpPolicy>(a));
    }

    // Sends `m`, appends it to the tape, and returns the id_a of the last
    // Ack this specific message produced (0 if none -- e.g. a pure reject
    // or a plain cancel).
    std::uint64_t send(const InboundMsg& m) {
        tape_.push_back(m);
        book_.on_msg(m);
        std::uint64_t last_ack_id = 0;
        EngineEvent ev;
        while (events_->try_pop(ev)) {
            if (ev.kind == Ev::Ack) last_ack_id = ev.id_a;
        }
        return last_ack_id;
    }

    const std::vector<InboundMsg>& tape() const { return tape_; }

private:
    std::unique_ptr<EventRing> events_;
    OrderBook book_;
    std::vector<InboundMsg> tape_;
};

bool Save(const std::string& name, const std::vector<InboundMsg>& tape) {
    const std::string path = "tests/golden/" + name;
    if (!ome::tools::write_tape(path, tape)) {
        std::fprintf(stderr, "failed to write %s\n", path.c_str());
        return false;
    }
    std::printf("wrote %s (%zu messages)\n", path.c_str(), tape.size());
    return true;
}

}  // namespace

int main() {
    bool ok = true;

    // E1: partial fill decrements in place, keeps priority; full drain
    // unlinks/frees, emits nothing beyond the Trade itself.
    {
        TapeBuilder b;
        b.send(NewMsg(1, Side::Ask, OrdType::Limit, 100, 5, 100));
        b.send(NewMsg(2, Side::Ask, OrdType::Limit, 100, 5, 101));
        b.send(NewMsg(3, Side::Bid, OrdType::Limit, 100, 3, 900));
        b.send(NewMsg(4, Side::Bid, OrdType::Limit, 100, 10, 900));
        ok &= Save("e1_partial_maker.tape", b.tape());
    }

    // E2: multi-level sweep, FIFO within each level, residual rests.
    {
        TapeBuilder b;
        b.send(NewMsg(1, Side::Ask, OrdType::Limit, 100, 5, 100));
        b.send(NewMsg(2, Side::Ask, OrdType::Limit, 101, 5, 100));
        b.send(NewMsg(3, Side::Ask, OrdType::Limit, 102, 5, 100));
        b.send(NewMsg(4, Side::Bid, OrdType::Limit, 102, 17, 900));
        ok &= Save("e2_sweep_3_levels.tape", b.tape());
    }

    // E2/E8: market order partially fills then expires the residual.
    {
        TapeBuilder b;
        b.send(NewMsg(1, Side::Ask, OrdType::Limit, 100, 5, 100));
        b.send(NewMsg(2, Side::Bid, OrdType::Market, 0, 8, 900));
        ok &= Save("e2_market_empties_book.tape", b.tape());
    }

    // E3 CN (account 0 -> StpPolicy::CancelNewest): cancel the incoming
    // remainder in full, maker untouched, no Trade ever printed.
    {
        TapeBuilder b;
        b.send(NewMsg(1, Side::Ask, OrdType::Limit, 100, 5, 0));
        b.send(NewMsg(2, Side::Bid, OrdType::Limit, 100, 8, 0));
        ok &= Save("e3_stp_cancel_newest.tape", b.tape());
    }

    // E3 CO (account 1 -> StpPolicy::CancelOldest): the conflicting maker
    // is canceled; a clean maker behind it absorbs the rest.
    {
        TapeBuilder b;
        b.send(NewMsg(1, Side::Ask, OrdType::Limit, 100, 5, 1));
        b.send(NewMsg(2, Side::Ask, OrdType::Limit, 100, 5, 200));
        b.send(NewMsg(3, Side::Bid, OrdType::Limit, 100, 8, 1));
        ok &= Save("e3_stp_cancel_oldest.tape", b.tape());
    }

    // E3 CB (account 2 -> StpPolicy::CancelBoth).
    {
        TapeBuilder b;
        b.send(NewMsg(1, Side::Ask, OrdType::Limit, 100, 5, 2));
        b.send(NewMsg(2, Side::Bid, OrdType::Limit, 100, 8, 2));
        ok &= Save("e3_stp_cancel_both.tape", b.tape());
    }

    // E3 DC (account 3 -> StpPolicy::DecrementAndCancel), maker larger:
    // maker decremented in place, taker's remainder fully canceled.
    {
        TapeBuilder b;
        b.send(NewMsg(1, Side::Ask, OrdType::Limit, 100, 10, 3));
        b.send(NewMsg(2, Side::Bid, OrdType::Limit, 100, 4, 3));
        ok &= Save("e3_stp_decrement_cancel.tape", b.tape());
    }

    // E4: out-of-band price rejects before touching the book (band_base=0,
    // BAND_TICKS=65536).
    {
        TapeBuilder b;
        b.send(NewMsg(1, Side::Bid, OrdType::Limit, 65536, 10, 100));
        ok &= Save("e4_out_of_band.tape", b.tape());
    }

    // E5: cancel-after-fill, cancel-after-cancel, and cancel targeting a
    // recycled slot must all be a clean UNKNOWN_ORDER no-op that never
    // touches book state.
    {
        TapeBuilder b;
        const std::uint64_t x = b.send(NewMsg(1, Side::Bid, OrdType::Limit, 100, 5, 100));
        b.send(NewMsg(2, Side::Ask, OrdType::Limit, 100, 5, 900));  // fills x fully
        b.send(CancelMsg(3, x, 100, Side::Bid));                     // stale: x already filled
        const std::uint64_t y = b.send(NewMsg(4, Side::Bid, OrdType::Limit, 101, 7, 100));
        b.send(CancelMsg(5, y, 100, Side::Bid));                     // cancels y
        b.send(CancelMsg(6, y, 100, Side::Bid));                     // cancel-after-cancel: stale
        b.send(NewMsg(7, Side::Bid, OrdType::Limit, 102, 9, 100));   // may recycle y's slot
        b.send(CancelMsg(8, y, 100, Side::Bid));                     // stale ref to the recycled slot
        ok &= Save("e5_cancel_edge_cases.tape", b.tape());
    }

    // E6: qty-decrease in place (same id, priority kept), qty-increase and
    // price-change as atomic cancel+new (fresh id), and replace-while-
    // partially-filled (open qty may not exceed new total).
    {
        TapeBuilder b;
        const std::uint64_t id0 = b.send(NewMsg(1, Side::Ask, OrdType::Limit, 100, 10, 100));
        b.send(ReplaceMsg(2, id0, 100, 6, 100, Side::Ask));  // decrease in place
        const std::uint64_t id1 = b.send(NewMsg(3, Side::Ask, OrdType::Limit, 101, 5, 100));
        const std::uint64_t id2 = b.send(ReplaceMsg(4, id1, 102, 5, 100, Side::Ask));   // price change
        b.send(ReplaceMsg(5, id2, 102, 12, 100, Side::Ask));                             // qty increase
        b.send(NewMsg(6, Side::Bid, OrdType::Limit, 100, 4, 900));  // partially fills id0's replaced qty
        // id0's qty_total is 6 here (post msg2's decrease), filled=4.
        b.send(ReplaceMsg(7, id0, 100, 3, 100, Side::Ask));  // reject: new total 3 < filled 4
        b.send(ReplaceMsg(8, id0, 100, 5, 100, Side::Ask));  // in-place ok: filled 4 <= new total 5 <= old total 6
        ok &= Save("e6_replace_shapes.tape", b.tape());
    }

    // E8: market order against a totally empty book expires in full.
    {
        TapeBuilder b;
        b.send(NewMsg(1, Side::Bid, OrdType::Market, 0, 7, 100));
        ok &= Save("e8_empty_book_market.tape", b.tape());
    }

    // E9: zero and negative qty rejected before touching the book.
    {
        TapeBuilder b;
        b.send(NewMsg(1, Side::Bid, OrdType::Limit, 100, 0, 100));
        b.send(NewMsg(2, Side::Bid, OrdType::Limit, 100, -5, 100));
        ok &= Save("e9_malformed_qty.tape", b.tape());
    }

    // E7 (Capacity half only -- the ring-overflow half needs M3's gateway
    // rings, out of scope for M2): fill the pool (capacity 64, matching
    // Replay()'s config) with non-crossing resting bids, so the 65th New
    // rejects CAPACITY, and a cancel afterward still succeeds (frees only).
    {
        TapeBuilder b;
        std::uint64_t first_id = 0;
        for (int i = 0; i < 64; ++i) {
            const std::uint64_t id =
                b.send(NewMsg(static_cast<std::uint64_t>(i + 1), Side::Bid, OrdType::Limit, 50 + i, 1, 100));
            if (i == 0) first_id = id;
        }
        b.send(NewMsg(65, Side::Bid, OrdType::Limit, 200, 1, 100));    // CAPACITY reject
        b.send(CancelMsg(66, first_id, 100, Side::Bid));                // cancel still succeeds
        ok &= Save("e7_capacity_exhausted.tape", b.tape());
    }

    return ok ? 0 : 1;
}
