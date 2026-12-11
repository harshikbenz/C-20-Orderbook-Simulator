# Phase 4 — the simulator

**Built:** a deterministic discrete-event simulator around any of the three engines, and
`lob_simulate`, which runs it from a JSON configuration (about 4,500 lines of library and tool
code, and 1,400 of tests). The pieces:

- a virtual nanosecond clock and a scheduler ordered by (time, phase, insertion);
- per-participant order, market-data and report channels with fixed delays and seeded jitter, the
  order channel FIFO per session;
- an L3 feed (`Add`, `Execute`, `Reduce`, `Delete`) and a strict client book (`FeedBook`);
- a hidden fair-value random walk with jumps; background traders with bursts; informed traders
  who trade on the fair value; a sender of invalid commands;
- a `Strategy` interface, a host (`StrategyAgent`) that gives a strategy only its delayed view, and
  an inventory-skewed `MarketMaker`;
- a pre-trade risk gateway with reservations, a price collar and an emergency stop;
- a ledger with fees, FIFO realized P&L and exact half-tick marks, plus spread capture and 1, 10
  and 100 ms markouts;
- a strict, integer-only JSON configuration reader with a canonical writer; and its fuzz target.

The contract is [semantics.md section 11](../semantics.md#11-simulator-contract), and the design
is [simulator.md](../simulator.md). Gates **LOB-A7** (causality), **LOB-A9** (feed) and
**LOB-A10** (determinism) pass.

**Evidence:** 327 ctest cases pass in debug, ASan + UBSan, and release on macOS arm64 (Apple
clang), up from 279 in Phase 3b: 44 new simulator test cases (the feed test runs on each engine),
the configuration fuzz smoke test, and three end-to-end runs of `lob_simulate`. clang-format is clean on every file, and clang-tidy
is clean on `src/` and `tools/` with warnings as errors.

- **A9:** a client book rebuilt only from the feed equals the engine's snapshot (every level,
  FIFO order and leaves) after every command. It is checked on 3 engines × 3 workloads × 3 seeds ×
  3,000 commands, and live inside every simulation: all 27,742 commands of the demo.
- **A7:** an observer records every delivery of a busy run (4 background traders, an informed
  trader, the invalid sender, bursts, and jitter on every channel) and checks that nothing reached anyone before the command
  happened plus that participant's delay, and that each channel delivered in order. A spy
  strategy with a 70 µs feed delay and 25 µs jitter checks that its book is never ahead of the
  exchange and never further behind than its delay allows. Scripted runs replay three cancel/fill
  races and an emergency stop to the nanosecond:
  - a partial fill before the cancel arrives;
  - a full fill that beats the cancel, which is then rejected;
  - a replace whose old order fills while the replace is in flight;
  - an emergency stop that cannot undo a fill already in flight.
- **A10:** the same seed gives the same journal, events, feed, ledgers and `sim_hash` on all three
  engines. The smoke configuration's hash (`0x869d8ee251c60368`) is pinned in a test and in a
  `ctest` run of the tool, which CI runs on Linux (GCC 13, clang 18) and macOS.
- **Risk:** after every command and every strategy callback, the exchange's ground truth (true
  position plus resting and in-flight orders) is checked against the gateway's reservations. After
  the drain, every participant's delivered ledger must equal its true ledger, and the gateway's
  reservations must equal the strategy's resting orders.
- **Replayable:** the journal a run writes recovers with `lob_recover`, on another engine too, to
  the same events and state hash (a test, and a `ctest` run of the two tools).
- **Ledger fixtures:** a round trip gains 30; with a fee of 1 per fill it nets 28; plus a partial
  close, a short and a flip through zero, tick value scaling, and overflow refused.
- **Configuration:** a canonical round trip, defaults for every missing key, and 27 malformed or
  invalid inputs, each refused with its line, column and dotted key path. A fuzz target checks that
  every accepted configuration round-trips.
- **Demo** (`configs/demo.json`, 1 s, 12 participants): 27,742 commands, 144,390 deliveries,
  0.40 s in release with every check on and 0.07 s without, with the same hash.
  - The market maker made 401 fills; 77 of them hit while its book showed an older mid.
  - 13 fills raced a cancel or replace, and 27 cancels or replaces arrived too late.
  - The gateway refused 89 orders at the position limit.
  - The emergency stop at 0.8 s was followed by 1 fill.
  - Flatten left a residual of 0.
  - Spread capture was +5,225, the 100 ms markout −1,758.5, and the final equity −1,267: the spread
    earned is lost to informed flow.
