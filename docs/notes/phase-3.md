# Phase 3 — pooled engine, allocation counter, differential runner

**Built:** a second matching engine, `PooledBook`. It has preallocated order slots with an
intrusive FIFO, generation-checked handles, a bounded open-addressed ID index, preallocated price
levels kept in sorted arrays, and a worst-case event buffer. Also new:
- an allocation counter that replaces the global `operator new`;
- the differential runner and a delta-debugging shrinker (`include/lob/differential.hpp`);
- the `lob_diff` tool;
- `--engine pooled` in `lob_replay` and `lob_recover`.

Gates **LOB-A3** (differential replay) and **LOB-A11** (no allocation in `apply()`) pass. **A4–A6**
now pass on both engines. The design report is [docs/design.md](../design.md).

**Evidence:** 216 ctest cases pass in debug, ASan + UBSan, and release on macOS arm64 (Apple
clang), up from 146 in Phase 2. The 47 typed engine tests now also run on the pooled engine, and
23 cases are new. clang-format is clean on every file, and clang-tidy is clean on `src/` and
`tools/` with warnings as errors.

- **A3:** 100 seeds × 10,000 commands over three workloads, cycled: a tight capacity (20 orders, 8
  levels), so full books and capacity rejects are common; the default capacity; and a deep book
  with 50 participants. That is 1,000,000 commands, 1,871,927 events, 277,699 rejects and 367,902
  trades, with up to 729 resting orders. After *every* command the `ApplyResult`, every field of
  every event, and the full snapshot (levels, FIFO order, leaves, counters, client-ID marks) are
  identical, and both engines pass their structural self-check. This takes 8 s in release on an
  M1. Debug and ASan run 12 seeds × 2,000 to stay fast.
- **A11:** zero `operator new` calls inside `apply()` over 65,000 pooled-engine commands: 3
  workloads × 4 seeds × 5,000, plus 5,000 more on a deep book restored from a snapshot. Positive
  controls: the counter's own test, and the reference engine, which must allocate more than 100
  times on the same stream. Building a pooled book makes the same number of allocations at
  capacity 10 and 1,000,000, so setup cost is one array per structure, not per order.
- **Cross-engine restart (A6):** each workload's 1,500-command run, written by either engine
  (journal, events and a snapshot every 250 commands), is recovered from each snapshot by both
  engines. That is 72 recoveries, all ending with the same events and state hash as the
  uninterrupted run.
- **Differential fuzzing:** the commands fuzz target now applies every parsed command to both
  engines and compares them as the runner does, under ASan + UBSan locally and libFuzzer in CI.
- **Mutation testing:** 21 bugs planted one at a time in the pooled engine:
  - LIFO instead of FIFO matching
  - a generation not bumped
  - a leaked slot
  - two broken backward shifts
  - a lookup that ignores the participant
  - an emptied level left on the ladder
  - a filled maker left in the index
  - no self-trade prevention
  - both capacity preflights off by one
  - a replace that never counts its level as vanishing
  - a new client ID not consumed on replace
  - a reduce that forgets the level total
  - a reversed ladder comparison
  - new levels always appended
  - an unlink that forgets the tail
  - snapshot levels restored in the wrong order
  - an event buffer reserved too small
  - an event buffer freed on every command
  - a replace that skips its same-price level check

  20 are caught, most by several layers at once (A3, the differential tests, the fuzz smoke test,
  the typed tests and the unit tests). The 21st, the replace that skips its same-price check, is
  *equivalent*: a replace at the same price that empties its level recreates that level, so the
  count cannot grow and no test could tell the difference.

## Decisions and trade-offs

**Same contract, separate code, shared validation.** The engines share the field checks in
`lob/validation.hpp`, so they reject for the same reasons in the same order. Matching, resting,
cancel, replace, capacity and restore are written twice. Sharing those would make the
differential test compare a function with itself. *Trade-off:* a bug in shared validation is
invisible to A3. The golden trace and the lifecycle tests, written from the contract, cover it.

**Slot indices with generations, not pointers.** A link is 4 bytes, and the book stays a plain
value (copying it copies arrays whose links are still valid). A handle is `{slot, generation}`,
and releasing a slot bumps its generation, so a stale handle stops resolving instead of naming
the next order in that slot. The engine never holds a handle past a release: the index entry is
erased first. The generation is for catching mistakes, and a unit test plus an end-to-end test
check it.

**Open addressing with backward-shift deletion.** `std::unordered_map` allocates a node per
insert even after `reserve()`, which rules it out. Tombstone deletion would accumulate tombstones
under order churn until a rehash, and a rehash allocates. Backward shift keeps the table compact
forever at a load of at most 1/2. The index is checked against `std::map` under random operations
at several sizes and under churn at full load. Mutation testing found that both ways of breaking
the shift are caught.

**A sorted array per side, best price at the back.** Matching only ever touches the best level, so
the best level should be the cheapest to reach and to remove: `back()` and `pop_back()`. A tree
would make deep insertions O(log L) instead of O(d), at the cost of nodes, pointers and a custom
allocator. The spec says to keep ordered levels unless a measurement justifies something else.
The price-indexed alternative is the separate tick-ladder engine of Phase 3b, and Phase 5 will
measure all three.

**The event buffer is sized for the worst command.** That is `max_live_orders + 3` events: a
replace that sweeps the whole book. It is the largest single cost, about 11 MB of the ~24 MB at
the default capacity. Delivering events straight to the sink would remove it, but a sink could
then observe a half-applied command, and a throwing sink would leave one. Both engines buffer.

