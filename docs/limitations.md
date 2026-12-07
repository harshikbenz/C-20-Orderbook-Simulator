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

## Not built yet (as of Phase 0)

- **No matching engine exists yet.** The rules are specified in `docs/semantics.md` and the golden
  fixtures are checked for consistency, but nothing executes them until Phase 1.
- No journal checksums, snapshot files, crash recovery, or binary codec (Phase 2).
- No pooled or ladder engine, differential runner, or allocation counting (Phases 3 and 3b).
- No simulator, market-data feed, strategy, risk checks, or ledger (Phase 4).
- No benchmarks, profiling, or report (Phase 5).
- Parser fuzzing needs libFuzzer, which Apple clang does not ship; it will run in Linux CI.

## Known environment gaps

- The CI workflow (`.github/workflows/ci.yml`) has not run yet, because the repository has no
  GitHub remote. The GCC builds and the Linux clang-tidy job are untested until it does; the macOS
  builds have been run locally.
- LeakSanitizer is unavailable with Apple clang on arm64, so leak checks only run in Linux CI.
