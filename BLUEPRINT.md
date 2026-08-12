# Low-Latency Order Matching Engine: Product & Engineering Blueprint

C++20, in-memory, price-time priority. Limit orders, market orders, cancels, replaces. Target: sub-microsecond in-process execution latency at the p99 under simulated multi-threaded order flow. Companion file `CLAUDE.md` is the executor contract for Claude Code; this document is the design authority it references.

**Scope honesty, stated once:** "sub-microsecond" here means ingress-ring-to-egress-ring inside one host with simulated flow. Wire-to-wire latency (NIC, kernel bypass, serialization) is out of scope for v1 and would add its own budget. Targets below assume a modern x86-64 server core (Ice Lake / Zen 4 or newer), pinned and isolated per Section 3.

---

## 0. Governing design principles

Every structural decision below follows from five rules. When in doubt during the build, resolve toward these.

1. **Single-writer book.** Exactly one thread mutates a given order book. All book state is therefore lock-free by construction, not by cleverness. Concurrency lives only at the edges, in SPSC queues.
2. **Indices, not pointers.** Orders are referenced by 32-bit pool slot indices. Half the footprint of a pointer, trivially serializable, relocatable, and they enable the generation-tag liveness scheme in 1.5.
3. **Data-oriented layout.** Structures are sized to cache-line geometry (64B orders, 32B levels) and the ladder is a flat array, so the access pattern the matcher actually performs (walk a FIFO, walk adjacent levels) is a linear or near-linear memory walk.
4. **The hot path allocates nothing, ever.** All memory is mapped, faulted, and locked at startup. Exhaustion is a business event (reject), never an allocation.
5. **Determinism is a feature.** Same input tape in, same event tape out, byte for byte. No wall clock in matching decisions, no iteration-order ambiguity, no floating point.

### Deviations from the prompt's suggested architecture

You granted modification autonomy. Seven changes, each with mechanical rationale, flagged inline as **[DEVIATION]** where they appear:

| # | Change | One-line rationale |
|---|--------|--------------------|
| D1 | `PriceLevel` is 32B packed, not `alignas(64)` | Book is single-writer; false sharing is impossible there. 2 levels per line doubles ladder-walk density. Padding is spent where sharing is real: queue control words. |
| D2 | `PriceLevel` stores no price | Ladder index *is* the price. Removes 8 redundant bytes and one consistency invariant. |
| D3 | Order ID = `{generation:32 \| slot:32}` | Cancel lookup becomes one load + one compare on a line the cancel touches anyway. Kills the hash map and solves ID reuse/collision (ABA) in the same move. |
| D4 | Per-gateway SPSC rings, not MPMC | SPSC has zero CAS, zero producer-producer contention, and a well-known cached-index optimization. Canonical ordering is assigned by the matcher anyway. |
| D5 | Market data via delta events + shadow book, not shared book reads | MD thread never touches matcher cache lines. Zero locks, zero seqlock retries on the hot path. Optional seqlock only for a tiny top-of-book block. |
| D6 | Non-temporal stores scoped to bulk snapshot serialization only | NT stores into SPSC slots would force the consumer to read from DRAM. Correct use: large write-once snapshot frames, to avoid evicting the book from L2. |
| D7 | Hierarchical bitmap over the ladder instead of any tree/map | Best-price discovery and next-level-after-depletion are 3 dependent loads + 3 `tzcnt`/`lzcnt`, all L1-resident. No pointer chase, no rebalancing, no branches that mispredict. |

---

## 1. Memory layout & data structure architecture

### 1.1 Numeric domain: fixed-point everywhere

- **Price** is `int64_t` in integer ticks. A cold-side per-instrument table maps ticks to display units (`tick_num / tick_den`). The engine core never sees a `float` or `double`; CI greps for them and fails the build (see CLAUDE.md).
- **Quantity** is `int64_t` in integer lots.
- **Notional and any product** computes in `__int128`, then range-checks before narrowing. Debug builds assert on any narrowing.
- Price comparisons, level indexing, and aggregation are integer ops only. This is what makes replay byte-deterministic across machines and compiler versions.

