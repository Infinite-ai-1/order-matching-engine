#pragma once

// Deliberately naive, obviously-correct reference matching engine
// (CLAUDE.md testing doctrine item 2: "std::multimap-based, allocation-
// happy, obviously correct, ~200 lines"). Implements the exact same
// New/Cancel/Replace/self-trade-prevention semantics as ome::OrderBook, but
// with none of its performance discipline: std::map/std::list, ordinary
// heap allocation everywhere, linear scans wherever that's the simplest
// obviously-correct thing -- with one concession to practicality: an
// id->location index, so Cancel/Replace are O(log n) instead of a full
// book scan (needed to make the 10M-op property test finish in reasonable
// time; it's still a completely ordinary, easy-to-verify-by-inspection
// technique, not a performance trick). oracle_test.cpp drives both engines
// from the same op stream and diffs their outputs turn by turn; any
// divergence is a bug in OrderBook until proven otherwise.
//
// This is test code, not engine/ -- the full standard library is fair game
// (CLAUDE.md: "Cold paths ... may use the full standard library freely").

#include <algorithm>
#include <cstdint>
#include <list>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

#include "types.hpp"

namespace ome::oracle {

struct NaiveOrder {
    std::uint64_t id;
    Ticks price;
    Lots qty_total;
    Lots qty_open;
    std::uint32_t account;
    Side side;
    OrdType type;
};

class NaiveEngine {
public:
    NaiveEngine(Ticks band_base, Lots tick_size) : band_base_(band_base), tick_size_(tick_size) {}

    void set_stp_policy(std::uint32_t account, StpPolicy p) { stp_policy_[account] = p; }

    // Appends every event this message produces, in emission order.
    void on_msg(const InboundMsg& m, std::vector<EngineEvent>& out) {
        switch (m.op) {
            case Op::New:
                process_new(m.price, m.qty, m.side, m.type, m.account, m.client_ref, std::nullopt, out);
                return;
            case Op::Cancel:
                on_cancel(m, out);
                return;
            case Op::Replace:
                on_replace(m, out);
                return;
        }
    }

    std::optional<Ticks> best_price(Side s) const {
        if (s == Side::Bid) {
            if (bids_.empty()) return std::nullopt;
            return bids_.begin()->first;
        }
        if (asks_.empty()) return std::nullopt;
        return asks_.begin()->first;
    }

    // Snapshot of a side's resting orders, best price to worst, FIFO within
    // each level -- for final-state comparison against OrderBook.
    std::vector<NaiveOrder> snapshot(Side s) const {
        std::vector<NaiveOrder> out;
        if (s == Side::Bid) {
            for (const auto& [px, lvl] : bids_)
                for (const auto& o : lvl) out.push_back(o);
        } else {
            for (const auto& [px, lvl] : asks_)
                for (const auto& o : lvl) out.push_back(o);
        }
        return out;
    }

private:
    using Level = std::list<NaiveOrder>;  // FIFO by construction: push_back, in-place erase
    using AskBook = std::map<Ticks, Level>;
    using BidBook = std::map<Ticks, Level, std::greater<Ticks>>;

    struct Located {
        Side side;
        Ticks price;
        Level::iterator it;
    };

    Reason validate(Ticks price, Lots qty, OrdType type) const {
        if (qty <= 0) return Reason::BadQty;
        if (type == OrdType::Market) return Reason::None;
        if (price < band_base_ || price >= band_base_ + static_cast<Ticks>(65536)) return Reason::OutOfBand;
        if (tick_size_ <= 0 || (price - band_base_) % tick_size_ != 0) return Reason::NotTickAligned;
        return Reason::None;
    }

    static void emit(std::vector<EngineEvent>& out, Ev kind, Side side, Reason reason,
                      std::uint32_t account, std::uint64_t id_a, std::uint64_t id_b, Ticks price,
                      Lots qty) {
        EngineEvent ev{};
        ev.seq = 0;  // sequence isn't compared: oracle_test.cpp diffs by position, not seq number
        ev.kind = kind;
        ev.side = side;
        ev.reason = static_cast<std::uint8_t>(reason);
        ev.account = account;
        ev.id_a = id_a;
        ev.id_b = id_b;
        ev.price = price;
        ev.qty = qty;
        ev.ts_match = 0;
        out.push_back(ev);
    }

    StpPolicy policy_of(std::uint32_t account) const {
        auto it = stp_policy_.find(account);
        return it == stp_policy_.end() ? StpPolicy::CancelNewest : it->second;
    }

    Level& level_for(Side side, Ticks price) { return side == Side::Bid ? bids_[price] : asks_[price]; }

