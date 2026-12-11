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
  leave the book unspecified. The pooled engine preallocates and cannot fail this way.

## Pooled engine and differential testing (Phase 3)

- **Memory follows the configured capacity, not the book.** Everything is allocated when the book
  is built: about 24 MB at the default capacity (100,000 orders), even for an empty book. Half of
  that is the event buffer, sized for one order sweeping the whole book. The formula is in
  [design.md](design.md#memory).
- **Deep level changes cost a shift.** Levels are a sorted array per side with the best price at
  the end. Adding or removing a level `d` positions behind the best moves `d` entries, so it is
  O(d), not O(log L). No benchmark yet shows whether that matters (Phase 5).
- **The ID hash is not keyed.** It is fixed and public, so a participant could pick client IDs
  that collide and lengthen probe runs, slowing lookups near them. Correctness is unaffected and
  the table cannot overflow (it is sized for the capacity), but the slowdown is not bounded. A
  keyed hash with a per-book secret would fix it without affecting determinism, since the index
  order is never observable.
- **Handle generations are 32 bits.** A stale handle could match again after its slot was reused
  2^32 times. The engine itself never keeps a handle past its order's release; the generation
  only makes such a mistake detectable.
- **No speed claim.** The pooled engine is built for bounded memory and no allocation in
  `apply()`. Whether it is faster than the reference engine is not measured until Phase 5.
- **What the allocation test covers.** It replaces the global `operator new` and `delete` (every
  form), so it runs in its own test executable, and counts only inside `apply()`: building a book,
  `snapshot()` and `check_invariants()` allocate by design. Memory obtained by calling `malloc`
  directly would not be counted; the engine has no such call.
- **The engines share their field validation.** All of them call the same functions in
  `lob/validation.hpp`, so the differential test cannot catch a bug there. The golden trace and
  the lifecycle tests, written by hand from the contract, cover those checks instead. Matching,
  resting, cancelling, replacing, capacity and restore are written twice: once in the reference
  engine, and once in the core the pooled and ladder engines share.
- **Differential coverage is as good as the generator.** The streams come from a seeded
  generator with three workloads (tight capacity, default capacity, deep book) and a fixed mix
  of order types, cancels, reduces, replaces and malformed commands. Behaviour that the generator
  rarely produces is compared rarely. The fuzz target adds arbitrary parsed command files.
- **Smaller A3 runs outside release.** `ctest` in the `debug` and `asan` presets runs 12 seeds ×
  2,000 commands to stay fast. The full gate (100 seeds × 10,000) runs in the `release` preset,
  locally and in both release CI jobs.
- **Some repros cannot be written.** The generator also produces enum values outside their
  enumerators, which only the in-memory API can carry and no file format can hold. If a shrunk
  difference contains one, `lob_diff` prints the commands (showing the value as `?3`) and says the
  `--repro` file was not written.
- **The shrinker compares state once.** While shrinking, events are compared after every command
  but snapshots only at the end. Every list it keeps really differs. It could miss a smaller list
  whose state differs midway and agrees again by the end; the list it returns is 1-minimal for
  the end-state check.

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

## Ladder engine and three-way testing (Phase 3b)

- **Memory follows the price band, not the book.** The ladder keeps a 24-byte level record for
  every tick between `min_price` and `max_price`, occupied or not: 24 MB for the default band of
  1,000,000 ticks, on top of the ~23 MB the pooled and ladder engines share. A sparse book on a
  wide band pays for every empty tick.
- **The band is limited to 2^22 ticks** (4,194,304, about 100 MB of records). A wider band is
  refused when the engine is built; `lob_replay`, `lob_recover` and `lob_diff` report it as an
  input error naming the band. The reference and pooled engines have no such limit. There is no
  sparse or paged fallback, and no recentring of a ladder around the current price.
- **Building a ladder zeroes the whole band.** That is a one-time cost when the book is built or
  restored, proportional to the band. The shrinker in `lob_diff` builds engines thousands of times
  and pays it each time.
- **The ladder's self-check is O(ticks).** `check_invariants()` compares every tick record with
  both bitmaps. That is cheap for the narrow bands of the tests and generated workloads, and slow
  with `--check-invariants` on a wide band.
- **The pooled and ladder engines share their matching code.** They are one class template over
  two level stores, so comparing them with each other only tests the stores. Their independence
  comes from the reference engine: both are compared with it, so a bug in the shared core would
  show up as both disagreeing with the reference at once.
- **Snapshots of the pooled engine are now O(L log L) in levels.** Walking a side goes through the
  store's `next_worse()`, a binary search in the sorted array, where it used to be a plain loop.
  Snapshots and self-checks are not on the matching path, and `apply()` times the same as in
  Phase 3. The A3 run, which snapshots and checks after every command, takes about 10 s for the
  pooled engine where it took 8 s.
- **The fuzz target runs the ladder only on narrow bands.** It joins the comparison when the input's
  band is at most 65,536 ticks, to keep each fuzz input fast; on wider bands only the pooled engine
  is compared with the reference.
- **No speed claim.** Whether the ladder's O(1) level operations beat the sorted arrays' short
  shifts on realistic books is measured in Phase 5, not assumed here.

## Simulator (Phase 4)

- **A model, not a market.** One instrument, one venue, one thread. The background flow is random
  (not fitted to any data), and the informed traders read the hidden fair value directly. The
  P&L, markouts and fill counts show that the mechanics work (delays, races, adverse selection);
  they say nothing about how a real strategy would do.
- **The exchange has no processing time and no capacity limit.** A command is applied the instant
  it arrives, and all its events carry that time; there is no queueing delay at the venue, no
  throttling of a session, and no outage.
- **Delays are a fixed value plus uniform jitter.** No heavy tails, no time-of-day effects, no
  correlation between participants. Channels never lose or corrupt a message, so the client book
  never needs gap recovery: it treats a gap as an error, and none occurs.
- **The market maker is deliberately simple.** One order per side, a linear inventory skew, a
  throttle, and no hedging, no alpha, no adaptive spread. Its parameters are chosen so the demo
  shows each mechanism, not to make money.
- **The risk gateway is conservative.** It reserves each order's full open quantity until a report
  closes it, and a replace reserves the old and the new order together. Near the position limit
  it refuses quotes that would in fact have fit. It checks one strategy; the other participants
  have no gateway.
- **The emergency stop is the strategy's own.** It stops that strategy's gateway and cancels its
  orders. The rest of the market keeps trading, and there is no venue-side kill switch.
- **Fees are flat** (per fill and per lot): no maker rebates, no tiers, and no difference between
  maker and taker.
- **Settings are shared by role.** Every background trader uses one configuration, every informed
  trader another; the JSON subset has no arrays, so there are no per-participant settings.
  Probabilities are in per mille because floats are refused.
- **Equity is a mark unless the run flattens.** With `mark_to_market` the final inventory is
  valued at the last mid the strategy observed (labelled stale if its book lacked a side). With
  `flatten`, market orders close it, which can leave a residual if the book runs out.
- **Markouts count only fills whose horizon ended inside the run,** so the 100 ms column leaves out
  the last 100 ms of fills. They are measured against the exchange's true mid and the hidden fair
  value, not the strategy's delayed view.
- **Only the smoke run's hash is pinned.** `configs/smoke.json` (100 ms) is checked on all three
  engines and on macOS and Linux CI. The 1-second demo's hash is printed but not pinned.
- **The live checks cost about 6×.** The demo takes 0.40 s with the per-command feed-book
  comparison, the engines' self-checks and the exposure check, and 0.07 s without (release, M1).
  The simulator itself allocates (feed batches, event vectors, maps); only the engines' `apply()`
  is allocation-free.
- **`source_revision` is read when CMake configures.** A build after new commits that does not
  re-run the configure step prints the older revision.

## Fuzzing

- **Coverage-guided fuzzing runs only in Linux CI**, for 60 seconds per target per push: a smoke
  budget, not a long campaign. Apple clang ships no libFuzzer, so locally and in the other CI jobs
  the targets link a deterministic mutation driver (`fuzz/standalone_main.cpp`, 20,000 inputs per
  `ctest` run, under ASan + UBSan in the `asan` preset) that has no coverage feedback.
- **The commands target is also a differential test.** Each parsed command goes to the reference
  engine and the candidates (pooled, and ladder on bands of at most 65,536 ticks), which must agree
  on results, events and snapshots. It uses a small capacity (16 orders, 8
  levels) so capacity rejects are reachable, which means it rarely builds a deep book.
- **The simulator's configuration reader is fuzzed for robustness and round trips only.** The
  `sim_config` target checks that no input crashes or hangs the reader and that every accepted
  configuration survives `to_json` and back. It does not run the simulations those
  configurations describe.

## Not built yet (as of Phase 4)

- No benchmarks, latency histograms, open-loop load, profiling, report, or replay viewer
  (Phase 5).

## Known environment gaps

- GCC is not installed on the development Mac, so GCC-only warnings surface only in CI (Linux,
  GCC 13). The first CI run caught two that clang does not report (`-Wshadow` on a member of a
  template base class, `-Wdangling-else` around GoogleTest macros); both are fixed.
- LeakSanitizer is unavailable with Apple clang on arm64, so leak checks only run in Linux CI.
