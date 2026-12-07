# Phase 0 — semantics and data contracts

**Built:** the vocabulary types, command and event records, instrument and capacity config with
overflow proofs, the `OrderBook` concept, a strict versioned CSV codec, canonical hashing, a portable
RNG, the golden fixtures with pinned hashes, CMake presets (debug / asan / release), and CI.

**Evidence:** 54 tests pass under debug, ASan + UBSan, and release on macOS arm64 (Apple clang 21).
The canonical hashes were computed by an independent Python implementation and the C++ code matched
them on the first run. Corrupting one value in the expected events makes three tests fail.

## Decisions and trade-offs

**Per-participant client IDs plus exchange-assigned IDs (F1).** The spec's single global
increasing ID works for a replay file but breaks in the simulator: two senders with different
latencies interleave their IDs at the exchange. Splitting the two is how real venues work, keeps
duplicate detection to one integer per participant, and gives the public feed anonymous IDs.
*Trade-off:* the ID index is keyed by `(participant, cl_id)`, which is 12 bytes instead of 8.

**Enums reserve 0 for "unset".** Zero-initialised records then mean "not applicable" for every
field, and an engine that forgets to set a field produces a visibly wrong value instead of a
plausible `Buy`. Out-of-range values stay representable so validation can be tested.

**One flat `Event` struct instead of a variant per type.** Fixed size, trivially copyable, and
compared or hashed field by field: exactly what differential testing and a preallocated event
buffer need. *Trade-off:* about 100 bytes per event, many of them zero. A variant would be smaller
but makes generic comparison, hashing and CSV harder.

**Concepts instead of a virtual `IBook`.** Benchmarks and differential tests are templates over the
engine and the sink, so the timed loop has no virtual calls and the counting sink inlines. A thin
virtual adapter is still useful for the `--book` command-line switch, and only there.

**Validation order is part of the contract.** A command that is wrong in two ways must get the same
reject code from every engine, or differential tests would flag false mismatches.

**Conservative capacity preflight.** A GTC order is rejected when the book is full even if it would
have filled completely. The exact answer needs a dry-run match (O(k)); the conservative one is O(1)
and is the only way to guarantee "never trade partially and then fail".

**Overflow proven once at startup.** `validate()` checks `max_price × max_order_qty × tick_value`
and `max_live_orders × max_order_qty` against `int64`. After that, per-order range checks are
enough, and the matching loop needs no checked arithmetic.

**Strict CSV, canonical writer.** Every malformed row is an error with a line and column, and a
truncated last line is an error rather than data (it is how an interrupted journal write looks).
Read → write reproduces files byte for byte, which the golden test checks.

**Own RNG and hash (F4, F5).** `std::uniform_int_distribution` and `std::hash` are not specified
bit-for-bit, so libc++ and libstdc++ disagree. xoshiro256\*\* + SplitMix64, integer-only
distributions, FNV-1a-64 over an explicit little-endian encoding, and `-ffp-contract=off` make
"same seed, same hash" hold on every platform. Pinned output sequences in the tests are the
contract; CI on Linux checks it.

## Interview questions this phase answers

- *Why not `std::hash` for state hashes?* It is implementation-defined; macOS and Linux would
  disagree, so cross-platform replay checks would be meaningless.
- *Why rejection sampling instead of `rng() % n`?* Modulo is biased whenever 2^64 is not a multiple
  of n. Rejecting the lowest `2^64 mod n` values makes every result equally likely.
- *What does `-ffp-contract=off` do, and why does an integer project need it?* It forbids fusing
  `a*b+c` into one FMA instruction, which rounds once instead of twice. arm64 compilers fuse by
  default, x86-64 builds without FMA cannot, so the same source would give different bits. It
  guards any future floating-point code (reports, strategy research) from silently breaking
  determinism.
- *Why is a rejected client ID still consumed?* So duplicate detection is a single high-water mark,
  and so a client cannot accidentally reuse an ID whose fate it may not have learned yet.
- *Can an order be partially executed before a capacity error?* No. Capacity is checked before the
  first fill (section 5, steps 12–13), conservatively.
- *Can a rejected ID be reused after a restart?* No. Marks are part of the snapshot and of its hash.
- *Why does the variant-based `kind_of` not need a valueless check?* Every alternative is
  nothrow-copyable (static-asserted), so a `Command` can never become valueless.
