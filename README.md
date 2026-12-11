# orderbook-lab

A deterministic C++20 limit order book and discrete-event trading simulator. Correctness comes
first; performance claims come only with published methodology.

- **Three matching engines with identical behaviour:** a readable reference engine (the test
  oracle), a pooled engine (preallocated slots, intrusive FIFO, no hot-path allocation), and a tick
  ladder (price-indexed levels plus a bitmap to find the best price).
- **Deterministic everything:** command and event journals, snapshots, and canonical state hashes
  that are identical on macOS and Linux.
- **A simulator with realistic frictions:** delayed market data and order arrival, a hidden fair
  value with informed traders (so the market maker can actually lose), pre-trade risk reservations,
  and a P&L ledger with markouts.

Public or synthetic data only. Benchmarks are machine-specific and always state the hardware.

## Status

| Phase | Scope | Gates | State |
|---|---|---|---|
| 0 | Semantics, data contracts, codecs, hashing, RNG, golden fixtures, build/CI | — | **done** |
| 1 | Reference engine: full order lifecycle, post-only, price band; `lob_replay` | LOB-A1, A2 | **done** |
| 2 | Invariants, bounded parsing, journal/snapshot, crash recovery, parser fuzzing; `lob_recover` | LOB-A4–A6 | **done** |
| 3 | Pooled engine, open-addressed index, allocation counter, differential runner + shrinker; `lob_diff` | LOB-A3–A6, A11 | **done** |
| 3b | Tick-ladder engine (shared preallocated core, per-tick levels + bitmaps), three-way differential tests | LOB-A3, A11 | **done** |
| 4 | Simulator: L3 feed + client book, latency, informed flow, market maker, risk, ledger | LOB-A7, A9, A10 | next |
| 5 | Workload matrix, latency histograms, open-loop load, profiling, report, replay viewer | LOB-A8 | |

The full contract is [docs/semantics.md](docs/semantics.md); how the engines are built, and why,
is in [docs/design.md](docs/design.md); what is not done yet is in
[docs/limitations.md](docs/limitations.md).

## Build and test

Prerequisites: a C++20 compiler (Apple clang 16+, GCC 13+, or Clang 18+) and Python 3.10+.
CMake, Ninja, clang-format and clang-tidy are pinned in `requirements-dev.txt` and installed into a
local virtualenv; no Homebrew or system packages needed.

```bash
scripts/bootstrap.sh              # once: creates .venv with the pinned tools
source .venv/bin/activate

cmake --preset debug && cmake --build --preset debug && ctest --preset debug
cmake --preset asan && cmake --build --preset asan && ctest --preset asan        # ASan + UBSan
cmake --preset release && cmake --build --preset release && ctest --preset release
```

`debug`, `asan` and `release` build into `build/<preset>/`. Never benchmark the `asan` build.

The parser fuzz targets run in every preset as `ctest` smoke tests (a deterministic mutation
driver, 20,000 inputs each). Coverage-guided fuzzing needs a clang with libFuzzer, which Apple
clang lacks; CI runs it on Linux for 60 seconds per target:

```bash
cmake --preset fuzz && cmake --build --preset fuzz          # Linux clang 18+
build/fuzz/fuzz/fuzz_codec fuzz/corpus/codec -dict=fuzz/lob.dict -max_len=8192 -max_total_time=60
```

## Replay a command file

```bash
build/release/lob_replay fixtures/golden.csv --expect fixtures/expected_events.csv
```

```
engine         reference
commands       7
events         16
rejects        0
trades         4
last_seq       7
commands_hash  0x481afe4eb75f0bd1
events_hash    0x604429af083dd9ea
state_hash     0x57df9149cfe63eb2
result         ok: every event matches fixtures/expected_events.csv
```

`--engine pooled` or `--engine ladder` runs the same file on that engine, with the same events
and hashes. The ladder refuses a price band wider than 2^22 ticks, as an input error.
`--events FILE` (or `-` for stdout) writes the canonical events file; `--max-orders`,
`--max-levels` and `--max-participants` set capacity; `--check-invariants` runs the engine's full
self-check after every command. Exit codes: 0 ok, 1 events differ from `--expect` (the first
difference is printed), 2 usage error, 3 input error (the message names the file, line and byte),
4 output error, 5 invariant violated, 6 internal error.

## Journal, snapshots and crash recovery

`lob_replay` can write a checksummed journal (each command flushed *before* it is applied) and
atomic snapshots. `lob_recover` rebuilds the engine from any snapshot plus the journal records
after it, and must reach the same state hash as the uninterrupted run:

```bash
mkdir -p build/run/snapshots
build/release/lob_replay fixtures/golden.csv --journal build/run/journal.csv \
    --snapshot-dir build/run/snapshots --snapshot-every 3          # writes snapshots 3, 6 and 7
build/release/lob_recover build/run/journal.csv --snapshot build/run/snapshots/snapshot-000000000003.csv \
    --expect fixtures/expected_events.csv
```

```
engine         reference
snapshot       seq 3 (build/run/snapshots/snapshot-000000000003.csv)
skipped        3 journal records already in the snapshot
commands       4
events         9
rejects        0
trades         2
last_seq       7
commands_hash  0x9ff2e8ef2ef70ab5
events_hash    0x09e3b850f5657dd9
state_hash     0x57df9149cfe63eb2
result         ok: every event matches fixtures/expected_events.csv
```

