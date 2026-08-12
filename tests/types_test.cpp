#include "types.hpp"

#include <cstring>

#include <gtest/gtest.h>

namespace {

TEST(Types, NilSentinel) { EXPECT_EQ(ome::NIL, 0xFFFF'FFFFu); }

TEST(Types, SizesMatchSpec) {
    // Redundant with the header's static_asserts, but a runtime check keeps
    // this catchable from a test report instead of only a build failure.
    EXPECT_EQ(sizeof(ome::Order), 64u);
    EXPECT_EQ(sizeof(ome::PriceLevel), 32u);
    EXPECT_EQ(sizeof(ome::InboundMsg), 64u);
    EXPECT_EQ(sizeof(ome::EngineEvent), 64u);
}

TEST(Types, OrderSurvivesRawByteRoundTrip) {
    ome::Order o{};
    o.id = (std::uint64_t{1} << 32) | 7u;
    o.price = 12345;
    o.qty_open = 8;
    o.qty_total = 10;
    o.ts_accept = 999;
    o.next = ome::NIL;
    o.prev = 3;
    o.account = 42;
    o.side = ome::Side::Bid;
    o.type = ome::OrdType::Limit;
    o.flags = 1;

    unsigned char buf[sizeof(ome::Order)];
    std::memcpy(buf, &o, sizeof(o));
    ome::Order rt{};
    std::memcpy(&rt, buf, sizeof(rt));

    EXPECT_EQ(rt.id, o.id);
    EXPECT_EQ(rt.price, o.price);
    EXPECT_EQ(rt.qty_open, o.qty_open);
    EXPECT_EQ(rt.qty_total, o.qty_total);
    EXPECT_EQ(rt.ts_accept, o.ts_accept);
    EXPECT_EQ(rt.next, o.next);
    EXPECT_EQ(rt.prev, o.prev);
    EXPECT_EQ(rt.account, o.account);
    EXPECT_EQ(rt.side, o.side);
    EXPECT_EQ(rt.type, o.type);
    EXPECT_EQ(rt.flags, o.flags);
}

TEST(Types, InboundMsgSurvivesRawByteRoundTrip) {
    ome::InboundMsg m{};
    m.client_ref = 111;
    m.target_id = 222;
    m.price = 333;
    m.qty = 444;
    m.ts_ingress = 555;
    m.account = 6;
    m.op = ome::Op::Replace;
    m.side = ome::Side::Ask;
    m.type = ome::OrdType::Market;
    m.flags = 0xAB;

    unsigned char buf[sizeof(ome::InboundMsg)];
    std::memcpy(buf, &m, sizeof(m));
    ome::InboundMsg rt{};
    std::memcpy(&rt, buf, sizeof(rt));

    EXPECT_EQ(rt.client_ref, m.client_ref);
    EXPECT_EQ(rt.target_id, m.target_id);
    EXPECT_EQ(rt.price, m.price);
    EXPECT_EQ(rt.qty, m.qty);
    EXPECT_EQ(rt.ts_ingress, m.ts_ingress);
    EXPECT_EQ(rt.account, m.account);
    EXPECT_EQ(rt.op, m.op);
    EXPECT_EQ(rt.side, m.side);
    EXPECT_EQ(rt.type, m.type);
    EXPECT_EQ(rt.flags, m.flags);
}

TEST(Types, EngineEventSurvivesRawByteRoundTrip) {
    ome::EngineEvent e{};
    e.seq = 1001;
    e.kind = ome::Ev::Trade;
    e.side = ome::Side::Bid;
    e.reason = 0;
    e.account = 9;
    e.id_a = 0xAAAA;
    e.id_b = 0xBBBB;
    e.price = 555;
    e.qty = 6;
    e.ts_match = 777;

    unsigned char buf[sizeof(ome::EngineEvent)];
    std::memcpy(buf, &e, sizeof(e));
    ome::EngineEvent rt{};
    std::memcpy(&rt, buf, sizeof(rt));

    EXPECT_EQ(rt.seq, e.seq);
    EXPECT_EQ(rt.kind, e.kind);
    EXPECT_EQ(rt.side, e.side);
    EXPECT_EQ(rt.reason, e.reason);
    EXPECT_EQ(rt.account, e.account);
    EXPECT_EQ(rt.id_a, e.id_a);
    EXPECT_EQ(rt.id_b, e.id_b);
    EXPECT_EQ(rt.price, e.price);
    EXPECT_EQ(rt.qty, e.qty);
    EXPECT_EQ(rt.ts_match, e.ts_match);
}

}  // namespace
