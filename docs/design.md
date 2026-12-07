# Design: the reference engine and the pooled engine

Two engines implement one contract ([semantics.md](semantics.md)) and satisfy one C++ concept
(`OrderBook`, in `include/lob/book.hpp`). Every engine test is a typed test that runs on both.
The **reference engine** is written to be read and is the oracle. The **pooled engine** keeps the
same observable behaviour with bounded memory: everything is allocated when the book is built, and
`apply()` never touches the heap (gate A11). The differential runner checks that they agree after
every command (gate A3).

This document compares the two designs, then gives the capacity, exception-safety and memory
reasoning for the pooled engine. Performance is not measured until Phase 5. No speed claim is
made here; the complexity table says what each design *should* cost.

## Side by side

| | Reference (`src/reference/`) | Pooled (`src/pooled/`, `include/lob/pooled/`) |
|---|---|---|
| Orders | `std::list<Order>` node per order | `OrderPool`: preallocated array of 56-byte slots |
| Time priority | the list's order | intrusive doubly-linked FIFO through 32-bit slot indices |
| Free orders | returned to the allocator | LIFO free list threaded through the free slots |
| Price levels | `std::map<Price, Level>` per side | preallocated `Level` array + free stack; per side a sorted array of `(price, level)`, worst first |
| ID index | `std::unordered_map<(participant, cl_id), iterators>` | `IdIndex`: open addressing, linear probing, load ≤ 1/2, backward-shift deletion |
| Handles | iterators (invalid after erase, undetectably) | `{slot, generation}`; a released slot's generation moves on, so old handles stop resolving |
| Events | vector, grows as needed | vector reserved for the largest possible command |
| Memory | proportional to use; allocates per resting order | proportional to configured capacity; nothing after construction |
| `bad_alloc` | possible mid-command; book then unspecified | only in the constructor; `apply()` cannot allocate |

Both engines share the validation code (`lob/validation.hpp`), so field checks run in the same
order and give the same reject codes. Each engine has its own matching code. Sharing that would
make the differential test compare a function with itself.

## The pooled engine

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

### Price levels

Levels live in a preallocated array; a free stack hands out unused ones. Each side keeps a sorted
`std::vector<LevelRef{price, level}>`, reserved at construction for every level, ordered **worst
price first so the best level is at the back**. The operations that dominate matching then touch
only the end of the array:

- the best price is `back()`;
- a level emptied by matching is always the best one, so it is a `pop_back()`;
- a new level at or near the touch is inserted close to the end.

The cost is a level added or removed `d` positions behind the best: a binary search plus a shift
of `d` 16-byte entries. A tree would make that O(log L), but needs nodes, pointers and
rebalancing, or a custom allocator. The spec allows either. It asks to keep ordered price levels
unless a measured use case justifies another structure, and a price-indexed array is the separate
tick-ladder engine of Phase 3b. Phase 5 will measure whether the shift matters on deep books.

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
| each side's ladder | `max_price_levels` | one side may hold every level, so both are reserved in full |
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
`ReplaceCountsLevelsAsIfTheOldOrderWereGone`, typed so they run on both engines).

## Exception safety

**Reference engine.** Logical capacity is enforced exactly, before any change. Physical allocation
(map, list and hash nodes, rehashing, the event vector) can still throw `std::bad_alloc` in the
middle of a command, and the book would then be unspecified. That is stated in the header and in
[limitations.md](limitations.md); the reference engine is the oracle, not the production design.

**Pooled engine.**

- *Construction* allocates everything and may throw `std::bad_alloc` for a capacity that does not
  fit in memory; then no book exists. `lob_replay` and `lob_recover` report that as an input error
  ("the pooled engine could not allocate memory for the configured capacity").
- *`apply()`* calls nothing that can throw. Every vector it changes has the room reserved, and
  its elements are trivially copyable, so `insert`, `erase`, `push_back` and `emplace_back`
  neither allocate nor throw. The command itself runs in a `noexcept` function, so a broken
  reservation would stop the program rather than leave a half-changed book. No user code runs until the events are delivered. The allocation
  test counts every `operator new` call inside `apply()` over 65,000 commands, on all three
  workloads and on a book restored from a snapshot, and requires zero.
- *Rejects are all-or-nothing.* Every check runs before the first change: a rejected command
  changes no liquidity, and a failed replace leaves the old order where it was. This is checked
  after every random command by the property tests, and on both engines.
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
| price level | 68 | `Level` (32), a `LevelRef` in each side's ladder (2 × 16), a free-stack entry (4) |
| participant | 8 | the consumed client-ID mark |

The default capacity (100,000 orders, 10,000 levels, 1,024 participants) therefore costs about
5.6 MB of slots, 11.2 MB of event buffer, 6.3 MB of index (262,144 entries) and 0.7 MB of levels:
**about 24 MB**, allocated up front whether the book is empty or full. The event buffer is the
largest part because it is sized for one order sweeping the entire book. Delivering events
straight to the sink would remove it, but a sink could then observe a command halfway through.

The reference engine's memory follows the live book instead and is not bounded in advance. It is
not measured here; Phase 5 measures both engines.

## Complexity

`L` levels on a side, `d` the number of levels between a price and the best price, `k` the orders
a command fills.

| Operation | Reference | Pooled |
|---|---|---|
| find an order by ID | O(1) expected | O(1) expected, load ≤ 1/2 |
| rest at an existing level | O(log L) | O(log L) |
| rest at a new level | O(log L) | O(log L) + O(d) shift |
| cancel or reduce | O(1) expected; O(log L) if the level empties | O(1) expected; O(log L + d) if the level empties |
| match | O(k), plus O(log L) per emptied level | O(k); an emptied best level is a `pop_back` |
| allocations per resting order | at least 2 (list node, hash node), plus a map node for a new level | 0 |
| snapshot | O(orders + levels) | O(orders + levels) |

## How the two are kept identical

- **Typed tests:** every lifecycle, golden, random-stream, extreme-value and restart test runs on
  both engines (`tests/support/harness.hpp`, `Engines`).
- **Differential runner** (`include/lob/differential.hpp`, `lob_diff`): the same commands go to
  both engines. After every command the `ApplyResult`, every event field and the full snapshot
  must match, and both engines' self-checks must pass. Gate A3 runs 100 seeds × 10,000 commands
  over three workloads: a tight capacity, so capacity rejects and full books are common; the
  default capacity; and a deep book with 50 participants.
- **Shrinker:** on a divergence, delta debugging cuts the commands down to a 1-minimal list
  (removing any one command makes the engines agree), renumbered from seq 1. While shrinking,
  events are compared after every command but snapshots only at the end, which is faster. The run
  stops at the first divergence, so the last command of the list being shrunk is where the states
  already differ; a candidate counts as failing only if it really diverges.
  `lob_diff --repro FILE` writes the result as a journal that `lob_recover` replays.
- **Cross-engine restart:** snapshots and journals written during a run on either engine restore
  on either engine to the same final state and events.
- **Differential fuzzing:** the commands fuzz target applies every parsed command to both engines
  and compares them the same way.
- **Mutation testing:** bugs planted one at a time in the pooled engine must each fail at least one
  test ([notes/phase-3.md](notes/phase-3.md)).
