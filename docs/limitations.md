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

## Not built yet (as of Phase 1)

- No journal checksums, snapshot files, crash recovery, or binary codec (Phase 2).
- No pooled or ladder engine, differential runner, or allocation counting (Phases 3 and 3b).
- No simulator, market-data feed, strategy, risk checks, or ledger (Phase 4).
- No benchmarks, profiling, or report (Phase 5).
- Parser fuzzing needs libFuzzer, which Apple clang does not ship; it will run in Linux CI.

## Known environment gaps

- GCC is not installed on the development Mac, so GCC-only warnings surface only in CI (Linux,
  GCC 13). The first CI run caught two that clang does not report (`-Wshadow` on a member of a
  template base class, `-Wdangling-else` around GoogleTest macros); both are fixed and all six
  jobs pass.
- LeakSanitizer is unavailable with Apple clang on arm64, so leak checks only run in Linux CI.
