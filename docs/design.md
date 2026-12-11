# Design: the reference, pooled and ladder engines

Three engines implement one contract ([semantics.md](semantics.md)) and satisfy one C++ concept
(`OrderBook`, in `include/lob/book.hpp`). Every engine test is a typed test that runs on all three.

- The **reference engine** is written to be read and is the oracle.
- The **pooled engine** keeps the same observable behaviour with bounded memory: everything is
  allocated when the book is built, and `apply()` never touches the heap (gate A11).
- The **ladder engine** is the pooled engine's order handling with a different price-level store:
  one level per tick of the price band and a bitmap per side to find the best price, instead of a
  sorted array per side. It is also allocation-free in `apply()`.

The differential runner checks that the pooled and ladder engines both agree with the reference
after every command (gate A3).

This document compares the designs, then gives the capacity, exception-safety and memory
reasoning for the preallocated engines. Performance is not measured until Phase 5. No speed claim
is made here; the complexity table says what each design *should* cost.

## Side by side

The pooled and ladder engines share everything except the price-level store
([below](#two-level-stores)), so this table compares the reference engine with that shared core.

| | Reference (`src/reference/`) | Pooled and ladder (`src/pooled/`, `include/lob/pooled/`) |
|---|---|---|
| Orders | `std::list<Order>` node per order | `OrderPool`: preallocated array of 56-byte slots |
| Time priority | the list's order | intrusive doubly-linked FIFO through 32-bit slot indices |
| Free orders | returned to the allocator | LIFO free list threaded through the free slots |
| Price levels | `std::map<Price, Level>` per side | a level store: sorted arrays (pooled) or one level per tick plus bitmaps (ladder) |
| ID index | `std::unordered_map<(participant, cl_id), iterators>` | `IdIndex`: open addressing, linear probing, load ≤ 1/2, backward-shift deletion |
| Handles | iterators (invalid after erase, undetectably) | `{slot, generation}`; a released slot's generation moves on, so old handles stop resolving |
| Events | vector, grows as needed | vector reserved for the largest possible command |
| Memory | proportional to use; allocates per resting order | proportional to configured capacity; nothing after construction |
| `bad_alloc` | possible mid-command; book then unspecified | only in the constructor; `apply()` cannot allocate |

All engines share the validation code (`lob/validation.hpp`), so field checks run in the same
order and give the same reject codes. The reference engine has its own matching code. Sharing
that would make the differential test compare a function with itself.

The pooled and ladder engines do share their matching code: both are the class template
`pooled::Engine<Levels>` (`include/lob/pooled/engine.hpp`, `src/pooled/engine.cpp`, explicitly
instantiated for both stores), and `PooledBook` and `LadderBook` are thin named subclasses. Every
comparison is still against the independently written reference engine, so a bug in the shared
core shows up in both candidates at once rather than going unseen. What comparing the two of them
adds is evidence about the level stores, the only part that differs.

## The preallocated core

### Order slots and handles

`OrderPool` holds one `OrderSlot` per possible live order: identity, price, leaves, owning level,
FIFO links, generation, and a live flag. A level's FIFO is the linked list `head → next → … →
tail` through slot indices, so adding or removing an order anywhere in a queue is O(1) with no
node allocation.

Free slots form a LIFO list through the same `next` field. LIFO reuses the most recently freed
slot, which is likely still in cache.

A `Handle` is `{slot, generation}`. `release()` increments the slot's generation, so a handle
kept past its order's release no longer resolves (`get()` returns null). It can never quietly
name the next order placed in that slot. This is the spec's "can a stale pool handle cancel a
different order?": the engine itself never keeps handles past a release (the index entry goes
first). The generation makes a mistake detectable rather than silent. Tests:
`OrderPool.AStaleHandleNeverResolvesToTheSlotsNextOrder`, and
`PooledBook.ACancelledOrdersIdCannotReachTheOrderReusingItsSlot` end to end. The generation is
32 bits; one slot would have to be reused 2^32 times while a stale handle was held for it to wrap.

Indices rather than pointers keep a link at 4 bytes and make the book a plain value: copying or
moving it copies the arrays, and every link is still valid.

### ID index

`(participant, cl_id) → Handle`, open addressing with linear probing in a power-of-two table at
least twice the maximum number of entries. The load factor never exceeds 1/2, so every probe ends
at an empty slot and expected probe lengths stay short. Deletion shifts later entries of the same
probe run back into the hole, unless that would move an entry before its own home. There are no
tombstones. That matters for an order book's churn of insert-then-erase: tombstones would
accumulate and lengthen probes until a rehash, and a rehash allocates. The unit tests check the
index against `std::map` under random inserts and erases at several sizes, including heavy churn
at full load.

The hash is SplitMix64's finaliser over `cl_id × golden-ratio ⊕ participant`. It is fast and
spreads sequential IDs well, but it is not keyed, so a participant who knows it could choose IDs
that collide (see limitations).

### Price levels: the level store interface

The core does not know how levels are stored. It asks a *level store* (the `LevelStore` concept in
`include/lob/pooled/level.hpp`) for six things, all O(1) or close to it in both stores:

| Call | Meaning |
|---|---|
| `find(side, price)` | the level at that price on that side, or `kNoLevel` |
| `add(side, price)` / `remove(id)` | create an empty level / drop an empty one |
| `best(side)` | the best level on a side, or `kNoLevel` |
| `next_worse(id)` | the next level away from the touch on the same side (snapshot and self-check only) |
| `price(id)`, `store[id]` | a level's price, and its `Level`: FIFO head and tail, order count, total leaves, side |

A `Level` is 24 bytes. Its side is unset while it holds no level, which is how both stores mark
free records. Each store also has a `check()` for its own structure, which the engine's
`check_invariants()` runs first.

### Two level stores

**Sorted arrays (`SortedLevels`, the pooled engine).** Levels live in a preallocated array; a free
stack hands out unused ones. Each side keeps a sorted `std::vector<{price, level}>`, reserved at
construction for every level, ordered **worst price first so the best level is at the back**. The
operations that dominate matching then touch only the end of the array:

- the best price is `back()`;
- a level emptied by matching is always the best one, so it is a `pop_back()`;
- a new level at or near the touch is inserted close to the end.

The cost is a level added or removed `d` positions behind the best: a binary search plus a shift
of `d` 16-byte entries. A tree would make that O(log L), but needs nodes, pointers and
rebalancing, or a custom allocator. The spec allows either. It asks to keep ordered price levels
unless a measured use case justifies another structure. Memory follows the level capacity, not
the price band.

**A tick ladder (`TickLevels`, the ladder engine).** One `Level` record per tick of the
instrument's price band, indexed by `price - min_price`, so finding, adding and removing a level
anywhere is an array access. One record per tick serves both sides: a price never has a bid level
and an ask level at once, because the book is uncrossed after every command and a taker consumes
the levels it crosses before it rests.

Each side has a `TickBitmap` marking its occupied ticks, with summary layers above it: each higher
layer has one bit per 64-bit word of the layer below, set while that word is non-zero, up to a
single top word. Finding the best bid is "the highest set bit at or below the top of the band":
check the rest of the current word, and if it is empty, climb to the layer above and look left
there; then come down taking the highest bit of one word per layer. A band of 2^22 ticks has four
layers, so the best price is at most eight word reads away however sparse the book is. Setting or
clearing a bit updates the summaries only while a word's emptiness changes, which is usually just
the first word.

The cost is memory that follows the width of the price band, not the size of the book: 24 bytes
per tick whether or not it holds a level. The default band of 1 to 1,000,000 costs 24 MB of
levels, and the store refuses (with `std::invalid_argument`, at construction) a band wider than
`TickLevels::kMaxTicks` = 2^22 ticks, about 100 MB. The tools report that as an input error naming
the band. The level capacity (`max_price_levels`) is still enforced, by the shared core, so both
engines reject the same commands.

| | Sorted arrays (pooled) | Tick ladder |
|---|---|---|
| best price | `back()`, O(1) | bitmap search, ≤ 2 words per layer |
| find a level | binary search, O(log L) | array index, O(1) |
| add or remove a level `d` behind the best | O(log L + d) shift | O(1) + bitmap update |
| remove the best level (after matching) | `pop_back()` | O(1) + bitmap update |
| next level away from the touch | binary search, O(log L) | bitmap search |
| memory | 68 bytes × `max_price_levels` | 24 bytes × ticks in the band, plus 2 bits per tick |
| self-check (`check()`) | O(L) | O(ticks in the band) |

### Events

Like the reference engine, the pooled engine collects a command's events and delivers them after
the command has finished, so a sink never sees a half-applied command. The buffer is reserved for
the largest command possible (below) and is reused, so it never grows.

## Capacity reasoning

Every container `apply()` touches has a bound, and the constructor reserves exactly that bound:

| Container | Bound | Why it holds |
|---|---|---|
| order slots | `max_live_orders` | a GTC order is checked for a free slot *before* its first fill (the preflight); a replace frees the old order's slot first |
| levels | `max_price_levels` | a GTC order at a price with no level is checked for a free level before its first fill; a replace counts levels as if the old order were already gone |
| each side's sorted array (pooled) | `max_price_levels` | one side may hold every level, so both are reserved in full |
| tick records and bitmaps (ladder) | the price band | an order's price is checked against the band before the store is touched |
| index entries | `max_live_orders` | one entry per live order; table ≥ 2 × that |
| events | `max_live_orders + 3` | REPLACED + ACK + one TRADE per resting order + RESTED or EXPIRED |
| client-ID marks | `max_participants + 1` | indexed by participant ID |

The event bound: every trade except the taker's last fully fills, and so removes, a resting order.
A command therefore trades at most once per resting order. Self-trade prevention ends the command
with one EXPIRED instead of a trade.

The preflight is what answers the spec's "can an order be partially executed before a capacity
error?": no. A GTC order that might rest is rejected before matching if a slot (or, for a new
price, a level) would not be available, even if it would in fact fill completely. The rule is
conservative, and it is the one the reference engine follows too
(`Lifecycle.OrderCapacityIsAConservativePreflight`, `LevelCapacityCountsLevelsOnBothSides`,
`ReplaceCountsLevelsAsIfTheOldOrderWereGone`, typed so they run on every engine).

## Exception safety

**Reference engine.** Logical capacity is enforced exactly, before any change. Physical allocation
(map, list and hash nodes, rehashing, the event vector) can still throw `std::bad_alloc` in the
middle of a command, and the book would then be unspecified. That is stated in the header and in
[limitations.md](limitations.md); the reference engine is the oracle, not the production design.

**Pooled and ladder engines.**

- *Construction* allocates everything and may throw `std::bad_alloc` for a capacity that does not
  fit in memory; then no book exists. The ladder also throws `std::invalid_argument` for a price
  band wider than it allows. `lob_replay`, `lob_recover` and `lob_diff` report either as an input
  error ("the ladder engine cannot run this configuration: the price band has 9000000 ticks; ...").
- *`apply()`* calls nothing that can throw. Every vector it changes has the room reserved, and
  its elements are trivially copyable, so `insert`, `erase`, `push_back` and `emplace_back`
  neither allocate nor throw. The command itself runs in a `noexcept` function, so a broken
  reservation would stop the program rather than leave a half-changed book. No user code runs
  until the events are delivered. The allocation test counts every `operator new` call inside
  `apply()` over 65,000 commands per engine, on all three workloads and on a book restored from a
  snapshot, and requires zero.
- *Rejects are all-or-nothing.* Every check runs before the first change: a rejected command
  changes no liquidity, and a failed replace leaves the old order where it was. This is checked
  after every random command by the property tests, on every engine.
- *Event delivery* happens after the command is complete. If the sink throws, the book already
  holds the command's result and the remaining events of that command are not delivered. That is
  the same as the reference engine, and the caller's journal still has the command.

## Memory

Measured with `sizeof` on arm64 macOS (libc++); 64-bit Linux has the same layout.

| Per | Bytes | Made of |
|---|---|---|
| order slot | 56 | `OrderSlot` |
| order slot | 112 | one event-buffer entry (`Event`) |
| order slot | 48 to 96 | index entries of 24 bytes; the table is `bit_ceil(2 × max_live_orders)` entries |
| price level (pooled) | 68 | `Level` (24) and its price (8), a `{price, level}` entry reserved in each side's array (2 × 16), a free-stack entry (4) |
| tick of the band (ladder) | 24 + 2 bits | a `Level` record, and a bit in each side's bitmap (the summary layers add 1/63 more) |
| participant | 8 | the consumed client-ID mark |

The default capacity (100,000 orders, 10,000 levels, 1,024 participants) therefore costs about
5.6 MB of slots, 11.2 MB of event buffer and 6.3 MB of index (262,144 entries) in both preallocated engines.
The pooled engine adds 0.7 MB of levels, **about 24 MB** in all. The ladder adds 24 MB of tick
records and 0.25 MB of bitmaps for the default band of 1,000,000 ticks, **about 47 MB**. Either is
allocated up front whether the book is empty or full. The event buffer is the largest shared part
because it is sized for one order sweeping the entire book. Delivering events straight to the
sink would remove it, but a sink could then observe a command halfway through.

The reference engine's memory follows the live book instead and is not bounded in advance. It is
not measured here; Phase 5 measures every engine.

## Complexity

`L` levels on a side, `d` the number of levels between a price and the best price, `k` the orders
a command fills, `T` the ticks in the price band. "Bitmap" is a bitmap search or update: one word
per layer up and down, at most 4 layers for the largest band allowed, usually one word.

| Operation | Reference | Pooled | Ladder |
|---|---|---|---|
| find an order by ID | O(1) expected | O(1) expected, load ≤ 1/2 | same as pooled |
| rest at an existing level | O(log L) | O(log L) | O(1) |
| rest at a new level | O(log L) | O(log L) + O(d) shift | O(1) + bitmap |
| cancel or reduce | O(1) expected; O(log L) if the level empties | O(1) expected; O(log L + d) if the level empties | O(1) expected; + bitmap if the level empties |
| match | O(k), plus O(log L) per emptied level | O(k); an emptied best level is a `pop_back` | O(k), plus a bitmap search per emptied level |
| allocations per resting order | at least 2 (list node, hash node), plus a map node for a new level | 0 | 0 |
| snapshot | O(orders + levels) | O(orders + L log L) | O(orders + L × bitmap) |
| self-check | O(orders + levels) | O(orders + L log L) | O(orders + T) |

## How the three are kept identical

- **Typed tests:** every lifecycle, golden, random-stream, extreme-value and restart test runs on
  every engine (`tests/support/harness.hpp`, `Engines`).
- **Differential runner** (`include/lob/differential.hpp`, `lob_diff`): the same commands go to
  the reference engine and any number of candidates in lockstep. After every command each
  candidate's `ApplyResult`, every event field and its full snapshot must match the reference's,
  and every engine's self-check must pass; a difference names the candidate. Gate A3 runs the
  pooled and ladder engines together, 100 seeds × 10,000 commands over three workloads: a tight
  capacity, so capacity rejects and full books are common; the default capacity; and a deep book
  with 50 participants.
- **Shrinker:** on a divergence, delta debugging cuts the commands down to a 1-minimal list
  (removing any one command makes the engines agree), renumbered from seq 1. While shrinking,
  events are compared after every command but snapshots only at the end, which is faster. The run
  stops at the first divergence, so the last command of the list being shrunk is where the states
  already differ; a candidate counts as failing only if it really diverges.
  `lob_diff --repro FILE` writes the result as a journal that `lob_recover` replays.
- **Level stores against a model:** both stores, and the bitmap, are checked against `std::map`
  and `std::set` under random use, including bitmaps with four layers.
- **Cross-engine restart:** snapshots and journals written during a run on any engine restore on
  every engine to the same final state and events.
- **Differential fuzzing:** the commands fuzz target applies every parsed command to all three
  engines (the ladder when the band is at most 65,536 ticks) and compares them the same way.
- **Mutation testing:** bugs planted one at a time in the engines must each fail at least one test
  ([notes/phase-3.md](notes/phase-3.md), [notes/phase-3b.md](notes/phase-3b.md)).