**`apply_command` is `noexcept`.** Everything it changes has its room reserved. If that
reasoning were ever wrong, the program stops instead of continuing with a half-changed book.
clang-tidy's exception-escape check (correctly) sees the vectors' growth paths. The one
suppression says why they are unreachable, and the allocation test is the evidence.

**The allocation counter is its own executable.** Replacing the global `operator new` affects
everything linked into a program, so it lives in `lob_alloc_tests` and counts only around
`apply()`. Building a book, `snapshot()` and `check_invariants()` allocate by design. The
counter's self-test found that clang at `-O2` removes allocations whose memory is never used,
which the standard allows. The test now hands its pointers to an empty `asm` statement the
optimiser cannot see through. The engine's own allocations, if there were any, go into
containers that outlive the call, so they could not be removed that way. The reference engine's
positive control passes in release too.

**Compare after every command, not at the end.** A difference that later heals (say, two orders
swapped in a queue that is then fully traded) would be invisible in a final hash. Comparing
results, events and full snapshots after every command finds it at the command that caused it.
The runner is a template over the candidate, so the tests drive it with deliberately broken
engines: one with an event-visible bug, one visible only in the snapshot. They check that it
finds both and shrinks them to two and three commands.

**Delta debugging for the bug report.** The shrinker removes chunks of the command list while the
engines still differ, halving the chunk size until single commands have been tried, then
renumbers from seq 1. The result is 1-minimal: removing any one remaining command makes the
engines agree, and a test checks exactly that. While shrinking, snapshots are compared once at the
end, which is faster. That is sound because the runner stops at the first difference, so the list
being shrunk already ends in different states. `lob_diff --repro` writes the result as a journal.
The spec asks for a failing seed and its minimised commands to become a regression fixture, and
this is the file that would be checked in.

**The stream generator moved into the library.** `lob_diff` needs it, so it is now
`include/lob/stream_generator.hpp` instead of a test helper. A seed now names a reproducible
workload for the tool too. Changing the generator changes what every seed means, so that should
be treated as a format change.

**What the generator cannot write.** It also generates enum values outside their enumerators,
which only the in-memory API can carry. Writing the cross-engine restart test showed that
`lob_diff` would have crashed while printing a shrunk difference that contained one, because the
text codec refuses such values. There is now a display form (`?3`) for messages, and
`has_text_form()`. `lob_diff` prints every command and says plainly when a `--repro` file cannot
be written.

## Interview questions this phase answers

- *Can an order be partially executed before a capacity error?* No. A GTC order that could rest
  is checked for a free slot, and for a new price a free level, before its first fill. It is
  rejected even if it would have filled completely. A replace counts levels as if the old order
  were already gone. Typed tests check both engines, and planted off-by-one bugs in either
  preflight are caught.
- *Can a stale pool handle cancel a different order?* No. Cancels go through the ID index, whose
  entry is erased before the slot is released. A handle kept anyway no longer resolves once the
  slot's generation has moved on. Tests: `OrderPool.AStaleHandleNeverResolvesToTheSlotsNextOrder`,
  and `PooledBook.ACancelledOrdersIdCannotReachTheOrderReusingItsSlot` end to end.
- *Can a rejected ID be reused after restart?* No. Once a command's client ID passes the
  duplicate check, it is consumed and raises the participant's high-water mark, even if the
  command is then rejected for something else, such as a bad price. The mark is in the
  snapshot.
  `Restore.ConsumedClientIdsSurviveARestart` runs on both engines. The cross-engine restart test
  restores each engine's snapshots on the other.
- *How do you know the fast engine is correct?* Every engine test runs on it. A million generated
  commands are compared field by field, state included, after every command. Its snapshots
  restart on the reference engine and vice versa. Fuzzed command files are compared too. And 20
  of 21 planted bugs are caught, the last being provably harmless.
- *What does "zero allocations" mean, and how did you measure it?* No call to any global
  `operator new` while `apply()` runs, counted by replacing every form of it in a dedicated test
  binary. It is checked on 65,000 commands, with positive controls showing the counter works,
  including in an optimised build where the compiler may remove unused allocations.
- *Why not `std::unordered_map` with `reserve()`?* It still allocates a node per insert.
  Reserving buckets is not reserving entries.
- *Why not tombstones?* An order book inserts and erases constantly. Tombstones pile up and
  lengthen probes until a rehash, and a rehash allocates. Backward shift never needs one.
- *What is the memory cost?* About 24 MB at the default capacity of 100,000 orders, whether used or
  not. Per order slot: 56 bytes of slot, 112 of event buffer, 48 to 96 of index. The per-structure
  sizes are measured, not estimated.
- *What happens when the differential test finds a bug?* It reports the first command where the
  engines differ and what differs, shrinks the commands to a 1-minimal list, and writes it as a
  journal that `lob_recover` replays on either engine. That file becomes the regression fixture.
- *Did the tests catch anything real?* The allocation counter's self-test was vacuous in
  release builds until the optimiser was prevented from removing its allocations. `lob_diff`
  would have crashed instead of reporting a difference involving an unwritable command.
  clang-tidy questioned the `noexcept`. Measuring `sizeof` corrected the memory figures in a
  header comment. Mutation testing caught every behaviour-changing bug, and identified a check
  that is redundant (equivalent mutant).