### 1.2 `Order`: exactly one cache line

```cpp
inline constexpr uint32_t NIL = 0xFFFF'FFFFu;

enum class Side    : uint8_t { Bid = 0, Ask = 1 };
enum class OrdType : uint8_t { Limit = 0, Market = 1 };

struct alignas(64) Order {
  uint64_t id;         // off  0: {generation:32 | slot:32}. Doubles as liveness token.
  int64_t  price;      // off  8: ticks
  int64_t  qty_open;   // off 16: remaining
  int64_t  qty_total;  // off 24: original (fill reports, conservation checks)
  uint64_t ts_accept;  // off 32: TSC at acceptance (latency attribution only, never logic)
  uint32_t next;       // off 40: intrusive FIFO link, pool slot index
  uint32_t prev;       // off 44: intrusive FIFO link
  uint32_t account;    // off 48: STP key
  Side     side;       // off 52
  OrdType  type;       // off 53
  uint8_t  flags;      // off 54: bit0 = live
  uint8_t  _r0;        // off 55
  // 56..63 alignas padding, reserved
};
static_assert(sizeof(Order) == 64);
```

Why this exact shape:

- One order touch = one cache line, always. A cancel reads `id`, edits `next/prev/qty`, and everything it needs is on the line it already pulled.
- The FIFO links are **intrusive** (inside the order), so unlink is O(1) with no side lookup and no node allocation.
- `ts_accept` exists purely for instrumentation. It never influences matching. Determinism rule 5 depends on this discipline.

### 1.3 `PriceLevel`: 32 bytes, two per line **[D1, D2]**

```cpp
struct PriceLevel {          // 32B packed. Price is implicit: px = band_base + index.
  int64_t  total_qty;        // off  0: aggregate open qty at level (MD depth, FOK pre-check)
  uint32_t head;             // off  8: oldest order, matched first
  uint32_t tail;             // off 12: newest order, inserts here
  uint32_t count;            // off 16
  uint32_t _r0;              // off 20
  uint64_t _r1;              // off 24: reserved (iceberg display qty in v2)
};
static_assert(sizeof(PriceLevel) == 32);
```

**[D1] Why not `alignas(64)` per level.** Padding-per-level buys protection against cross-thread false sharing, but rule 1 already guarantees no second thread ever writes book memory. So the padding would cost density and buy nothing. At 32B stride, a sweep across adjacent levels reads two levels per line and the hardware stride prefetcher sees a clean +32B pattern. Power-of-two stride also means level addressing compiles to shift+add, no `imul`. The `alignas(64)` budget moves to where sharing is real: ring control words (2.2) and the top-level engine singletons.

**[D2] Why no `price` member.** The ladder (1.4) is indexed by tick offset, so `price == band_base + index` by construction. Storing it would be 8 bytes of redundancy plus an invariant that can silently drift. The matcher reconstructs price from the index in one add.

### 1.4 The ladder: flat array + 3-level bitmap **[D7]**

Per side, per instrument:

```cpp
inline constexpr uint32_t BAND_TICKS = 1u << 16;   // 65,536 ticks; per-instrument config

struct LevelBitmap {          // occupancy summary, per side
  uint64_t l0;                // 16 bits used: one per l1 word
  uint64_t l1[16];            // one bit per l2 word
  uint64_t l2[1024];          // one bit per price level          (8 KiB)
};

struct BookSide {
  PriceLevel* levels;         // BAND_TICKS * 32B = 2 MiB, hugepage-backed
  LevelBitmap bm;
  uint32_t    best;           // cached best level index, NIL if side empty
  int64_t     band_base;      // tick value of index 0
};
```

Mechanics:

