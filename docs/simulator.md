# Design: the simulator

The simulator puts one matching engine in a small, deterministic market: a hidden fair value,
uninformed and informed traders, and a market-making strategy behind a pre-trade risk gateway,
all talking to the exchange over delayed channels. The contract (what is promised) is
[semantics.md section 11](semantics.md#11-simulator-contract); this document is how it is built,
and why.

```
            send ──► [order channel: FIFO, +delay, +jitter] ──► arrival
 participant                                                       │
  (agent)  ◄── [report channel] ◄── execution reports ◄──┐         ▼
           ◄── [feed channel]   ◄── L3 feed batch    ◄───┤   exchange: seq, time, apply,
                                                         │   journal, ground truth, A9 check
                                                         └── engine events
```

| Piece | Files | Role |
|---|---|---|
| Clock and channels | `sim/scheduler.hpp` | `(time, phase, insertion)` priority queue; per-direction delay channels |
| Feed | `sim/feed.hpp` | event → L3 message publisher; strict client book (`FeedBook`) |
| Agents | `sim/agent.hpp`, `sim/generator.hpp` | the `Context` an agent acts through; fair value; background, informed and invalid flow |
| Strategy | `sim/strategy.hpp` | `Strategy` interface, `StrategyAgent` host, `MarketMaker` |
| Risk | `sim/risk.hpp` | reservations, emergency stop, the exposure check |
| Ledger | `sim/ledger.hpp` | cash, fees, FIFO realized P&L, exact half-tick marks (`Money`) |
| Loop | `sim/simulator.hpp` | `simulate<Book>`: the exchange step, routing, ground truth, checks, results |
| Config | `sim/config.hpp`, `sim/config_json.hpp` | integer-only settings, validation, strict JSON |

## Decisions

**A discrete-event loop with an integer clock, one thread.** Every action is an item in one
priority queue. Ties break by phase (arrivals, then deliveries, then callbacks) and then by
insertion order, so the run is a pure function of the configuration. Agents are reached through
virtual calls; the engine is a template parameter (`simulate<Book>`, explicitly instantiated for
the three engines), so the matching path is the same code the benchmarks will time. A thread
pool would make delivery order depend on scheduling and buy nothing at this scale: the 1-second
demo (27,742 commands, 144,390 deliveries) runs in 0.07 s in release, or 0.40 s with every live
check on (Apple M1).

**Three channels per participant, with different ordering rules.** Orders use the spec's
per-session FIFO rule (`arrival_i ≥ arrival_{i-1} + 1 ns`), because a venue session is one ordered
stream and a cancel must not overtake its order. Deliveries only need to be non-decreasing; equal
times keep insertion order, so the reports of one command arrive together and in engine order.
Market data and reports are separate channels with separate delays, so a participant can learn of
its fill from the feed before the report arrives, or the other way round. That makes the races
real rather than scripted.

**An L3 feed, not L2.** Publishing every order (`Add`, `Execute`, `Reduce`, `Delete`) lets a
client rebuild the exact book, queue position included, and makes gate A9 a strong check: the
book rebuilt from the feed must equal the engine's snapshot, level by level, in FIFO order, after
every command. An L2 feed could hide a wrong queue order. Each batch is built once and shared by
every subscriber (`shared_ptr<const FeedBatch>`). The client book refuses any message that does
not fit, rather than repairing it.

**Two ledgers per participant: delivered and true.** The exchange books every fill into a truth
ledger the moment it happens; the delivery path books the same fill into the participant's
delivered ledger when the report arrives. The strategy sees only the delivered one. The gap
between the two is exactly the information delay, and after the drain they must be equal
(reconciliation). Each participant books a `TRADE` only on its own side (`our_fill`), so a fill
delivered to both the taker and the maker cannot be counted twice.

**Reservations released only by definitive reports.** The gateway's job is a guarantee about
quantities it cannot see: fills that happened but are not yet reported, orders still in flight.
Counting each order's full open quantity until a report closes it makes the guarantee simple to
state and cheap to check, and the simulator checks it against ground truth after every command
and every callback (`check_exposure`). The rules follow from one question per report: *can this
order still fill?* After a sent cancel, yes, so nothing is released. After a sent replace, both
the old order (which can fill before the replace arrives) and the new one can, so both are
reserved. The cost is conservatism: a strategy near its limit sees refusals it might not strictly
need. The emergency stop reuses the same rule. It cancels everything, but the cancels travel at
the order delay, so fills already in flight still land. The result reports them, rather than
pretending the stop was instant.

**A market maker that never sees itself.** The quote centre is the mid of the book *without* the
strategy's own orders (`FeedBook::best(side, exclude)`). Otherwise a market maker that is the
best bid and offer quotes around its own quotes and never moves. Prices are computed exactly in
1/2000 tick (half-tick mids, milliticks of skew), with floor for bids and ceiling for asks. Each
side is a small state machine whose client order IDs are quote versions, so a late report about
an old quote cannot corrupt the current one. A refused quote parks that side until the inventory
changes; without that, a strategy at its limit asks again on every market-data update.

**A fair value nobody can look ahead in.** The walk advances lazily, but each step consumes the
same random draws whatever the query pattern (one roll, plus a sign only when it moves), so
reading it often or rarely gives the same path. Agents can ask only for the value *now*. Markouts
read past values after the run.

**Independent random streams.** Each agent's generator is seeded from FNV-1a of (run seed, stream,
participant ID), and latency jitter has its own stream per participant. Adding an agent, or
turning jitter on for one participant, does not shift anyone else's draws.

**Checks inside the loop, switchable.** Gate A9 (a snapshot comparison per command), the engines'
self-checks and the exposure check run inside the simulator, so every test, every config and
every `lob_simulate` run is also a test. Turning them off changes nothing but speed: the
`sim_hash` is identical, which shows the checks only observe.

## What the tests prove

| Property | Test |
|---|---|
| A7: nothing is seen before its delay; channels deliver in order | `Simulation.NoParticipantSeesAnEventBeforeItsDelay` (every delivery, every participant, with jitter) |
| A7: the strategy's book lags by its delay, no more, no less | `Simulation.TheStrategyBookLagsTheExchangeByItsDelay` |
| A7: cancel/fill races keep reservations and the ledger right | `CancelFillRace.*`, `EmergencyStop.*` (scripted to the nanosecond) |
| Risk: release only on reports; the check catches early release | `RiskGateway.*`, `CheckExposure.*`, plus a planted-bug mutant |
| A9: the feed rebuilds the engine's book | `Feed.*` (3 engines × 3 workloads × 3 seeds × 3,000 commands), and live in every run |
| A10: same seed, same run, on every engine and platform | `Simulation.SameSeedSameRunOnEveryEngine`, `ShippedConfigs.SmokeRunIsPinnedOnEveryEngine`, `lob_simulate_smoke` on macOS and Linux CI |
| Ledger fixtures (+30; 28 with fees; partial close; flips) | `Ledger.*` |
| Journal: the run is replayable | `Simulation.TheJournalRecoversToTheSameHashesOnAnotherEngine`, `lob_simulate_artifacts_recover` |
| Config: strict parsing, canonical round trip | `ConfigJson.*`, `fuzz_sim_config` |