    void rest(std::uint64_t id, Side side, Ticks price, Lots qty_total, Lots qty_open,
              std::uint32_t account, OrdType type) {
        Level& lvl = level_for(side, price);
        lvl.push_back(NaiveOrder{id, price, qty_total, qty_open, account, side, type});
        index_[id] = Located{side, price, std::prev(lvl.end())};
    }

    // Erases the maker at `it` from `lvl` (index_ + list); returns the
    // iterator following it, matching std::list::erase.
    Level::iterator erase_from_level(Level& lvl, Level::iterator it) {
        index_.erase(it->id);
        return lvl.erase(it);
    }

    // Self-trade resolution, mirroring OrderBook::stp_resolve exactly.
    Level::iterator stp_resolve(Level& lvl, Level::iterator it, Lots& remaining, std::uint64_t taker_id,
                                 Side maker_side, Side taker_side, std::vector<EngineEvent>& out) {
        const StpPolicy policy = policy_of(it->account);
        switch (policy) {
            case StpPolicy::CancelNewest:
                emit(out, Ev::CancelOk, taker_side, Reason::StpCancelNewest, it->account, taker_id,
                     it->id, it->price, remaining);
                remaining = 0;
                return it;
            case StpPolicy::CancelOldest: {
                emit(out, Ev::CancelOk, maker_side, Reason::StpCancelOldest, it->account, it->id,
                     taker_id, it->price, it->qty_open);
                return erase_from_level(lvl, it);
            }
            case StpPolicy::CancelBoth: {
                const std::uint32_t mk_account = it->account;
                const std::uint64_t mk_id = it->id;
                const Ticks px = it->price;
                const Lots mk_qty = it->qty_open;
                emit(out, Ev::CancelOk, maker_side, Reason::StpCancelBoth, mk_account, mk_id, taker_id,
                     px, mk_qty);
                auto nx = erase_from_level(lvl, it);
                emit(out, Ev::CancelOk, taker_side, Reason::StpCancelBoth, mk_account, taker_id, mk_id,
                     px, remaining);
                remaining = 0;
                return nx;
            }
            case StpPolicy::DecrementAndCancel: {
                if (it->qty_open > remaining) {
                    it->qty_open -= remaining;
                    emit(out, Ev::CancelOk, taker_side, Reason::StpDecrementCancel, it->account,
                         taker_id, it->id, it->price, remaining);
                    remaining = 0;
                    return it;
                }
                if (it->qty_open < remaining) {
                    remaining -= it->qty_open;
                    emit(out, Ev::CancelOk, maker_side, Reason::StpDecrementCancel, it->account,
                         it->id, taker_id, it->price, it->qty_open);
                    return erase_from_level(lvl, it);
                }
                emit(out, Ev::CancelOk, maker_side, Reason::StpDecrementCancel, it->account, it->id,
                     taker_id, it->price, it->qty_open);
                const std::uint64_t mk_id = it->id;
                const Ticks px = it->price;
                auto nx = erase_from_level(lvl, it);
                emit(out, Ev::CancelOk, taker_side, Reason::StpDecrementCancel, it->account, taker_id,
                     mk_id, px, remaining);
                remaining = 0;
                return nx;
            }
        }
        return it;  // unreachable
    }

