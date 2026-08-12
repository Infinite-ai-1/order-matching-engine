// Differential property test (CLAUDE.md testing doctrine item 2): drives
// ome::OrderBook (the fast engine under test) and ome::oracle::NaiveEngine
// (the deliberately naive reference) from the exact same op stream, and
// asserts their event tapes and final book states match exactly. Any
// divergence is a bug in OrderBook until proven otherwise.
//
// Both engines assign their own internal order ids (OrderBook: {gen|slot};
// NaiveEngine: a plain incrementing counter), so raw ids are never compared
// directly. Instead this harness assigns every accepted order a "logical
// sequence number" (assigned the moment its Ack is known, before any other
// event in the same batch is compared, since a marketable New's Trade
// events reference its own fresh id and are emitted before the Ack) and
// maintains id->seq maps per engine; any id_a/id_b field that resolves
// through that map is compared as a seq, and any field that doesn't (a raw
// client_ref echo) is compared as-is. That fallback is only safe because
// client_ref values are drawn from a numeric range (top bit set) that can
// never collide with either engine's real order ids (fast: {gen|slot},
// generation can't realistically reach 2^31 in one run; naive: a plain
// counter that stays under the op count) -- so "doesn't resolve" reliably
// means "this really is a raw echo," not an accidental collision.
//
// CLAUDE.md's DoD: "10M ops x 3 seeds exact-match... run three fixed seeds
// in CI, fresh seeds locally." The op count is overridable via the
// OME_ORACLE_OPS environment variable (falls back to 10,000,000) so a
// quick correctness smoke run doesn't require editing this file.

#include <cstdlib>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include <gtest/gtest.h>

#include "book.hpp"
#include "flow_gen.hpp"
#include "invariants.hpp"
#include "naive_engine.hpp"

namespace {

using namespace ome;
using ome::oracle::GeneratedOp;
using ome::oracle::MixedFlowGenerator;
using ome::oracle::NaiveEngine;
using ome::oracle::NaiveOrder;

std::uint64_t OpsForThisRun() {
    if (const char* env = std::getenv("OME_ORACLE_OPS")) {
        const auto n = std::strtoull(env, nullptr, 10);
        if (n > 0) return n;
    }
    return 10'000'000ull;
}

// client_ref values live in [kClientRefBase, kClientRefBase + num_ops), a
// range no real engine id can reach in a single run (see file header).
constexpr std::uint64_t kClientRefBase = std::uint64_t{1} << 63;

// Watches the fast engine's event stream and checks CLAUDE.md's invariant
// suite item 4: filled + open + canceled == qty_total, per order, over its
// whole lifetime (a history invariant, so it lives here rather than in
// invariants.hpp's state-only checks).
class ConservationLedger {
public:
    // `is_paired_dc` is true iff this DC-reasoned CancelOk has a sibling
    // event (the id_a/id_b-swapped counterpart of the SAME STP
    // interaction) elsewhere in the same batch -- see the caller, which
    // pre-scans for that pairing before calling observe() per event.
    void observe(const EngineEvent& ev, bool is_paired_dc, std::vector<std::uint64_t>& touched) {
        switch (ev.kind) {
            case Ev::Ack:
                entries_[ev.id_a].qty_total = ev.qty;
                touched.push_back(ev.id_a);
                break;
            case Ev::Trade:
                entries_[ev.id_a].filled += ev.qty;
                entries_[ev.id_b].filled += ev.qty;
                touched.push_back(ev.id_a);
                touched.push_back(ev.id_b);
                break;
            case Ev::CancelOk:
                entries_[ev.id_a].canceled += ev.qty;
                touched.push_back(ev.id_a);
                // DC's "maker larger" and "maker smaller" branches (CLAUDE.md
                // E3) each emit a SINGLE CancelOk for the STP interaction:
                // one party (id_a) is fully canceled, and the OTHER party
                // (id_b) is silently reduced by the exact same ev.qty, with
                // no event of its own naming it as subject -- that quantity
                // is gone (never filled, never resting again), so it needs
                // the same "canceled" credit id_a gets. The "equal" branch
                // instead emits TWO events (a swapped pair) where each
                // party already gets its own proper id_a credit; crediting
                // id_b there too would double-count, hence the
                // is_paired_dc guard.
                if (ev.reason == static_cast<std::uint8_t>(Reason::StpDecrementCancel) && !is_paired_dc) {
                    entries_[ev.id_b].canceled += ev.qty;
                    touched.push_back(ev.id_b);
                }
                break;
            case Ev::Expired:
                entries_[ev.id_a].canceled += ev.qty;
                touched.push_back(ev.id_a);
                break;
            case Ev::Reject:
            case Ev::LevelDelta:
                break;
        }
    }

