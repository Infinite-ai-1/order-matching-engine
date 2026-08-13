# 003: The MD egress ring carries the full order lifecycle, not just {Trade, LevelDelta}

**Status:** closed -- implemented, mechanical rationale below, no measurement needed (an interface/scope decision, not a performance claim).

## What BLUEPRINT.md literally says

BLUEPRINT.md 2.5: "The matcher emits `EngineEvent`s (trades, per-level `LevelDelta`
with the new aggregate) into the MD egress ring as a byproduct of matching." Read
narrowly, that names exactly two `Ev` kinds landing on the MD ring: `Trade` and
`LevelDelta`. Section 2.5's three numbered steps (shadow ladder, conflation,
NT-store snapshot serialization) are all specified purely in terms of an
aggregated **depth** feed -- what real market-data terminology calls L2.

## What this session was asked to build

M5's explicit scope (this session's prompt) is "zero-copy L2 depth **and L3
order feeds**, event fanout, snapshot recovery." L3 (market-by-order) is a
different data product from L2 (market-by-price): a subscriber reconstructs the
resting order queue itself -- order added, order reduced, order removed,
executed -- not just each level's aggregate. `LevelDelta` alone cannot produce
this; `Trade` alone cannot either (it says nothing about resting orders that
were added or canceled without trading).

## The decision

`OrderBook::emit()` now mirrors every event it sends to the report ring
(`Ack`, `Trade`, `CancelOk`, `Expired`) onto the optional MD ring too --
`Reject` is the only kind excluded, since a rejected message never touched
book state and carries nothing an MD subscriber needs. `LevelDelta` remains
MD-ring-only (never sent to the report ring; it never was, in any milestone up
to this one), emitted from the four places a level's `total_qty` actually
changes (`rest`, the matching loop's per-fill decrement, `unlink_free`,
`stp_resolve`'s decrement-and-cancel branch). Downstream, `md/l3_fanout.hpp`
relays the full mirrored stream as the L3 feed; `md/shadow_ladder.hpp` filters
it down to `LevelDelta` only for L2. Both read from the same physical ring and
the same `EngineEvent` wire type -- no reformatting, no second schema.

## Mechanical rationale

- **Why mirror instead of a third ring per feed:** L2 and L3 are two *views*
  over the same underlying order-lifecycle stream, not two independent data
  sources. One MD ring carrying everything (Trade/Ack/CancelOk/Expired/LevelDelta)
  and letting each downstream consumer filter by `.kind` is simpler than
  wiring N physical rings for N market-data products, and keeps `seq` shared
  and monotonic across both feeds for free (recovery/gap-detection needs this).
- **Why not send `LevelDelta` to the report/journal ring too:** the journal's
  job (BLUEPRINT.md 2.6) is replay-based recovery of *engine* state from the
  *inbound* tape, and client-facing execution reporting -- level aggregates
  are neither. Keeping `LevelDelta` MD-only avoids growing the journal's
  on-disk format and its consumer's per-event branching for data it never uses.
- **Why `Reject` is excluded:** it is the one kind that provably changes
  nothing about book state (`process_new` returns before `pool_.alloc()` on
  every `Reject` path) -- forwarding it would cost a ring write for zero
  informational value to any MD subscriber.

## Cost this adds

Every mirrored event is a second 64B `SpscRing::try_push`, paid only when
`md_events` is actually wired (`OrderBook`'s new constructor parameter
defaults to `nullptr`; every M2-M4 call site -- oracle tests, bench, existing
runtime wiring -- is unchanged and pays nothing extra). When MD *is* wired,
this roughly doubles matcher-side ring-write volume for non-`Reject` events
and adds one `LevelDelta` write per level mutation on top -- exactly the
"fan-out costs N physical writes for N consumers" tradeoff BLUEPRINT.md
already accepts for splitting MD off the report ring in the first place,
just extended from 2 event kinds to 5.
