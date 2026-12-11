# Phase 3b — tick-ladder engine, three-way differential testing

**Built:** a third matching engine, `LadderBook`. It keeps one price level per tick of the
instrument's band, indexed by price, and finds the best price with a hierarchical bitmap per side.
To get there, the pooled engine was split into a shared preallocated core,
`pooled::Engine<Levels>`, and a *level store* it is instantiated with:

- `SortedLevels`: the pooled engine's sorted arrays, best price at the back, unchanged in behaviour;
- `TickLevels` with `TickBitmap`: the ladder.

`PooledBook` and `LadderBook` are now thin named subclasses of the two instantiations. Also new:

- the differential runner takes any number of candidates and steps them in lockstep with the
  reference engine, naming the one that differs;
- `lob_diff --engine all` (the new default) runs pooled and ladder together; `--engine ladder`
  runs the ladder alone;
- `--engine ladder` in `lob_replay` and `lob_recover`;
- the commands fuzz target compares all three engines.

Gates **LOB-A3** (now three-way) and **LOB-A11** (now on both preallocated engines) pass, and
**A4–A6** pass on all three engines. The design report is [docs/design.md](../design.md).

**Evidence:** 279 ctest cases pass in debug, ASan + UBSan, and release on macOS arm64 (Apple
clang), up from 216 in Phase 3. The 47 typed engine tests now also run on the ladder, and 16
cases are new. clang-format is clean on every file, and clang-tidy is clean on `src/` and `tools/`
with warnings as errors.

- **A3, three ways:** the same 100 seeds × 10,000 commands over three workloads as in Phase 3
  (1,000,000 commands, 1,871,927 events, 277,699 rejects, 367,902 trades, up to 729 resting
  orders). After *every* command, both the pooled and the ladder engine match the reference
  engine's `ApplyResult`, every field of every event, and the full snapshot, and all three pass
  their structural self-check. This takes 15 s in release on an M1. Debug and ASan run 12 seeds ×
  2,000. The pooled engine alone takes 9.7–10.0 s, against 7.6–8.0 s for the Phase 3 build timed
  back to back. `apply()` itself is unchanged: a scratch timing of `apply()` alone on the same
  million commands gives 0.113 s for both builds, with identical results. The difference is in the
  harness's snapshot and self-check walks (see the interface decision below).
- **A11:** zero `operator new` calls inside `apply()` over 65,000 commands on each preallocated
  engine, including 5,000 on a deep book restored from a snapshot. Building either engine makes
  the same number of allocations at capacity 10 and 1,000,000.
- **Level stores against models:** `TickBitmap` is checked against `std::set` (set, clear, test,
  nearest set bit below and above) at ten sizes around word and layer boundaries, up to 300,000
  positions in four layers, with queries that cross many empty words. Both level stores are
  checked against a `std::map` per side under 20,000 random adds and removes, including the
  order in which `best()` and `next_worse()` walk each side.
- **Cross-engine restart (A6):** each workload's run, written by any of the three engines, is
  recovered from each of its snapshots by every engine: 162 recoveries, all ending with the
  uninterrupted run's events and state hash.
- **Golden trace on every engine through the tool:** `lob_replay --engine X --expect` reproduces
  the golden events and both pinned hashes for all three engines, with the self-check on.
- **Band limit:** a band of 9,000,000 ticks is refused by the ladder with an input error naming
  the band, from `lob_replay`, `lob_recover` and `lob_diff`, while the other engines run the same
  file.
- **Mutation testing:** 17 bugs planted one at a time, each rebuilt and run against the full
  suite:
  - in the bitmap: a summary not set when a word fills, summaries never cleared, both searches
    climbing into their own word, the downward search taking the lowest bit instead of the
    highest, and an upward search mask one bit short;
  - in the ladder store: `find` ignoring the side, the best bid skipping the top tick, `remove`
    not decrementing the count, `add` keeping a reused tick's old fields, and `next_worse` for
    asks skipping a tick;
  - in the sorted store: `remove` always popping the best level;
  - in the shared core: an emptied level left in the book, `top()` reporting the best bid as the
    ask, an inverted post-only cross check, an existing level counted as new by the capacity
    preflight, and a snapshot that stops after the best level.

  All 17 are caught. The ladder mutants are caught by the three-way A3 run, the typed restart
  tests and the cross-engine recovery test, and the bitmap mutants also crash or hang the ladder
  (a hang counts as caught). One is caught only by a unit test: `add` keeping old fields is
  invisible through the engine, which removes a level only once it is completely empty, so the
  store test that reuses a dirty level is what finds it. One mutant first failed to compile
  (`find` ignoring the side left the parameter unused) and was rewritten to keep using it.

