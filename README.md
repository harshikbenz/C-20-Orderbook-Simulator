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
| 2 | Invariants, bounded parsing, journal/snapshot, crash recovery | LOB-A4–A6 | next |
| 3 | Pooled engine, open-addressed index, allocation counter, differential runner + shrinker | LOB-A3–A6, A11 | |
| 3b | Tick-ladder engine, three-way differential tests | LOB-A3 | |
| 4 | Simulator: L3 feed + client book, latency, informed flow, market maker, risk, ledger | LOB-A7, A9, A10 | |
| 5 | Workload matrix, latency histograms, open-loop load, profiling, report, replay viewer | LOB-A8 | |

The full contract is [docs/semantics.md](docs/semantics.md); what is not done yet is in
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
commands_hash  0x481afe4eb75f0bd1
events_hash    0x604429af083dd9ea
state_hash     0x57df9149cfe63eb2
result         ok: every event matches fixtures/expected_events.csv
```

`--events FILE` (or `-` for stdout) writes the canonical events file; `--max-orders`,
`--max-levels` and `--max-participants` set capacity. Exit codes: 0 ok, 1 events differ from
`--expect` (the first difference is printed), 2 usage error, 3 input error, 4 output error,
5 internal error.

## Layout

```
include/lob/     types, commands, events, config, snapshot, book concept, codec, hash, rng,
                 validation, reference_book, replay
src/common/      canonical encoding + hashes, CSV codec, config and order validation
src/reference/   the reference matching engine
src/tools/       lob::replay, the library core of lob_replay
tools/           lob_replay command-line front end
tests/unit/      types, hash, RNG, config, codec
tests/golden/    golden fixtures are self-consistent (A1 data) and every engine reproduces them (A1)
tests/engine/    lifecycle edge cases (A2) and seeded random-stream property tests
tests/tools/     lob::replay results and failure paths
tests/support/   shared harness and the seeded stream generator (reused by Phase 3 diff tests)
fixtures/        golden command trace, expected events, pinned hashes
scripts/         bootstrap.sh, canonical_hash.py (independent check of the hash encoding)
docs/            semantics (the contract), limitations, per-phase design notes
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
