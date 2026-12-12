# What slows down the order book?

The ladder processed the most commands per second in all 12 cases on this Apple M1.
The pooled engine beat the reference in 11. Its exception shows why depth alone
is a poor way to predict the cost of cancellation.

![Core rates, service latency and setup allocation](matrix.svg)

[Full measurements with ranges](matrix.md) · [Raw trials and histograms](raw.json) ·
[Replay timings and shift counts](profile.json)

## Why the middle depth was slower

Each cancellation removes one order. When it takes the last order at a price,
the pooled engine also removes that level from a sorted array. Every better
price moves by one slot. Inserting a new level moves those entries again.
The ladder indexes the tick directly. Both use the same matching code.

| Starting orders | Level inserts + deletes | Entries moved | Reference M/s | Pooled M/s | Ladder M/s |
|---:|---:|---:|---:|---:|---:|
| 100 | 988,075 | 48,679,313 | 9.75 | 10.33 | 22.09 |
| 10,000 | 296,053 | 853,961,211 | 5.96 | 3.56 | 21.61 |
| 100,000 | 0 | 0 | 4.07 | 9.68 | 14.11 |

At 100 orders, levels change frequently but the arrays are short. At 10,000,
the 16-byte entries imply about 13.7 GB of logical shifts in a million commands.
At 100,000, every occupied price survived every cancel in this run. This is
an operation profile reconstructed from the exported trace using the exact
ordering in SortedLevels. It measures algorithmic work, not DRAM traffic or
CPU time per function. It supports a specific explanation for the pooled
slowdown without attributing the entire difference to a single instruction.

The ladder also has a cost. With only 100 orders it requested 274,392 bytes
during setup against 38,280 for pooled. Widening the 10,000-tick band would
make that trade-off more important.

## Service time, overload and replay

For pooled cancellation at 10,000 orders, service p99 was 1.375 microseconds.
At four million scheduled commands per second, response p99 was **58.89 ms**.
Work queued faster than the engine could drain it. At depth 100, ladder
sweep and burst service p99s were both near 1.2 microseconds, yet response p99
rose from 1.75 to 10.96 microseconds when arrivals were grouped.

Full replay of a smaller steady file (100 prefill plus 10,000 commands)
reached median rates of 0.190, 0.161 and 0.180 million commands/s for
reference, pooled and ladder respectively. This includes process startup,
default engine capacity, CSV parsing, validation, hashing, a checksummed
journal flushed per command and a final snapshot on local storage. Each run
uses fresh output paths. No fsync, cache flush or power-loss guarantee.
Ten rotations follow one warm-up. All three replay hashes agree across runs.

## Reproduce

From the repository root, activate the pinned environment described in the
[README](../../README.md), then run the following on an idle machine.

```sh
cmake --preset release
cmake --build --preset release
ctest --preset release
python3 scripts/benchmark.py
python3 scripts/profile_book.py
python3 scripts/report.py
# Export one exact input, including prefill
build/release/lob_bench steady 10000 1000000 all export 4000000 > results/steady.csv
```

The scripts write to results/ and leave the checked-in evidence intact.
Use `python3 scripts/benchmark.py --smoke --out results/smoke.json` for
a quick correctness check. The report requires the full matrix.

## Measurement contract

- Collected on Apple M1, four performance and four efficiency cores, 8 GB RAM,
  macOS 27.0.1 arm64, Apple clang 21.0.0, C++20, -O3 -DNDEBUG -ffp-contract=off.
  Single worker, no affinity or sanitizer, power mode unknown. Normal desktop
  load was uncontrolled. Replay profiling overlapped part of the deep runs.
  These are development measurements. Linux CI checks correctness only.
- Benchmark source at a35f751. Generator v1 uses xoshiro256** seeded with 42,
  uniform ask ticks 100 through 8291, one lot per maker, a separate buying
  participant and random live IDs for cancels and replaces. Band 1 through
  10,000. Order capacity equals starting depth and level capacity is the
  smaller of depth and 10,000. Depth is restored after each complete cycle.
  The one-sided synthetic book isolates price-level work and omits two-sided flow.
- Each timed trial has one million operations. Steady repeats five cancels,
  two replaces, one seven-maker sweep and twelve adds. Cancel alternates a
  cancel and add. Sweep takes 31 makers then refills. Burst starts with three
  such sweeps then 93 adds. The last burst is partial. Per-operation sample
  counts record the realized mix.
- Each case shares one immutable trace. A separate audit compares canonical
  FNV-1a command hashes (including prefill), suffix event hashes and counts,
  and final state across engines. Core trials consume event counts and check
  final state. The driver refuses mismatches, rejects and unexpected hot
  allocations before saving a case. A3 separately compares events and
  snapshots after every command on its differential suite.
- Core measures only the apply loop with a counting sink. Construction,
  prefill, generation, snapshots, hashing and file I/O are outside it.
  One warm-up and ten measured trials per engine, rotating first engine.
  Reported rates are medians of trial rates with observed min and max.
- A separate instrumented pass times apply with a trade-counting sink.
  Arrival deadlines advance by 250 ns independently of completions, or
  96 commands together every 24 microseconds for burst. The prebuilt input
  acts as the queue. All commands drain, with zero drops or rejects.
  Service starts at dispatch and response starts at the scheduled deadline.
  Both include clock effects. Adjacent steady-clock reads gave p50 0 ns
  and p99 42 ns. No subtraction. Percentiles use nearest rank and bins
  count zero then powers of two in ns (1, 2–3, 4–7, ...).
- A separate executable replaces global C++ new/delete. Setup bytes are
  cumulative requests through prefill, divided by initial depth in the plot.
  Direct malloc is invisible. Peak RSS includes the input and generator.
  Pooled and ladder made zero measured hot allocations in all cases.

## Verification

The implementation passed 329 tests in each local preset (debug, release,
ASan + UBSan). Release includes the 100-seed, 10,000-command-per-seed
three-way differential test. The phase 5 smoke test checks all four mixes,
the allocation counter, exported trace against replay, partial fills,
replacement priority and sequence-gap handling. No timing threshold is used.
See the [implementation CI run](https://github.com/harshikbenz/C-20-Orderbook-Simulator/actions/runs/48941074643)
for platform builds, lint and the three fuzz jobs.
