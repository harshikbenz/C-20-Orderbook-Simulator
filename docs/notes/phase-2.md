# Phase 2 — safety, journal, snapshots and recovery

**Built:** bounded parsing for every text format; hard capacity limits; a checksummed,
write-ahead command journal; a validated snapshot file sealed by its state hash; engine restore
from a snapshot (now part of the `OrderBook` concept); `lob::recover` and the `lob_recover` tool,
which rebuild a run from any snapshot plus the journal and survive a torn final record; and two
parser fuzz targets. Gates **LOB-A4** (invariants and extreme values), **LOB-A5** (sanitizers and
fuzzing) and **LOB-A6** (restart determinism) pass on the reference engine. The formats and rules
are in `docs/semantics.md` section 14.

**Evidence:** 146 ctest cases pass under debug, ASan + UBSan, and release on macOS arm64 (Apple
clang): the 104 from Phase 1 plus 40 new GoogleTest cases and the two fuzz smoke tests.
clang-format is clean on every file, and clang-tidy is clean on `src/` and `tools/` with warnings
as errors. A new CI job runs each fuzz target under libFuzzer + ASan + UBSan for 60 seconds.

- **A6 restart:** the golden trace restarted from a snapshot after *every* command; 12 seeds ×
  3,000 random commands restarted at 9 points each (including 0, 1 and the last command); a
  4,000-command deep book restarted at 3 points; and a run restarted every 250 commands in a
  chain. Each restart goes through the snapshot *file* (write, read, restore), and the restarted
  run's events, hashes and every later snapshot must equal those of one uninterrupted run. The
  tool tests recover the journaled golden run from each of its 7 snapshots and from the journal
  alone.
- **Torn and damaged journals:** the golden journal truncated at every byte offset, and every
  byte of every record replaced by each of `7`, `x`, `,`, `\n` and `\0`. Each case must be either
  recovered up to the last complete record with the damage reported, or refused with the right
  line and byte offset, exactly as the rule in section 14 predicts for that byte.
- **Snapshot files:** every truncation and every single-byte change of a snapshot is detected;
  a well-formed file describing an impossible state (crossed book, duplicate IDs, a client ID
  above its mark, ...) is refused with the reason, one case per rule.
- **A4 extremes:** every numeric field at its type's limits is rejected without changing
  liquidity; the largest client ID works exactly once; timestamps at the limits are carried
  unchanged; level totals at the `INT64_MAX` edge do not overflow; configurations that could
  overflow never reach an engine.
- **A5:** both fuzz targets check properties, not just "no crash": a parsed row writes back to the
  same text, the book's invariants hold after every command, a reject leaves liquidity unchanged,
  a discarded journal tail is exactly the end of the input and the rest re-reads strictly, and a
  restored snapshot cancels down to an empty book. Locally each runs 20,000 mutated inputs per
  `ctest` under ASan + UBSan (3 s and 7 s).
- **Mutation testing:** 16 bugs planted one at a time in the new code (journal checksum not
  verified, sequence gaps allowed, mid-file damage or merged records discarded as "torn", crossed
  or duplicated snapshot state accepted, marks or level totals or `last_event_seq` not restored,
  restored FIFO reversed, snapshot checksum ignored, data after the trailer allowed, unbounded
  line reads, journaling after applying, expected events not skipped on recovery). The first
  run exposed two gaps, both now fixed: journaling *after* applying passed every test, and an
  unbounded reader made the endless-input test hang rather than fail. All 16 are now caught.

## Decisions and trade-offs

**Write-ahead, and tested as such.** Each command is appended and flushed before the engine sees
it, so every state the engine ever reached is reproducible from the journal. The first write-ahead
test only checked that nothing was counted when the journal failed. Mutation testing showed that
applying first and journaling second still passed it. The test that replaced it fails the
"disk" in the middle of record 4 and requires the book to be exactly the state after command 3.