## Decisions and trade-offs

**One core, two level stores.** The pooled engine's order handling (slots, FIFO, ID index,
preflight, matching, events, restore) does not care how levels are found, so the ladder reuses it
and only replaces the store. The alternative, a second copy of the whole engine, would add about
700 lines that must stay identical, for no extra independence: the independent implementation is
the reference engine, and both candidates are compared with it. *Trade-off:* a bug in the shared
core appears in both candidates. A3 still catches it, as both disagreeing with the reference, and
the Phase 3 mutation tests of that core still apply.

**The interface is six calls, not an iterator.** `find`, `add`, `remove`, `best`, `next_worse`,
and the level record by ID. Matching only needs `best` and `remove`; resting needs `find` and
`add`. `next_worse` exists for snapshots and self-checks. For the sorted arrays it is a binary
search, so a pooled snapshot became O(L log L) where it was O(L), and the self-check now walks
the levels twice (the store's own `check()`, then the engine's walk). That is off the matching
path: `apply()` times the same as before. But A3, which snapshots and checks every engine after
every command, got about 2 s slower for the pooled engine. A visitor would avoid it at the cost
of a wider interface; it is not worth it for a test-time cost.

**A level record per tick, shared by both sides.** Bids and asks never occupy the same price at
the same time, because the book is uncrossed after every command and a taker consumes what it
crosses before it rests. So one 24-byte record per tick serves both sides, with the side stored
in the record, rather than two arrays. The store's self-check verifies that each tick's side
matches exactly one bitmap.

**A hierarchical bitmap, not a scan.** A flat bitmap finds the next level in O(T/64) words, which
is slow on a sparse book in a wide band. With summary layers (one bit per word below, set while
that word is non-empty) the search is at most one word per layer up and one per layer down: eight
word reads for the largest band allowed. `set` and `clear` stop climbing as soon as a word's
emptiness does not change, so the usual update is one word.

**A hard band limit instead of a fallback.** 2^22 ticks is about 100 MB of records. A wider band
is refused at construction with `std::invalid_argument`, and the tools turn that into an input
error that names the band. A sparse or recentring ladder would remove the limit but add a second
code path that the generated workloads would rarely exercise. Real instruments with a wide band
and a coarse tick fit easily; the limit and the memory cost are listed in
[limitations.md](../limitations.md).

**Capacity semantics did not change.** The ladder could hold a level at every tick, but
`max_price_levels` is still enforced by the shared preflight. Otherwise the ladder would accept
orders the other engines reject, and the contract would depend on the engine.

**Lockstep rather than pairwise runs.** The runner now holds the reference engine and a tuple of
candidates, applies each command to the reference once and then to each candidate, and compares
each with the reference. One generated stream drives all of them, so a three-way A3 costs one
reference run, not two. A difference names its engine (`Divergence::engine`), the shrinker keeps
any list on which some candidate still differs, and `lob_diff --repro` suggests replaying the
repro on the engine that differed. A test plants a bug in one of two or three candidates, at each
position in the list, and checks that it is named and found at the same command as when it runs
alone.

**Engine names live on the engines.** Each engine has a `kName` (`reference`, `pooled`, `ladder`),
used in reports, in place of a name passed alongside the type. The broken engines in the tests
call themselves `buggy`.

**The fuzz target runs the ladder on narrow bands only.** Building a ladder for a fuzzed header
with a band of millions of ticks would allocate and zero tens of megabytes per input. The target
includes the ladder when the band is at most 65,536 ticks, which covers the golden band and the
seed corpus, and compares the pooled engine alone otherwise.

## Interview questions this phase answers

- *Why would you use a price-indexed ladder, and what does it cost?* Every level operation is an
  array access, and the best price is a few word reads away however deep or sparse the book is.
  The cost is memory proportional to the price band rather than to the book: 24 bytes per tick,
  24 MB for a million-tick band, and a hard limit on how wide a band can be.
- *How do you find the best price without scanning?* A bitmap per side with summary layers above
  it, one bit per non-empty word. Look in the current word; if it is empty, go up a layer and look
  beside it; then come back down taking the extreme bit at each layer.
- *If two engines share code, what is the differential test worth?* Comparing them with each
  other only tests what differs, the level stores. Comparing each with the independently written
  reference engine tests everything, the shared core included.
- *What happens when a configuration does not fit an engine?* The engine refuses it at
  construction, before any command, and the tools report an input error that says why. It never
  silently falls back or truncates the band.
- *How do you know the ladder is correct?* The same evidence as the pooled engine: every typed
  test, a million commands compared after every command, restarts across all engines, fuzzing,
  model-based tests of the bitmap and the store, and planted bugs that the tests must catch.
