# Limitations

What this project does not do, either by design or because the phase that adds it has not been
built yet. Nothing here should be described as a finished feature.

## By design (out of scope)

- No live trading, no exchange connectivity, and no FIX/ITCH/OUCH protocol compliance.
- One instrument, one venue, one currency, one matching thread. No auctions; no hidden, iceberg,
  pegged or fill-or-kill orders; no options.
- No distributed or lock-free concurrent mutation of the book.
- No hardware timestamping or kernel bypass, and no claim of colocated, production-grade latency.
  Benchmark numbers describe one stated machine.
- The simulator's market is synthetic. It does not reconstruct any real order book, and replaying
  public trade prints could not infer queue position anyway.

## Reference engine (Phase 1)

- **Built for clarity, not speed.** It uses `std::map`, `std::list` and `std::unordered_map`, so
  it allocates on every resting order and chases pointers. It is the oracle for the faster engines,
  not a benchmark contender, and no performance number for it is published.
- **Not allocation-failure-safe.** Logical capacity (`max_live_orders`, `max_price_levels`) is
  enforced exactly, before any trade. A physical `std::bad_alloc` in the middle of a command would
  leave the book unspecified. The pooled engine (Phase 3) preallocates and cannot fail this way.
- **Only one engine to compare against.** Until Phase 3 the reference engine is checked against
  the hand-written golden trace, hand-written edge cases and generic properties (invariants,
  quantity conservation, price rules, self-trade prevention), not against an independent
  implementation. `lob_replay --engine` accepts only `reference`.

## Journal, snapshots and recovery (Phase 2)

- **Crash-safe, not power-loss-safe.** Every journal record is flushed to the operating system
  before its command is applied, and snapshots are replaced by an atomic rename, so a killed
  process loses at most the record it was writing. Nothing calls `fsync`, so after a power loss
  or kernel crash the last records, or a renamed snapshot, may not be on disk.
- **Checksums catch accidents, not attackers.** FNV-1a-64 detects corrupted, truncated, reordered
  or spliced records, but anyone who edits a file can recompute it. There is no MAC or signature.
- **A damaged last record looks like a torn write.** Recovery cannot tell an interrupted append
  from corruption of a complete final record, so by default it drops that one record and reports
  it (line, byte offset, length, reason). `lob_recover --strict` refuses instead.
- **A one-record journal with a damaged header** is a special case of the above. Header damage
  that still parses changes the checksum chain, so the first record fails its checksum. With two
  or more records that is an error; with exactly one, the record is dropped as a torn tail and the
  run recovers to an empty book, reported as a discarded record rather than a bad header.
- **Recovery reads; it does not repair.** `lob_recover` rebuilds the state and reports the
  discarded tail, but does not truncate the journal or resume appending to it.
  `JournalReader::valid_bytes()` gives the length a resuming writer would truncate to.
- **No rotation or compaction.** A snapshot does not shorten the journal; recovery reads and
  verifies the records before the snapshot, then skips them.
- **Text only.** No binary codec. The spec makes one optional and lists it first under scope
  reduction; the text formats are canonical, checksummed and bounded.
- **Command files are checked against the default capacity.** A command file has no `#capacity`
  line, so its instrument is validated with the default capacity when it is read, before
  `lob_replay --max-*` applies. An instrument valid only with a smaller capacity is refused.

## Fuzzing

- **Coverage-guided fuzzing runs only in Linux CI**, for 60 seconds per target per push: a smoke
  budget, not a long campaign. Apple clang ships no libFuzzer, so locally and in the other CI jobs
  the targets link a deterministic mutation driver (`fuzz/standalone_main.cpp`, 20,000 inputs per
  `ctest` run, under ASan + UBSan in the `asan` preset) that has no coverage feedback.

## Not built yet (as of Phase 2)

- No pooled or ladder engine, differential runner, or allocation counting (Phases 3 and 3b).
- No simulator, market-data feed, strategy, risk checks, or ledger (Phase 4).
- No benchmarks, profiling, or report (Phase 5).

## Known environment gaps

- GCC is not installed on the development Mac, so GCC-only warnings surface only in CI (Linux,
  GCC 13). The first CI run caught two that clang does not report (`-Wshadow` on a member of a
  template base class, `-Wdangling-else` around GoogleTest macros); both are fixed.
- LeakSanitizer is unavailable with Apple clang on arm64, so leak checks only run in Linux CI.