**A checksum chain rather than independent per-record checksums.** Each record's checksum covers
the previous checksum, and the chain starts from the header. Independent checksums would accept a
record copied from another journal, two records swapped, or a record silently dropped; the chain
rejects all three, and binds every record to its configuration.
*Trade-off:* after one bad record nothing later can be verified. Recovery stops at the first
defect anyway, so nothing is lost.

**"Torn" has a narrow definition.** An interrupted append damages only the record being written,
so recovery may drop only the *last* line, and only if it has at most one record's columns. The
column rule came from the corruption test. A damaged newline merges the last two records into one
line; a rule that dropped any bad last line would silently lose the earlier, completely written
(and possibly acknowledged) record. Everything else is an error with a position. A sequence gap is
never "torn", because each record in a gap has a valid checksum.

**Snapshots are validated, then restored.** `validate(snapshot, config)` checks every rule an
engine relies on (ordering, uniqueness, ranges, marks, capacity, an uncrossed book) before any
engine sees the state. An engine therefore never holds a state it could not have reached, and
the faster engines in Phase 3 can trust their input instead of re-checking it. Restoring is a
constructor, and the `OrderBook` concept requires it, so every future engine gets the restart
tests for free.

**The snapshot holds only what determines the future.** Counters, client-ID marks, and levels
in FIFO order, with no event history. Recovery compares expected events only after the snapshot's
`last_event_seq`. Marks are included because without them a client ID consumed before a crash
would be accepted again after it; a test checks exactly that.

**Bounded by construction.** The line reader pulls bytes one at a time from the `streambuf` and
stops at 4,096 bytes plus the line ending, so no input, however long or binary, makes it buffer
more. Capacity read from a file header is capped (2^24 orders and levels, 2^16 participants), so a
header cannot make a reader allocate without limit. A test feeds an endless line and counts the
bytes consumed.

**Errors name a byte offset, and quote input safely.** Every format error says
`line N (byte B): ...`, so a 10 GB journal can be inspected with `dd` or `tail -c`. Messages
that echo input escape non-printable bytes and cut long values. The corruption test found the
reason: a raw NUL byte copied into a message cut `what()` short, hiding the rest of it.

**Atomic snapshot files, but no `fsync`.** A snapshot is written to `.tmp` and renamed, so a
reader never sees half of one. Durability against power loss would need `fsync` on the file
and its directory. That is out of scope here and stated in `docs/limitations.md`.

**libFuzzer in CI, a deterministic driver everywhere else.** Apple clang ships no libFuzzer, so
the same targets also link a small seeded mutation driver and run as `ctest` cases in every
preset, under the sanitizers in `asan`. The CI job adds coverage guidance for a bounded 60
seconds per push. The driver is not coverage-guided, so it is a regression net, not a search.

## Interview questions this phase answers

- *How do you know recovery reproduces the original run, not just a plausible state?* The restart
  tests compare events, hashes and every later snapshot with an uninterrupted run, at many restart
  points including 0 and the last command, through the real file format.
- *What happens if the process dies halfway through writing a journal record?* The partial line is
  the only damage. Recovery drops it, reports its line, offset and length, and recovers every
  complete record; `--strict` refuses instead. Truncation at every byte offset is tested.
- *Why not just skip any corrupt record?* Because corruption of a completely written record is
  data loss, not a torn write. Only the last line, with at most one record's columns, can be the
  result of an interrupted append.
- *Why write the journal before applying the command?* So the engine can never be in a state the
  journal cannot reproduce. If the journal write fails, the command is not applied, and a test
  checks the exact state that results.
- *Is FNV-1a a good checksum?* For accidental damage, yes: it is fast and specified, and the chain
  catches reordering and splicing. It is not a MAC. Anyone who can edit the file can recompute it.
- *How do you stop a malicious file from exhausting memory?* Lines are capped while reading, before
  they are buffered, and capacities in headers have hard limits. Fuzzing under ASan + UBSan checks
  that no input crashes or hits undefined behaviour.
- *Did the tests actually find anything?* Yes. Mutation testing found that journaling after
  applying passed every test, and a hang instead of a failure. The corruption test found that a
  merged-record line must not be dropped, and that a NUL byte could truncate an error message.
  Each led to a fix and a test.
