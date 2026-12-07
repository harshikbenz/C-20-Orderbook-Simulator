# Phase 1 — reference engine

**Built:** `ReferenceBook`, the readable matching engine and future test oracle: the full order
lifecycle (new, cancel, reduce, replace), limit/market, GTC/IOC, post-only, price band, self-trade
prevention, and capacity preflight, all as written in `docs/semantics.md`. Also `lob_replay`, which
streams a command file through the engine, prints counts and canonical hashes, and can write or
check the events. Gates **LOB-A1** (golden trace) and **LOB-A2** (lifecycle edges) pass.

**Evidence:** 104 ctest cases pass under debug, ASan + UBSan, and release on macOS arm64 (Apple
clang 21): the 54 from Phase 0 plus 48 new GoogleTest cases, two end-to-end `lob_replay` runs and
the Python hash cross-check. clang-tidy is clean on `src/` and `tools/` with warnings as errors.
CI passes all six jobs: GCC 13 debug and release and clang 18 ASan on Linux, Apple clang ASan and
release on macOS, and lint. Its first run failed on two GCC-only warnings in test code, now fixed.

- **A1:** after every golden command the engine's events equal that command's slice of
  `expected_events.csv` field for field, and the snapshot (FIFO order, depth, last IDs, client-ID
  marks) equals a hand-written table. The final event and state hashes equal the pinned ones.
- **A2:** 35 lifecycle tests, each tied to a rule in the semantics doc. Every reject code is
  checked, as are validation order, client-ID consumption, report order, self-trade prevention,
  priority on reduce and replace, capacity, and sequence errors.
- **Random streams:** 12 seeds × 3,000 commands with tight limits, plus a 4,000-command deep book
  (up to 332 live orders on 122 levels). After every command: invariants, report order, rejects
  leave liquidity unchanged, `top()` agrees with the snapshot, and every trade is at the maker's
  price, within the taker's limit, between different participants, with correct `leaves` on both
  sides. At the end, quantity is conserved for every order. The streams prove they reach all 8
  event types, all 4 reasons and all 16 reject codes; the tight stream accepts 64% of commands.
- **Mutation testing:** six bugs planted one at a time in the engine (trade at the taker's
  price, reduce to an equal quantity allowed, no self-trade check, IOC remainder rests, capacity
  off by one, replace consuming the new ID too late) were each caught by the hand-written tests (2
  to 8 failures each). Seven bugs, including a wrong reduced quantity, a stale level total, a wrong
  maker `leaves` and new orders jumping the FIFO, were each caught by the random-stream tests alone.

## Decisions and trade-offs

**Standard containers, chosen for obviousness.** `std::map<Price, Level>` per side (bids sorted
high to low by the comparator), a `std::list<Order>` FIFO per level, and an `unordered_map` from
`(participant, cl_id)` to a pair of iterators. `std::list` iterators survive every other insertion
and removal, so cancel and reduce find the order through the index and unlink it in O(1); only
adding a new price level costs O(log L) in the map.
*Trade-off:* one allocation per resting order and poor cache locality. That is fine for an oracle.
The pooled engine (Phase 3) is the fast one.

**Every check before any change.** Each handler returns a reject code before it touches the book,
and the single REJECT event is emitted in one place. This makes "a reject never changes liquidity"
true by construction, and the random tests check it after every rejected command. Replace is the
delicate case: level capacity is counted *as if the old order were already gone*, computed without
removing it, so a failed replace leaves the old order exactly where it was.

**One `Taker` path for new orders and replacements.** A replace emits `REPLACED`, then runs the
new order through the same accept → match → rest-or-expire code as a fresh order. The two cannot
drift apart, and the report order (`REPLACED ACK TRADE* [RESTED|EXPIRED]`) follows automatically.

**Events are buffered, then delivered.** The engine fills an internal vector and hands it to the
sink only after the command is complete. A strategy callback can therefore never observe, or
re-enter, a half-matched book. This matters in Phase 4, where callbacks submit orders.
*Trade-off:* one extra copy per event; the pooled engine will use a fixed-size buffer.

**The tests are engine-generic from day one.** The golden, lifecycle and random tests are
GoogleTest typed tests over an `Engines` list. Adding the pooled and ladder engines to that list
gives them the whole suite for free. The harness checks report order and invariants after every
command, so no test can forget to.

**The random generator can watch the events.** Without feedback, most cancels name orders that
already filled, and 71% of commands were rejects (mostly `UNKNOWN_ORDER`). With `observe()`, the
generator aims mostly at live orders, and accepted commands rose from 29% to 64%. The stream is a
pure function of the seed and the observed events, so Phase 3 will generate it once against the
reference engine and replay the identical commands into the others. A coverage assertion (every
event type, reason and reject code must occur) stops the generator from silently going quiet. It
caught exactly that when tightening the cancel logic made `ORDER_CAPACITY` disappear.

**No virtual adapter after all.** Phase 0 planned a thin virtual `IBook` for the command line.
`lob::replay` instead picks the engine by name and calls a template over the `OrderBook` concept,
so there is no virtual dispatch anywhere and no second interface to keep in sync.

**`lob_replay` is a library function with a thin `main`.** `lob::replay` streams (one command in,
its events hashed, written and compared, next command), so memory does not grow with the file.
It never throws for bad input; every failure becomes a status and a message that names the file.
After a mismatch it keeps going, so the printed hashes still describe the whole run. Nine unit
tests cover every exit path in-process; two ctest cases run the real binary.

## Interview questions this phase answers

- *Why `std::list` for the FIFO when it is cache-hostile?* Stable iterators make O(1) cancel
  trivial to get right, and the reference engine's job is to be obviously correct. Speed is the
  pooled engine's job, which is then tested against this one.
- *How do you guarantee a failed replace does not lose the original order?* Every check runs
  first, on a hypothetical book without the old order. Only when all pass is the old order
  removed. A test sends ten different failing replaces and compares the full book after each.
- *Why is a GTC order rejected for capacity even when it would fill completely?* The engine must
  never trade partially and then fail. Proving "it will fully fill" needs a dry-run match; the
  conservative O(1) check needs none. IOC and market orders never rest, so they skip it.
- *Why does a self-trade stop the order instead of skipping to the next maker?* Skipping would
  let the taker trade through to a worse price than its own resting order: a test checks that it
  never happens. Cancel-aggressor is the common venue default and keeps the rule one line.
- *How do you know the tests would catch a bug?* By planting bugs: ten different ones over two
  rounds, each caught. The random tests also assert their own coverage.
- *What does the random test check that the hand-written ones do not?* Properties over thousands
  of unscripted interleavings: quantity conservation per order, prices relative to limits, `leaves`
  bookkeeping on both sides of every trade, and the invariants after every single command.
- *Why can a cancel name another participant's order and get `UNKNOWN_ORDER` rather than
  "unauthorized"?* Orders are keyed by `(participant, cl_id)`, so a participant cannot even name
  someone else's order. There is nothing to authorize.