    ::testing::AssertionResult check(std::uint64_t id, const OrderBook& book) const {
        auto it = entries_.find(id);
        if (it == entries_.end()) return ::testing::AssertionSuccess();
        const Entry& e = it->second;
        const Order* live = book.find(id);
        const std::int64_t open = live ? live->qty_open : 0;
        const std::int64_t sum = e.filled + e.canceled + open;
        if (sum != e.qty_total) {
            return ::testing::AssertionFailure()
                   << "id=" << id << " filled=" << e.filled << " canceled=" << e.canceled
                   << " open=" << open << " sum=" << sum << " != qty_total=" << e.qty_total;
        }
        return ::testing::AssertionSuccess();
    }

private:
    struct Entry {
        std::int64_t qty_total = 0;
        std::int64_t filled = 0;
        std::int64_t canceled = 0;
    };

    std::unordered_map<std::uint64_t, Entry> entries_;
};

// Translates between logical sequence numbers (this harness's own stable
// identifiers) and each engine's raw ids, and tracks which logical orders
// are currently resting (selectable as a Cancel/Replace target).
class IdTranslator {
public:
    std::uint32_t assign(std::uint64_t fast_id, std::uint64_t naive_id) {
        const auto seq = static_cast<std::uint32_t>(seq_to_ids_.size());
        seq_to_ids_.push_back({fast_id, naive_id});
        fast_to_seq_[fast_id] = seq;
        naive_to_seq_[naive_id] = seq;
        return seq;
    }

    std::uint64_t fast_id_of(std::uint32_t seq) const { return seq_to_ids_[seq].first; }
    std::uint64_t naive_id_of(std::uint32_t seq) const { return seq_to_ids_[seq].second; }

    std::optional<std::uint32_t> seq_of_fast(std::uint64_t id) const {
        auto it = fast_to_seq_.find(id);
        return it == fast_to_seq_.end() ? std::nullopt : std::optional<std::uint32_t>(it->second);
    }
    std::optional<std::uint32_t> seq_of_naive(std::uint64_t id) const {
        auto it = naive_to_seq_.find(id);
        return it == naive_to_seq_.end() ? std::nullopt : std::optional<std::uint32_t>(it->second);
    }

    void add_live(std::uint32_t seq) {
        if (live_pos_.contains(seq)) return;  // already tracked (e.g. replace-in-place on a live order)
        live_pos_[seq] = static_cast<std::uint32_t>(live_.size());
        live_.push_back(seq);
    }
    void remove_live(std::uint32_t seq) {
        auto it = live_pos_.find(seq);
        if (it == live_pos_.end()) return;  // never rested (fully filled / expired immediately)
        const std::uint32_t pos = it->second;
        const std::uint32_t last = live_.back();
        live_[pos] = last;
        live_pos_[last] = pos;
        live_.pop_back();
        live_pos_.erase(it);
    }
    std::uint32_t live_count() const { return static_cast<std::uint32_t>(live_.size()); }
    std::uint32_t live_seq_at(std::uint32_t index) const { return live_[index % live_.size()]; }

private:
    std::vector<std::pair<std::uint64_t, std::uint64_t>> seq_to_ids_;  // seq -> {fast_id, naive_id}
    std::unordered_map<std::uint64_t, std::uint32_t> fast_to_seq_;
    std::unordered_map<std::uint64_t, std::uint32_t> naive_to_seq_;
    std::vector<std::uint32_t> live_;
    std::unordered_map<std::uint32_t, std::uint32_t> live_pos_;
};

struct Canonical {
    Ev kind;
    Side side;
    std::uint8_t reason;
    std::uint32_t account;
    std::uint64_t a;  // translated id_a (seq) if it resolves, else the raw value
    std::uint64_t b;  // translated id_b (seq) if it resolves, else the raw value
    Ticks price;
    Lots qty;