- **Insert/cancel at a known price:** `idx = price - band_base`, one bounds check, direct array hit. O(1), zero probes.
- **Best price / next level after depletion:** ask side wants lowest set bit: `i0 = countr_zero(l0)`, `i1 = countr_zero(l1[i0])`, `i2 = countr_zero(l2[i0*64 + i1])`, level `= (i0*64 + i1)*64 + i2`. Bid side mirrors with `63 - countl_zero`. Three dependent L1 loads plus three single-cycle bit scans. `std::countr_zero` / `std::countl_zero` from `<bit>` compile to `tzcnt`/`lzcnt` under `-march=native`.
- Bits cascade upward only on 0-to-nonzero and nonzero-to-0 word transitions, so steady-state updates touch one `l2` word.
- `best` is maintained inline on every insert/remove at or better than the current best; the bitmap is consulted only when the best level empties or a better price arrives. In practice that is the rare branch.

**The TLB argument for a "wastefully" large flat array.** 2 MiB per side is exactly one 2 MiB huge page. The entire price ladder for a side then occupies **one dTLB entry**. Compare a node-based map: every node is a potential TLB miss and a guaranteed pointer chase. The array is sparse-touched; untouched levels cost address space and a page-table entry, not cache.

**Out-of-band prices** (beyond `band_base .. band_base + BAND_TICKS`): rejected at validation with a distinct reason code. Size the band to the venue's daily price limits, which real venues impose anyway. A background re-centering routine (drain, rebase, replay resting orders into a fresh ladder) is a documented v2 extension, not hot-path logic.

### 1.5 `OrderPool` and the generation-tagged ID **[D3]**

```cpp
class OrderPool {                       // matcher-owned, single-threaded, no atomics
  Order*   slab_;                       // 2^20 slots * 64B = 64 MiB, hugepages, mlocked
  uint32_t free_head_ = NIL;            // LIFO free list threaded through Order::next
  uint32_t high_water_ = 0;             // bump frontier for never-used slots
  uint32_t cap_;

public:
  // O(1). Prefers the free list: a just-freed slot is hot in L1/L2 (LIFO temporal locality).
  uint32_t alloc() {
    if (free_head_ != NIL) [[likely]] {
      uint32_t s = free_head_;
      free_head_ = slab_[s].next;
      return s;                         // slab_[s].id already holds {gen|s}
    }
    if (high_water_ < cap_) return high_water_++;
    return NIL;                         // exhaustion => business reject, never allocate
  }

  // O(1). Bump generation so every stale reference to this slot dies on one compare.
  void free(uint32_t s) {
    slab_[s].id += (1ull << 32);        // ++generation, slot bits unchanged
    slab_[s].flags = 0;
    slab_[s].next  = free_head_;
    free_head_ = s;
  }

  bool is_live(uint64_t id) const {     // the entire cancel lookup
    return slab_[static_cast<uint32_t>(id)].id == id;
  }
  Order& at(uint32_t s) { return *std::assume_aligned<64>(slab_ + s); }
};
```

**[D3] The ID scheme, and why there is no cancel hash map.** The engine assigns `id = (generation << 32) | slot` at acceptance. A cancel or replace arrives carrying that ID, so:

- `slot = uint32_t(id)` locates the order directly. `slab_[slot].id == id` verifies liveness in **one 8-byte load and one compare**, on the same cache line the cancel must touch anyway to unlink.
- Slot reuse is ABA-safe for 2^32 generations per slot. A cancel for an order that already filled, or for a recycled slot, fails the compare and returns `REJECT_UNKNOWN_ORDER`. That is the entire "order ID collision handling" story: collisions are structurally impossible to act on.
- Client-side order references (the client's own IDs) map to engine IDs in a hash table **on the gateway thread**, off the hot path, where duplicates are also rejected.

Slab provisioning: one `mmap` with `MAP_HUGETLB` (fallback: `madvise(MADV_HUGEPAGE)`), 64B base alignment guaranteed by page alignment, every page touched at init, then `mlockall(MCL_CURRENT | MCL_FUTURE)` so no page fault can ever interrupt matching. 64 MiB = 32 dTLB entries with 2 MiB pages; a 1 GiB page reduces it to one if the platform allows.

### 1.6 Wire structs: fixed 64-byte POD messages

Everything crossing a thread boundary is a trivially copyable, exactly-64B struct, copied by value into ring slots. No pointers ever cross threads.

```cpp
enum class Op : uint8_t { New = 0, Cancel = 1, Replace = 2 };

struct alignas(64) InboundMsg {
  uint64_t client_ref;    // client's order reference (echoed in reports)
  uint64_t target_id;     // engine ID for Cancel/Replace, 0 for New
  int64_t  price;         // ticks; Replace: new price
  int64_t  qty;           // lots;  Replace: new total qty
  uint64_t ts_ingress;    // TSC stamped by gateway at enqueue (latency measurement origin)
  uint32_t account;
  Op       op;
  Side     side;
  OrdType  type;
  uint8_t  flags;         // reserved: IOC/FOK bits for v2
  uint8_t  _pad[12];
};
static_assert(sizeof(InboundMsg) == 64 && std::is_trivially_copyable_v<InboundMsg>);

enum class Ev : uint8_t { Ack=0, Reject=1, Trade=2, CancelOk=3, LevelDelta=4, Expired=5 };

struct alignas(64) EngineEvent {        // one egress format for both consumers
  uint64_t seq;                         // canonical sequence, assigned by matcher only
  Ev       kind;
  Side     side;
  uint8_t  reason;                      // reject reason / STP action code
  uint8_t  _r0;
  uint32_t account;
  uint64_t id_a;                        // taker id / subject id
  uint64_t id_b;                        // maker id (Trade) or client_ref echo
  int64_t  price;                       // trade px / level px
  int64_t  qty;                         // trade qty / new level total (LevelDelta)
  uint64_t ts_match;                    // TSC at emission
};
static_assert(sizeof(EngineEvent) == 64);
```

One line per message means one coherence transfer per hop, and the ring buffer arithmetic in 2.2 stays a mask and a shift.

### 1.7 Capacity and residency budget (per instrument shard)

| Structure | Size | Residency note |
|---|---|---|
| Order slab (2^20 x 64B) | 64 MiB | Hot subset only; LIFO free list keeps churn in L1/L2 |
| Ladder, both sides | 4 MiB | 2 huge pages; active price region ~few KiB hot |
| Bitmaps, both sides | ~16.5 KiB | Fully L1/L2 resident |
| Ingress rings 4 x (2^14 x 64B) | 4 MiB | Only head/tail regions hot |
| Egress rings 2 x (2^15 x 64B) | 4 MiB | Same |
| **Total, mlocked** | **~76 MiB** | Fits L3 slice pressure comfortably; hot set is tens of KiB |

Multiple instruments scale by sharding symbols across matcher cores (2.1); instruments in one shard share the pool.

---

## 2. Threading, locking & concurrency model

### 2.1 Topology: pinned pipeline, single-writer core

```
                 core 2 (isolated)          core 3 (isolated)         core 4 (isolated)
  sim clients -> [Gateway/Decode G0] --S0-> |                  | --M-> [MD Publisher]
  sim clients -> [Gateway/Decode G1] --S1-> |     MATCHER      |
                                            |  (owns the book) | --R-> [Exec Reports +
                 core 5 (isolated)          |                  |        Journal writer]
                                            +------------------+        core 5 (isolated)
  cores 0-1: OS, IRQs, logging, control plane. SMT sibling of core 3 left idle.
```

- **Matcher** is one thread, pinned with `pthread_setaffinity_np` to an isolated core, running a pure poll loop. It is the only writer of book memory, the only assigner of `seq`, and it makes zero syscalls after init.
- **Gateways** (order entry sessions, or the flow simulator in v1) validate, translate client refs, stamp `ts_ingress`, and push `InboundMsg` into their own SPSC ring. Sharding across matcher cores, when you get there, is symbol-hash at the gateway so one symbol always lands on one matcher.
- **MD publisher** and **report/journal writer** each drain one SPSC egress ring. Fan-out, socket writes, and disk I/O live here, off the matching core.
- Waiting is busy-spin with `_mm_pause()` in every poll loop. No condition variables, no futex, no `sched_yield` on any hot thread: one wakeup syscall costs more than the entire latency budget.
- Leave the matcher core's SMT sibling **empty**. A sibling thread halves the matcher's L1/uop cache and competes for ports; the p99.9 pays for it.

### 2.2 The SPSC ring: cached indices, four private lines

```cpp
template <typename T, size_t N>
class SpscRing {
  static_assert(std::has_single_bit(N) && std::is_trivially_copyable_v<T>);

  alignas(64) std::atomic<uint64_t> tail_{0};   // line A: producer writes
  alignas(64) uint64_t head_cache_{0};          // line B: producer-private
  alignas(64) std::atomic<uint64_t> head_{0};   // line C: consumer writes
  alignas(64) uint64_t tail_cache_{0};          // line D: consumer-private
  alignas(64) T buf_[N];

public:
  bool try_push(const T& v) {                   // producer thread only
    const uint64_t t = tail_.load(std::memory_order_relaxed);
    if (t - head_cache_ == N) {
      head_cache_ = head_.load(std::memory_order_acquire);
      if (t - head_cache_ == N) return false;   // full: caller NACKs upstream
    }
    buf_[t & (N - 1)] = v;
    tail_.store(t + 1, std::memory_order_release);
    return true;
  }

  bool try_pop(T& out) {                        // consumer thread only
    const uint64_t h = head_.load(std::memory_order_relaxed);
    if (h == tail_cache_) {
      tail_cache_ = tail_.load(std::memory_order_acquire);
      if (h == tail_cache_) return false;       // empty
    }
    out = buf_[h & (N - 1)];
    head_.store(h + 1, std::memory_order_release);
    return true;
  }
};
```

The three mechanical points that make this fast:

1. **Four separate cache lines.** `tail_`, `head_cache_`, `head_`, `tail_cache_` each get their own line via `alignas(64)`. This is where the padding budget saved in D1 gets spent, because here two cores genuinely write adjacent state. Without it, every push invalidates the consumer's line and vice versa: textbook false sharing, and it shows up as `HITM` events in `perf c2c`.
2. **Cached counterpart indices.** The producer re-reads the consumer's `head_` only when the ring *looks* full against its stale cache, and symmetrically for the consumer. In steady state each side runs on private lines and the cross-core coherence traffic drops from every-operation to once-per-wraparound-window. This single change is typically worth 2-3x on ring throughput.
3. **Acquire/release only, power-of-two masking.** No `seq_cst` fences, no CAS, no `%`. On x86 the release store and acquire load compile to plain `mov`; the ordering cost is purely compiler-side.

### 2.3 [D4] Why per-gateway SPSC beats one MPMC/MPSC ring

An MPMC ring pays a CAS (or fetch_add claim + turn-waiting) per producer op, and contended CAS on a shared tail line is exactly the cache-line ping-pong this design exists to avoid. The usual argument *for* a single MPSC ring is global arrival ordering. But the canonical order in a matching engine is the sequence the **matcher** assigns, full stop; arrival interleaving across independent sessions carries no fairness semantics a venue is obligated to preserve. So:

- Each gateway gets a private `SpscRing<InboundMsg, 16384>`.
- The matcher drains rings round-robin with a **bounded batch** (`B = 16` per ring per pass). Bounding the batch caps the head-of-line delay any ring can impose on another, which is a direct p99.9 control knob. `B` is a config constant; 8-32 is the sane range.
- Ring full means the gateway NACKs that client immediately (`REJECT_THROTTLED`) and increments a drop counter. The matcher can never be blocked, slowed, or back-pressured by ingress.

### 2.4 The matching loop

```cpp
// Matcher core loop, no syscalls, no allocation, no exceptions.
for (;;) {
  bool worked = false;
  for (auto& ring : ingress) {
    for (int i = 0; i < kBatch && ring.try_pop(msg); ++i) {
      worked = true;
      switch (msg.op) {
        case Op::New:     on_new(msg);     break;
        case Op::Cancel:  on_cancel(msg);  break;
        case Op::Replace: on_replace(msg); break;
      }
    }
  }
  if (!worked) _mm_pause();
}
```

`on_new` for an aggressing buy (sell mirrors):

```cpp
void on_new(const InboundMsg& m) {
  if (!validate(m)) [[unlikely]] { emit_reject(m); return; }   // band, qty>0, dup ref
  int64_t qty = m.qty;
  const uint64_t taker_id = next_id_preview();                 // {gen|slot} reserved

  // 1. Cross while marketable.
  while (qty > 0 && ask.best != NIL &&
         (m.type == OrdType::Market || level_px(ask, ask.best) <= m.price)) {
    PriceLevel& lvl = ask.levels[ask.best];
    uint32_t cur = lvl.head;
    while (qty > 0 && cur != NIL) {
      Order& mk = pool.at(cur);
      if (mk.next != NIL) prefetch(&pool.at(mk.next));         // hide next maker's miss
      if (mk.account == m.account) [[unlikely]] {              // STP: see CLAUDE.md E3
        cur = stp_resolve(mk, qty, m); continue;
      }
      const int64_t f = std::min(qty, mk.qty_open);
      emit_trade(level_px(ask, ask.best), f, mk.id, taker_id); // trades at MAKER price
      mk.qty_open -= f; qty -= f; lvl.total_qty -= f;
      if (mk.qty_open == 0) { uint32_t nx = mk.next; unlink_free(lvl, cur); cur = nx; }
    }
    if (lvl.count == 0) { bm_clear(ask, ask.best); ask.best = bm_next_ask(ask); }
  }

  // 2. Rest residual (limit) or expire it (market == IOC).
  if (qty > 0) {
    if (m.type == OrdType::Limit) rest(Side::Bid, m.price, qty, m, taker_id);
    else emit_event(Ev::Expired, taker_id, qty);
  }
  emit_ack(m, taker_id);
}
```

Micro-notes the implementation must keep:

- **Prefetch one maker ahead.** The FIFO walk is a dependent chain of pool loads; `__builtin_prefetch` on `mk.next` overlaps the next line fetch with the current fill's arithmetic. Guard on `NIL` before forming the address.
- **Branch layout.** Realistic flow is add/cancel dominant; full sweeps are the minority. Annotate accordingly (`[[likely]]` on the no-cross exit, `[[unlikely]]` on STP and validation failure) so the fall-through path is the common one and the BTB stays clean.
- **Cancel** is: `is_live(id)` (one compare, 1.5), unlink via `prev/next`, decrement `total_qty`/`count`, possibly clear a bitmap bit and re-derive `best`, `pool.free(slot)`, emit `CancelOk`. No branches scale with book size.
- **Replace** follows venue convention: quantity decrease edits `qty_open` in place and keeps time priority; quantity increase or any price change executes as atomic cancel+new with a fresh ID and new priority.

### 2.5 Market data path: deltas out, shadow book downstream **[D5]**

The matcher emits `EngineEvent`s (trades, per-level `LevelDelta` with the new aggregate) into the MD egress ring as a byproduct of matching, at the cost of one 64B ring write per book mutation. The MD thread then:

1. Maintains its **own shadow ladder** (same flat-array structure, rebuilt purely from deltas). The matcher's book is never read by anyone else, so there is nothing to lock and no reader-induced coherence traffic on matcher-owned lines.
2. **Conflates** per level between publish ticks: only the latest aggregate per touched level survives into a depth snapshot frame. Bursts cost the publisher work, never the matcher.
3. Serializes depth snapshots into large outbound frames using **non-temporal stores** (`_mm256_stream_si256`, then `_mm_sfence` before handoff) **[D6]**. These frames are written once, read by the network stack, and never re-read by the writer; streaming them bypasses the cache hierarchy so a 50-level snapshot burst cannot evict the matcher-adjacent working set from shared L3. Do **not** use NT stores for ring slots: the consumer reads those within nanoseconds and wants them served from cache, not DRAM.

**Optional top-of-book seqlock.** If some consumer needs ToB with lower latency than the ring hop, publish a single 64B block `{seq, bid_px, bid_qty, ask_px, ask_qty}` under a single-writer seqlock: matcher bumps `seq` to odd, writes fields, bumps to even (release); readers spin on even-and-stable. Writer cost is a handful of stores on a line only it writes; readers absorb all retry cost. Ship it disabled by default; the delta ring is the canonical feed.

### 2.6 Sequencing, journaling, recovery

- Every egress event carries `seq`, assigned monotonically by the matcher alone. The event tape **is** the state: replaying it reconstructs any downstream view.
- The report thread appends the raw event tape (and the inbound tape, forwarded by gateways) to an on-disk journal with buffered writes. Recovery = replay inbound tape through a fresh engine; determinism (rule 5) guarantees identical outcomes. Journaling never touches the matcher.
- Sequence gaps are structurally impossible in-process; the MD protocol still carries `seq` so external consumers can detect their own transport loss.

---

## 3. Benchmarking, profiling & hardware tuning

### 3.1 TSC discipline

```cpp
#include <x86intrin.h>
inline uint64_t tsc_begin() { _mm_lfence(); return __rdtsc(); }          // fence before start
inline uint64_t tsc_end()   { unsigned a; uint64_t t = __rdtscp(&a);     // waits for prior ops
                              _mm_lfence(); return t; }                  // fence after stop
```

- Startup checks `/proc/cpuinfo` for `constant_tsc` and `nonstop_tsc` and aborts the bench if absent; without the invariant TSC the numbers are fiction.
- Calibrate cycles-per-nanosecond against `clock_gettime(CLOCK_MONOTONIC_RAW)` over a 1-second window at init; report both cycles and ns.
- `lfence; rdtsc` for interval start and `rdtscp; lfence` for interval end is the canonical pattern that stops the out-of-order core from hoisting work across the measurement boundary. `rdtscp`'s aux read also lets the harness discard samples that migrated cores (they should be zero once pinned; a nonzero count is itself a config failure signal).

### 3.2 Two harnesses, two jobs

**Google Benchmark for operator-level microbenchmarks.** Answers "what does one `add_order` cost against a book in state X". Good for regressions and A/B on data-structure changes; not adequate for tails, because GB reports central tendencies per iteration batch.

```cpp
static void BM_AddPassive(benchmark::State& st) {
  EngineFixture f;                                // seeded book: 64 levels x 8 orders/side
  uint64_t i = 0;
  for (auto _ : st) {
    InboundMsg m = f.passive_add(i++);            // never crosses: isolates insert path
    benchmark::DoNotOptimize(f.engine.on_msg(m));
    benchmark::ClobberMemory();
  }
  st.SetItemsProcessed(st.iterations());          // reports Mops/sec
}
BENCHMARK(BM_AddPassive);
BENCHMARK(BM_CancelRandom);
BENCHMARK(BM_AggressiveSweep_3Levels);
```

Fixture rules: seed the book *outside* the timed loop, pre-generate the message stream into a flat array so RNG cost never pollutes samples, and cycle cancels over pre-planted IDs.

**Custom replay harness for tail latency and throughput.** This is the number that matters.

- A generator thread produces a realistic mixed tape (default mix 55% add / 35% cancel / 10% aggress; price random walk around mid; Poisson inter-arrivals at a target rate) into the real ingress rings, exactly as production gateways would.
- **Coordinated omission is handled explicitly.** Each message carries its *scheduled* send time; latency is measured from scheduled time to matcher emission, not from actual enqueue. If the system stalls, the queueing delay the stall caused lands in the histogram instead of silently vanishing. Report both corrected and raw distributions.
- The matcher stamps `ts_match` on emission; the harness computes deltas and writes raw `uint32_t` cycle counts into a pre-sized flat array (e.g. 100M samples = 400 MB, allocated before the run). Percentiles (p50/p90/p99/p99.9/max) come from a post-process sort or an HDR-style log-bucket histogram; nothing heavier than one array store happens during measurement.
- Separate runs for latency (moderate rate, long duration) and saturation throughput (rate ramp until ring drops appear; report sustained Mops/sec at zero drops).

**Indicative per-op targets** on a pinned, isolated modern x86 core, book warm (these are engineering targets to gate against, not promises): passive add p50 < 120ns / p99 < 350ns; cancel p50 < 80ns / p99 < 250ns; single-level cross p99 < 500ns; end-to-end gateway-enqueue to event-emission p99 < 1.0us including two ring hops.

### 3.3 Profiling loop

```
perf stat -C 3 -e cycles,instructions,branches,branch-misses,\
L1-dcache-load-misses,LLC-load-misses,dTLB-load-misses -- <replay run>
perf c2c record -a -- sleep 30 && perf c2c report      # false sharing: expect ~zero HITM
perf record -g -C 3 -- <replay run> && perf report     # hot-spot flamegraph
```

Standing expectations to verify every tuning pass: IPC > 2.5 on the matcher, branch-miss rate < 1%, dTLB misses ~0 after hugepage bring-up, no remote-NUMA accesses, no HITM lines attributable to engine structures.

### 3.4 OS & kernel checklist

Kernel command line (matcher and friends on cores 2-5):

```
isolcpus=domain,managed_irq,2-5 nohz_full=2-5 rcu_nocbs=2-5 irqaffinity=0-1
processor.max_cstate=1 intel_idle.max_cstate=0 nmi_watchdog=0 nosoftlockup audit=0
default_hugepagesz=2M hugepagesz=2M hugepages=512 transparent_hugepage=madvise
```

| Setting | Why |
|---|---|
| `isolcpus` + `nohz_full` + `rcu_nocbs` | No scheduler, no tick interrupt, no RCU callbacks on hot cores: removes the 1-4us periodic spikes that otherwise own your p99.9 |
| C-state caps (`max_cstate`) | Deep sleep exit costs tens of microseconds; a busy-spin design should never sleep, but caps make it impossible. `idle=poll` is the extreme option, at real wattage cost |
| Governor `performance`, turbo pinned/off | `cpupower frequency-set -g performance`; for benchmarking, fix the frequency so run-to-run variance is measurement, not DVFS |
| Explicit 2M hugepages, THP `madvise` | Predictable TLB behavior; `madvise`-only THP stops `khugepaged` from stalling cores with page collapses |
| `irqaffinity` + `systemctl stop irqbalance` | Device interrupts stay on housekeeping cores |
| `mlockall(MCL_CURRENT\|MCL_FUTURE)` at init | A page fault on the matcher is a catastrophic latency event; make it impossible |
| `/dev/cpu_dma_latency` held open at 0 | Runtime PM QoS: belt-and-braces against C-state entry |
| `numactl --membind` to the local node | All slabs and rings on the matcher's NUMA node; a remote DRAM hit doubles memory latency |
| `nmi_watchdog=0`, `numa_balancing` off | Both inject periodic cross-core noise |
| `mitigations=off` (bench box ONLY) | Quantifies speculation-mitigation overhead. Never on anything internet-facing; document the delta and leave mitigations on for production numbers |

### 3.5 Compiler & link

- Release: `-O3 -march=native -mtune=native -flto -DNDEBUG -fno-plt`, engine core additionally `-fno-exceptions -fno-rtti` (error paths are reason codes; unwinding machinery has no place on the hot path). `-Wall -Wextra -Werror` everywhere, all build types.
- CMake: `CMAKE_INTERPROCEDURAL_OPTIMIZATION=ON` for the engine and replay targets; GTest/GBench pinned via `FetchContent` and excluded from LTO if link times bite.
- Hints where measured, not sprayed: `[[likely]]/[[unlikely]]` per 2.4, `std::assume_aligned<64>` on slab and ring accessors, `__restrict` on the few hot functions taking two buffers.
- Optional stage: PGO (`-fprofile-generate`, run the replay corpus, `-fprofile-use`). Typically worth 3-8% on branch-heavy dispatch; keep the corpus checked in so the profile is reproducible.
- Sanitizer presets (ASan+UBSan, TSan) build the same sources with sanitizers on and `-O1`; they gate CI but never produce latency numbers.

---

## 4. Hand-off

`CLAUDE.md` (companion file) is the enforcement layer: hard constraints, repo layout, build presets, the edge-case ledger (partial fills, STP, fixed-point rules, ID collisions, and eleven more), the testing doctrine including the differential oracle, and milestones M1-M5 with definitions of done. Drop both files in the repo root; point Claude Code at `CLAUDE.md` and start at M1.