    void process_new(Ticks price, Lots qty_total, Side side, OrdType type, std::uint32_t account,
                      std::uint64_t client_ref, std::optional<std::uint64_t> replaced_from,
                      std::vector<EngineEvent>& out) {
        const Reason bad = validate(price, qty_total, type);
        if (bad != Reason::None) {
            emit(out, Ev::Reject, side, bad, account, client_ref, replaced_from.value_or(client_ref),
                 price, qty_total);
            return;
        }

        const std::uint64_t taker_id = next_id_++;
        Lots remaining = qty_total;

        if (side == Side::Bid) {
            while (remaining > 0 && !asks_.empty()) {
                auto lvl_it = asks_.begin();
                const Ticks lvl_px = lvl_it->first;
                if (type != OrdType::Market && lvl_px > price) break;
                Level& lvl = lvl_it->second;
                auto it = lvl.begin();
                while (remaining > 0 && it != lvl.end()) {
                    if (it->account == account) {
                        it = stp_resolve(lvl, it, remaining, taker_id, Side::Ask, Side::Bid, out);
                        continue;
                    }
                    const Lots fill = std::min(remaining, it->qty_open);
                    emit(out, Ev::Trade, side, Reason::None, account, taker_id, it->id, lvl_px, fill);
                    it->qty_open -= fill;
                    remaining -= fill;
                    it = (it->qty_open == 0) ? erase_from_level(lvl, it) : std::next(it);
                }
                if (lvl.empty()) asks_.erase(lvl_it);
            }
        } else {
            while (remaining > 0 && !bids_.empty()) {
                auto lvl_it = bids_.begin();
                const Ticks lvl_px = lvl_it->first;
                if (type != OrdType::Market && lvl_px < price) break;
                Level& lvl = lvl_it->second;
                auto it = lvl.begin();
                while (remaining > 0 && it != lvl.end()) {
                    if (it->account == account) {
                        it = stp_resolve(lvl, it, remaining, taker_id, Side::Bid, Side::Ask, out);
                        continue;
                    }
                    const Lots fill = std::min(remaining, it->qty_open);
                    emit(out, Ev::Trade, side, Reason::None, account, taker_id, it->id, lvl_px, fill);
                    it->qty_open -= fill;
                    remaining -= fill;
                    it = (it->qty_open == 0) ? erase_from_level(lvl, it) : std::next(it);
                }
                if (lvl.empty()) bids_.erase(lvl_it);
            }
        }

        const std::uint64_t ack_id_b = replaced_from.value_or(client_ref);
        if (remaining > 0) {
            if (type == OrdType::Limit) {
                rest(taker_id, side, price, qty_total, remaining, account, type);
            } else {
                emit(out, Ev::Expired, side, Reason::Expired, account, taker_id, client_ref, price,
                     remaining);
            }
        }
        emit(out, Ev::Ack, side, Reason::None, account, taker_id, ack_id_b, price, qty_total);
    }

    void on_cancel(const InboundMsg& m, std::vector<EngineEvent>& out) {
        auto idx_it = index_.find(m.target_id);
        if (idx_it == index_.end()) {
            emit(out, Ev::Reject, m.side, Reason::UnknownOrder, m.account, m.target_id, m.client_ref, 0,
                 0);
            return;
        }
        const Located loc = idx_it->second;
        const NaiveOrder copy = *loc.it;
        Level& lvl = level_for(loc.side, loc.price);
        erase_from_level(lvl, loc.it);
        if (lvl.empty()) {
            if (loc.side == Side::Bid) bids_.erase(loc.price); else asks_.erase(loc.price);
        }
        emit(out, Ev::CancelOk, copy.side, Reason::None, copy.account, m.target_id, m.client_ref,
             copy.price, copy.qty_open);
    }

    void on_replace(const InboundMsg& m, std::vector<EngineEvent>& out) {
        auto idx_it = index_.find(m.target_id);
        if (idx_it == index_.end()) {
            emit(out, Ev::Reject, m.side, Reason::UnknownOrder, m.account, m.target_id, m.client_ref, 0,
                 0);
            return;
        }
        const Located loc = idx_it->second;
        const NaiveOrder o = *loc.it;
        const Lots filled = o.qty_total - o.qty_open;

        const Reason bad = validate(m.price, m.qty, o.type);
        if (bad != Reason::None) {
            emit(out, Ev::Reject, o.side, bad, o.account, m.target_id, m.client_ref, m.price, m.qty);
            return;
        }

        const bool price_changes = (m.price != o.price);
        const bool qty_increases = (m.qty > o.qty_total);

        if (!price_changes && !qty_increases) {
            if (m.qty < filled) {
                emit(out, Ev::Reject, o.side, Reason::BadQty, o.account, m.target_id, m.client_ref,
                     o.price, m.qty);
                return;
            }
            loc.it->qty_open = m.qty - filled;
            loc.it->qty_total = m.qty;
            emit(out, Ev::Ack, o.side, Reason::None, o.account, m.target_id, m.client_ref, o.price,
                 m.qty);
            return;
        }

        Level& lvl = level_for(loc.side, loc.price);
        erase_from_level(lvl, loc.it);
        if (lvl.empty()) {
            if (loc.side == Side::Bid) bids_.erase(loc.price); else asks_.erase(loc.price);
        }
        emit(out, Ev::CancelOk, o.side, Reason::ReplacedAway, o.account, m.target_id, m.client_ref,
             o.price, o.qty_open);
        process_new(m.price, m.qty, o.side, o.type, o.account, m.client_ref, m.target_id, out);
    }

    Ticks band_base_;
    Lots tick_size_;
    std::uint64_t next_id_ = 1;
    std::unordered_map<std::uint32_t, StpPolicy> stp_policy_;
    std::unordered_map<std::uint64_t, Located> index_;
    BidBook bids_;
    AskBook asks_;
};

}  // namespace ome::oracle