    bool operator==(const Canonical& o) const {
        return kind == o.kind && side == o.side && reason == o.reason && account == o.account &&
               a == o.a && b == o.b && price == o.price && qty == o.qty;
    }
};

template <typename SeqOfFn>
Canonical canonicalize(const EngineEvent& ev, SeqOfFn seq_of) {
    Canonical c{ev.kind, ev.side, ev.reason, ev.account, ev.id_a, ev.id_b, ev.price, ev.qty};
    if (auto s = seq_of(ev.id_a)) c.a = *s;
    if (auto s = seq_of(ev.id_b)) c.b = *s;
    return c;
}

void RunDifferentialProperty(std::uint64_t seed, std::uint64_t num_ops) {
    static constexpr Ticks kBandBase = 0;
    static constexpr Lots kTickSize = 1;
    static constexpr std::uint32_t kNumAccounts = 12;  // small pool: frequent E3 collisions
    static constexpr std::uint32_t kPoolCapacity = 1u << 20;

    // EventRing is ~4 MiB: must be heap-allocated, never a stack local
    // (default thread stacks, 1 MiB on Windows, can't hold it).
    auto fast_events = std::make_unique<ome::EventRing>();
    OrderBook fast(kPoolCapacity, *fast_events, kBandBase, kTickSize);
    NaiveEngine naive(kBandBase, kTickSize);
    for (std::uint32_t a = 0; a < kNumAccounts; ++a) {
        const auto policy = static_cast<StpPolicy>(a % 4);
        fast.set_stp_policy(a, policy);
        naive.set_stp_policy(a, policy);
    }

    MixedFlowGenerator gen(seed, kBandBase, kTickSize, kNumAccounts);
    IdTranslator tr;
    ConservationLedger ledger;
    std::uint64_t client_ref = kClientRefBase;

    std::vector<EngineEvent> fast_out;
    std::vector<EngineEvent> naive_out;

    for (std::uint64_t op_i = 0; op_i < num_ops; ++op_i) {
        const GeneratedOp g = gen.next(tr.live_count());
        InboundMsg fm{};
        InboundMsg nm{};
        fm.client_ref = nm.client_ref = client_ref++;
        fm.account = nm.account = g.account;

        if (g.kind == Op::New) {
            fm.op = nm.op = Op::New;
            fm.side = nm.side = g.side;
            fm.type = nm.type = g.type;
            fm.price = nm.price = g.price;
            fm.qty = nm.qty = g.qty;
        } else {
            const std::uint32_t seq = tr.live_seq_at(g.target_index);
            fm.target_id = tr.fast_id_of(seq);
            nm.target_id = tr.naive_id_of(seq);
            const Order* live_order = fast.find(fm.target_id);
            ASSERT_NE(live_order, nullptr) << "op " << op_i << ": tracked-live id not live in fast engine";
            fm.side = nm.side = live_order->side;
            if (g.kind == Op::Cancel) {
                fm.op = nm.op = Op::Cancel;
            } else {
                fm.op = nm.op = Op::Replace;
                fm.price = nm.price = g.price;
                fm.qty = nm.qty = g.qty;
            }
        }

        fast_out.clear();
        fast.on_msg(fm);
        EngineEvent ev;
        while (fast_events->try_pop(ev)) fast_out.push_back(ev);

        naive_out.clear();
        naive.on_msg(nm, naive_out);

        ASSERT_EQ(fast_out.size(), naive_out.size())
            << "op " << op_i << " (seed " << seed << "): event count diverged";

        // A New (or a Replace's cancel+new half) that gets accepted always
        // ends its batch with an Ack carrying the fresh id -- register it
        // before comparing anything, since earlier Trade events in the
        // same batch already reference it as id_a.
        if ((g.kind == Op::New || g.kind == Op::Replace) && !fast_out.empty() &&
            fast_out.back().kind == Ev::Ack) {
            const std::uint64_t fid = fast_out.back().id_a;
            const std::uint64_t nid = naive_out.back().id_a;
            if (!tr.seq_of_fast(fid).has_value()) tr.assign(fid, nid);
        }

        auto seq_of_fast = [&](std::uint64_t id) { return tr.seq_of_fast(id); };
        auto seq_of_naive = [&](std::uint64_t id) { return tr.seq_of_naive(id); };

        std::vector<std::uint64_t> touched_ids;
        std::vector<std::pair<Side, Ticks>> touched_levels;

        // DC's "equal" branch emits a swapped id_a/id_b pair (both parties
        // already get their own proper credit); DC's "larger"/"smaller"
        // branches emit a single, unpaired event (the untouched party needs
        // a bonus credit -- see ConservationLedger::observe). Pre-scan for
        // adjacent swapped pairs so observe() can tell the two shapes apart
        // without needing lookahead of its own.
        std::vector<bool> is_paired_dc(fast_out.size(), false);
        for (std::size_t i = 0; i + 1 < fast_out.size(); ++i) {
            const EngineEvent& x = fast_out[i];
            const EngineEvent& y = fast_out[i + 1];
            if (x.kind == Ev::CancelOk && y.kind == Ev::CancelOk &&
                x.reason == static_cast<std::uint8_t>(Reason::StpDecrementCancel) &&
                y.reason == x.reason && x.id_a == y.id_b && x.id_b == y.id_a) {
                is_paired_dc[i] = is_paired_dc[i + 1] = true;
            }
        }

        for (std::size_t i = 0; i < fast_out.size(); ++i) {
            const EngineEvent& fev = fast_out[i];
            const EngineEvent& nev = naive_out[i];

            const Canonical cf = canonicalize(fev, seq_of_fast);
            const Canonical cn = canonicalize(nev, seq_of_naive);
            ASSERT_TRUE(cf == cn) << "op " << op_i << " (seed " << seed << ") event " << i
                                   << " diverged: fast(kind=" << static_cast<int>(fev.kind)
                                   << " reason=" << static_cast<int>(fev.reason) << " a=" << cf.a
                                   << " b=" << cf.b << " px=" << fev.price << " qty=" << fev.qty
                                   << ") vs naive(kind=" << static_cast<int>(nev.kind)
                                   << " reason=" << static_cast<int>(nev.reason) << " a=" << cn.a
                                   << " b=" << cn.b << " px=" << nev.price << " qty=" << nev.qty << ")";

            ledger.observe(fev, is_paired_dc[i], touched_ids);

            // Trade.price and an STP-reasoned CancelOk.price are always the
            // MAKER's price (stp_resolve captures it once, before branching
            // on which side a given emit's `side` field names as subject) --
            // so the touched side is the contra side relative to the op's
            // own side (fm.side), not necessarily fev.side. A plain
            // (non-STP) CancelOk's price is the canceled order's own
            // resting price, correctly matching fev.side. An Ack's price is
            // only a real touched level if the order actually ended up
            // resting there (a fully-filled taker or an expired IOC's Ack
            // just echoes the request, never a level it occupied).
            const bool is_stp_cancel =
                fev.kind == Ev::CancelOk &&
                (fev.reason == static_cast<std::uint8_t>(Reason::StpCancelNewest) ||
                 fev.reason == static_cast<std::uint8_t>(Reason::StpCancelOldest) ||
                 fev.reason == static_cast<std::uint8_t>(Reason::StpCancelBoth) ||
                 fev.reason == static_cast<std::uint8_t>(Reason::StpDecrementCancel));
            if (fev.kind == Ev::Trade || is_stp_cancel) {
                touched_levels.emplace_back(fm.side == Side::Bid ? Side::Ask : Side::Bid, fev.price);
            } else if (fev.kind == Ev::CancelOk) {
                touched_levels.emplace_back(fev.side, fev.price);
            } else if (fev.kind == Ev::Ack && fast.is_live(fev.id_a)) {
                touched_levels.emplace_back(fev.side, fev.price);
            }
        }

        // Live-set bookkeeping: reconcile against ground truth for every
        // engine id this op's events referenced, not just the op's own
        // subject. This is the only robust rule -- a New/Replace can fully
        // drain an unrelated MAKER as a side effect (Trade.id_b), or an STP
        // resolution can cancel a maker that has nothing to do with the
        // op's own target -- so tracking has to follow every participant,
        // not just special-case the op kind.
        for (const EngineEvent& fev : fast_out) {
            for (std::uint64_t raw_id : {fev.id_a, fev.id_b}) {
                if (auto seq = tr.seq_of_fast(raw_id)) {
                    if (fast.is_live(raw_id)) tr.add_live(*seq); else tr.remove_live(*seq);
                }
            }
        }

        for (std::uint64_t id : touched_ids) {
            EXPECT_TRUE(ledger.check(id, fast)) << "op " << op_i << " (seed " << seed << ")";
        }
        for (const auto& [side, price] : touched_levels) {
            EXPECT_TRUE(ome::testing::check_level(fast, side, price))
                << "op " << op_i << " (seed " << seed << ")";
        }
        ASSERT_TRUE(ome::testing::check_not_crossed(fast)) << "op " << op_i << " (seed " << seed << ")";

        if (op_i % 10'000 == 0) {
            EXPECT_TRUE(ome::testing::check_bitmap_full(fast))
                << "op " << op_i << " (seed " << seed << ")";
        }

        if (op_i % 50'000 == 0 || op_i + 1 == num_ops) {
            for (Side s : {Side::Bid, Side::Ask}) {
                std::vector<std::pair<std::uint32_t, Lots>> fast_snap;  // {seq, qty_open}
                const Ticks lo = fast.band_base();
                const Ticks hi = fast.band_base() + static_cast<Ticks>(OrderBook::band_ticks());
                // "Best to worst" is ascending price for Ask, descending
                // for Bid (matching NaiveEngine's BidBook, which sorts with
                // std::greater so begin() is the highest price) -- walking
                // ascending unconditionally here would compare the two
                // engines' orderings backwards for the Bid side.
                auto visit_level = [&](Ticks px) {
                    if (!fast.level_bit_set(s, px)) return;
                    for (std::uint32_t slot = fast.level_head_slot(s, px); slot != NIL;) {
                        const Order& o = fast.order_at_slot(slot);
                        const auto seq = tr.seq_of_fast(o.id);
                        ASSERT_TRUE(seq.has_value())
                            << "op " << op_i << ": resting fast order id=" << o.id << " was never registered";
                        fast_snap.emplace_back(*seq, o.qty_open);
                        slot = o.next;
                    }
                };
                if (s == Side::Ask) {
                    for (Ticks px = lo; px < hi; ++px) visit_level(px);
                } else {
                    for (Ticks px = hi - 1; px >= lo; --px) visit_level(px);
                }
                const auto naive_snap_raw = naive.snapshot(s);
                std::vector<std::pair<std::uint32_t, Lots>> naive_snap;
                naive_snap.reserve(naive_snap_raw.size());
                for (const NaiveOrder& o : naive_snap_raw) {
                    const auto seq = tr.seq_of_naive(o.id);
                    ASSERT_TRUE(seq.has_value())
                        << "op " << op_i << ": resting naive order id=" << o.id << " was never registered";
                    naive_snap.emplace_back(*seq, o.qty_open);
                }
                ASSERT_EQ(fast_snap, naive_snap)
                    << "op " << op_i << " (seed " << seed << "): final-state snapshot diverged on side "
                    << static_cast<int>(s);
            }
        }

        if (::testing::Test::HasFatalFailure()) return;
    }
}

}  // namespace

TEST(OracleDifferential, Seed1) { RunDifferentialProperty(0x1234'5678'9abc'def0ull, OpsForThisRun()); }
TEST(OracleDifferential, Seed2) { RunDifferentialProperty(0xfeed'face'cafe'babeull, OpsForThisRun()); }
TEST(OracleDifferential, Seed3) { RunDifferentialProperty(0x0ff1'ce0f'f1ce'0ff1ull, OpsForThisRun()); }