- **Mutation testing:** 12 bugs planted one at a time in the simulator, each rebuilt and run
  against the simulator tests:
  - in the gateway: releasing a cancelled order when the cancel is sent; not reserving the old
    order of a replace; releasing an order whose reduce or cancel is rejected;
  - in the scheduler: an order channel that can reorder; deliveries before arrivals at one
    instant;
  - in the exchange: a feed `Execute` naming the taker; trade reports not sent to the maker;
    reports that ignore their delay;
  - in the ledger: realized P&L with the wrong sign; fees left out of cash;
  - in the market maker: a mid that includes its own quotes; a `RESTED` accepted for a quote that
    is not pending.

  The first run caught 10. The rejected-reduce mutant survived. The exchange does reject a
  `Reduce` to the same or a larger size while the order is live, and nothing tested it, so
  `RiskGateway.ARejectedReduceKeepsTheOrderReserved` now catches it. The last mutant is equivalent:
  the market maker finds a quote by its live or pending ID, and an order rests only once, while
  its ID is pending. So the removed check can never fail, and it stays as a defensive check. The
  early-release mutant is caught 12 ways: the scripted races, the emergency stop, the gateway unit
  tests and the live exposure check.

## Decisions and trade-offs

Most of the design reasoning is in [simulator.md](../simulator.md). These are the decisions this
phase had to make along the way.

**The market maker's mid excludes its own orders.** The first version quoted around the book's
mid. Once its own quotes were the best bid and offer, it was quoting around itself, and its
prices stopped following the market. `FeedBook::best(side, exclude)` skips its own order, which is
the order ID from its reports; the feed is anonymous, so this is the only way it can know.

**A refused side waits until the inventory changes.** At the position limit, the market maker asked
the gateway again on every market-data update: hundreds of identical refusals a second. The side
now remembers the position at which it was refused and tries again only when that changes. The
throttle counter likewise counts deferred requotes once, when the timer is set, and not on every
call.

**The host keeps client IDs strictly increasing.** A scripted test strategy chose its own client
IDs, and the host's next ID collided with one. The exchange rejected it as a duplicate, which a
test caught as two flatten orders instead of one. `StrategyAgent::send` now advances its counter
past any ID a strategy uses.

**"Too late" counts replaces as well as cancels.** A replace of an order that has already filled
loses the same race as a cancel does (`UNKNOWN_ORDER`), so `too_late_rejects` counts both.

**Our own JSON reader rather than a library.** The project depends on nothing but GoogleTest.
The reader and writer are about 500 lines. The reader refuses floats (all settings are
integers, and probabilities are in per mille) and anything ambiguous: duplicate keys, `null`,
arrays, `\u` escapes. Errors give the line, column and dotted path. One schema function serves
the reader and the canonical writer, so they cannot drift apart. The reader is bounded (1 MiB,
depth 8, 256-byte strings) and fuzzed.

**Money in half subunits.** A mid can be half a tick, so an exact mark needs halves. Keeping every
amount as an integer count of half subunits keeps all P&L exact and printable (`-12.5`) with no
floating point anywhere.

**The checks run inside the loop, and they only observe.** The A9 comparison, the engines'
self-checks and the exposure check make the demo about 6× slower. In exchange, every run of the
tool is also a test. The `sim_hash` is identical with them on and off, which shows they do not
influence the run.

**A demo that loses money.** The demo's informed traders see the fair value at once and act on
the book 5 µs after it changes; the market maker reacts after 50 µs. The demo is tuned so that the
market maker earns the spread and still loses it to adverse selection, which is what the spread
capture and markouts are for. With a slow informed flow it would look profitable and show nothing.

## Interview questions this phase answers

- *Can a delayed cancel acknowledgement release risk too early?* Not here. A reservation is
  released only by a report that ends the order's ability to fill: a fill, a cancel, an expiry or
  a reject. A sent cancel releases nothing, and a replace keeps both orders reserved. A mutant
  that releases on sending is caught by the exposure check, which compares the gateway with the
  exchange's ground truth after every command.
- *How do you know the strategy never sees the future?* It has no access to the exchange: it sees
  only deliveries the scheduler hands it, each stamped no earlier than the event plus its delay. A
  test records every delivery of a busy run and checks the delay for each, and another checks that
  the strategy's book is never ahead of the exchange.
- *Why can a cancelled order still fill?* The cancel takes the order delay to reach the exchange,
  and anything that trades against the order in the meantime fills it. The strategy finds out
  from the reports: a partial fill and then `CANCELLED` for the rest, or a full fill and then a
  rejected cancel.
- *Why an L3 feed?* It carries every order, so a client can rebuild the exact book, queue order
  included, and the simulator can check that rebuild against the engine after every command. An
  L2 feed of aggregated levels could not show a wrong queue order.
- *How do you make a simulation reproducible?* Integer time and money, no floating point, no
  wall clock, no iteration order that depends on hashing, independent seeded random streams per
  participant, and insertion order as the last tie-break. The same configuration then gives the
  same hash on every engine and on macOS and Linux.
- *What is a markout, and why is the market maker's negative?* The value of a fill measured against
  the mid some time later. Spread capture measures against the mid just before the fill, so the
  market maker looks profitable there. After 100 ms the informed traders' fills have moved the
  mid against it, which is adverse selection.
- *What is your P&L if you still hold inventory at the end?* A mark, not a realized result. The
  report labels it as a mark at the last observed mid, and as stale if the book lacked a side;
  `flatten` sends market orders instead and reports any residual.
