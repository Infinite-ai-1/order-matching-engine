#include "spsc.hpp"

#include <cstdint>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "hot_path_guard.hpp"

namespace {

using ome::SpscRing;
using ome::testing::ScopedHotPathGuard;

TEST(SpscRing, StartsEmpty) {
    SpscRing<std::uint64_t, 8> ring;
    std::uint64_t out = 0;
    ScopedHotPathGuard guard;
    EXPECT_FALSE(ring.try_pop(out));
}

TEST(SpscRing, PushPopIsFifo) {
    SpscRing<std::uint64_t, 8> ring;
    ScopedHotPathGuard guard;

    EXPECT_TRUE(ring.try_push(10));
    EXPECT_TRUE(ring.try_push(20));
    EXPECT_TRUE(ring.try_push(30));

    std::uint64_t out = 0;
    EXPECT_TRUE(ring.try_pop(out));
    EXPECT_EQ(out, 10u);
    EXPECT_TRUE(ring.try_pop(out));
    EXPECT_EQ(out, 20u);
    EXPECT_TRUE(ring.try_pop(out));
    EXPECT_EQ(out, 30u);
    EXPECT_FALSE(ring.try_pop(out));
}

TEST(SpscRing, FullRingRejectsPushUntilDrained) {
    SpscRing<std::uint64_t, 4> ring;
    ScopedHotPathGuard guard;

    for (std::uint64_t i = 0; i < 4; ++i) EXPECT_TRUE(ring.try_push(i));
    EXPECT_FALSE(ring.try_push(99));  // full: caller NACKs upstream, ring untouched

    std::uint64_t out = 0;
    EXPECT_TRUE(ring.try_pop(out));
    EXPECT_EQ(out, 0u);
    EXPECT_TRUE(ring.try_push(99));  // one slot freed, push succeeds again
}

TEST(SpscRing, SurvivesManyWraparoundCycles) {
    // N=8 with tens of thousands of pushes forces the tail/head counters far
    // past a single lap, exercising the `& (N - 1)` masking repeatedly.
    SpscRing<std::uint64_t, 8> ring;
    ScopedHotPathGuard guard;

    constexpr std::uint64_t kOps = 100'000;
    std::uint64_t next_push = 0;
    std::uint64_t next_pop = 0;
    while (next_pop < kOps) {
        if (next_push < kOps && ring.try_push(next_push)) {
            ++next_push;
        }
        std::uint64_t out = 0;
        if (ring.try_pop(out)) {
            EXPECT_EQ(out, next_pop);
            ++next_pop;
        }
    }
    EXPECT_EQ(next_push, kOps);
}

TEST(SpscRing, ControlWordsAreCacheLineAligned) {
    using Ring = SpscRing<std::uint64_t, 16>;
    EXPECT_EQ(alignof(Ring), 64u);
    EXPECT_EQ(sizeof(Ring) % 64u, 0u);
}

TEST(SpscRing, WireSizedSlotIsCacheLineAligned) {
    struct alignas(64) WireMsg {
        std::uint64_t a, b, c, d, e, f, g, h;
    };
    static_assert(sizeof(WireMsg) == 64);
    using Ring = SpscRing<WireMsg, 1024>;
    EXPECT_EQ(alignof(Ring), 64u);
    EXPECT_EQ(sizeof(Ring) % 64u, 0u);
}

TEST(SpscRing, PropagatesPaddingBytesExactly) {
    // Regression: a plain copy-assignment (`buf_[i] = v;` / `out = buf_[i];`)
    // is not guaranteed to touch a struct's tail padding, so a value with
    // deliberately non-zero padding could silently lose it in transit --
    // this exact gap broke event-tape hash determinism (CLAUDE.md hard
    // constraint #5) until try_push/try_pop switched to memcpy. Shaped
    // like EngineEvent: named fields short of a 64-byte alignas(64)
    // boundary, leaving real tail padding a compiler isn't obligated to
    // touch on a member-wise assignment.
    struct alignas(64) Padded {
        std::uint64_t a;
        std::uint8_t b;
        // 55 bytes of tail padding follow, to reach 64.
    };
    static_assert(sizeof(Padded) == 64);

    SpscRing<Padded, 4> ring;
    ScopedHotPathGuard guard;

    Padded in;
    std::memset(&in, 0xAB, sizeof(in));  // mark every byte, including padding
    in.a = 42;
    in.b = 7;

    ASSERT_TRUE(ring.try_push(in));

    Padded out;
    std::memset(&out, 0, sizeof(out));  // destination starts zeroed, unlike `in`
    ASSERT_TRUE(ring.try_pop(out));

    EXPECT_EQ(std::memcmp(&in, &out, sizeof(Padded)), 0)
        << "ring did not propagate padding bytes exactly";
}

TEST(SpscRing, CrossThreadProducerConsumerPreservesOrderAndCount) {
    // The one genuinely concurrent test in M1: a real producer thread and a
    // real consumer thread driving the ring exactly as the matcher/gateway
    // pairing will in M3. This is what CI's tsan preset exists to validate.
    constexpr std::uint64_t kN = 16;
    constexpr std::uint64_t kCount = 200'000;
    auto ring = std::make_unique<SpscRing<std::uint64_t, kN>>();

    std::vector<std::uint64_t> received;
    received.reserve(kCount);

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kCount; ++i) {
            while (!ring->try_push(i)) {
                // ring full: spin, mirrors the real matcher's _mm_pause() loop shape
            }
        }
    });
    std::thread consumer([&] {
        std::uint64_t out = 0;
        while (received.size() < kCount) {
            if (ring->try_pop(out)) received.push_back(out);
        }
    });

    producer.join();
    consumer.join();

    ASSERT_EQ(received.size(), kCount);
    for (std::uint64_t i = 0; i < kCount; ++i) {
        ASSERT_EQ(received[i], i) << "order violated at index " << i;
    }
}

}  // namespace