If the process died in the middle of an append, the torn final record is dropped and reported
(`discarded      31 bytes at byte 638 (line 12): truncated record: ...`), and everything before it
is recovered; `--strict` refuses instead. Damage anywhere else (a bad checksum with more records
after it, a sequence gap, a snapshot that does not fit the journal) is an error naming the file,
line and byte offset. The formats and rules are in
[docs/semantics.md section 14](docs/semantics.md#14-journals-snapshots-and-recovery).

## Compare the engines

`lob_diff` feeds the same commands to the reference engine and the candidate engines in
lockstep. After every command each candidate's result, every event field and full snapshot must
be identical to the reference's, and every engine must pass its own self-check. With no arguments
it runs gate A3 on the pooled and ladder engines together: 100 seeded streams of 10,000 commands,
cycling through three workloads (a tight capacity, the default capacity, a deep book).
`--engine pooled` or `--engine ladder` checks one of them alone.

```bash
build/release/lob_diff
```

```
engines        reference vs pooled, ladder
workloads      tight, roomy, deep (seed s uses (s-1) mod 3)
seeds          1..100 x 10000 commands
commands       1000000
events         1871927
rejects        277699
trades         367902
peak_orders    729
result         identical: results, events and snapshots matched after every command
```

This takes about 15 s in release on an M1. On a difference it prints the first one and the
engine it is in, shrinks the commands to a 1-minimal list that still
differs (removing any one command makes the engines agree), and prints that list; `--repro FILE`
also writes it as a journal for `lob_recover`. `--journal FILE` compares the engines on a recorded
journal instead. `--seeds`, `--first-seed`, `--commands` and `--workload` select the streams.
Exit codes: 0 identical, 1 different, 2 usage error, 3 input error, 4 output error.

## Layout

```
include/lob/     types, commands, events, config, snapshot, book concept, codec, journal,
                 snapshot_io, hash, rng, validation, reference_book, pooled_book,
                 ladder_book, replay, stream_generator (seeded workloads), differential
                 (lockstep runner + shrinker)
include/lob/pooled/  the preallocated core shared by the pooled and ladder engines (engine template,
                 order pool, open-addressed ID index) and its two level stores: sorted arrays,
                 and per-tick levels with a hierarchical bitmap
src/common/      canonical encoding + hashes, bounded text I/O, CSV codec, journal, snapshot
                 validation and files, config and order validation
src/reference/   the reference matching engine (empty or restored from a snapshot)
src/pooled/      the shared matching core, instantiated for both level stores
src/tools/       lob::replay, lob::recover and the differential reports, the library cores of the tools
tools/           lob_replay, lob_recover and lob_diff command-line front ends
tests/unit/      types, hash, RNG, config, codec, journal, snapshot files and validation, pool,
                 index, bitmap and level stores
tests/golden/    golden fixtures are self-consistent (A1 data) and every engine reproduces them (A1)
tests/engine/    lifecycle edges (A2), random-stream properties, extreme values (A4), restart (A6);
                 typed, so every test runs on every engine
tests/differential/  the runner and shrinker, checked against deliberately broken engines (A3)
tests/alloc/     zero allocations inside apply() (A11); its own executable, with operator new replaced
tests/tools/     lob::replay and lob::recover results and failure paths, cross-engine restarts
fuzz/            parser fuzz targets (A5; the commands target also compares the engines),
                 standalone driver, seed corpus, dictionary
tests/support/   shared harness (the list of engines) and the allocation counter
fixtures/        golden command trace, expected events, pinned hashes
scripts/         bootstrap.sh, canonical_hash.py (independent check of the hash encoding)
docs/            semantics (the contract), design (the three engines), limitations,
                 per-phase notes
```

GoogleTest is fetched at configure time, pinned by SHA-256.

## Acceptance gates

LOB-A1–A8 come from the original specification; A9–A11 were added.

| Gate | Pass condition |
|---|---|
| A1 Golden trace | Exact events, FIFO order, depth and hash after every golden command |
| A2 Lifecycle edges | Unknown/foreign cancels, duplicate IDs, bad reduces, failed replaces, IOC remainders, self-trade |
| A3 Differential | ≥100 seeds × 10,000 commands; all engines produce identical events and snapshots after every command |
| A4 Invariants | Book invariants always hold; extreme arithmetic rejected; capacity failure leaves liquidity unchanged |
| A5 Memory safety | Full suite clean under ASan + UBSan; parser fuzzing without crash |
| A6 Restart | Snapshot + remaining journal reproduces the uninterrupted run's hash and events |
| A7 Causality | Strategy never sees undelivered events; cancel/fill races keep reservations and ledger correct |
| A8 Evidence | Engines measured on identical workloads; raw results and limitations published |
| A9 Feed | Book rebuilt from the L3 market-data feed equals the engine's book after every command |
| A10 Portability | Same seed → identical workload, event and state hashes on macOS and Linux |
| A11 Allocation | Zero heap allocations inside `apply()` for the pooled and ladder engines |
