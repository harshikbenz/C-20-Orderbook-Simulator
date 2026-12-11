# Matching semantics — the contract

This document is the authority for what every engine (reference, pooled, ladder) must do. The
golden fixtures in `fixtures/` and every differential test check against it. Where it departs from
the original spec (v1.0, 6 Dec 2026), section 13 lists the change and the reason.

Status: Phase 3b. The matching rules (Phase 1) and the journal, snapshot and recovery rules of
section 14 (Phase 2) are implemented by the reference, pooled and ladder engines, checked by
`ctest`, and compared command by command by the differential runner (`lob_diff`, gate A3).

---

## 1. Scope and conventions

- One venue, one instrument, one currency, one matching thread. Commands run one at a time in
  command-sequence order.
- Prices are integer **ticks** (`int64`), quantities integer **lots** (`int64`). No floating point
  anywhere in matching, validation, or accounting.
- **Every enum reserves 0 for "unset".** A zero-initialised record means "not applicable", and
  out-of-range enum values (possible from a binary codec or a fuzzer) are caught by validation
  rather than trusted.
- An instrument has a **price band** `[min_price, max_price]` and a `max_order_qty`. `validate()`
  rejects any configuration where `max_price × max_order_qty × tick_value` or
  `max_live_orders × max_order_qty` could overflow `int64`. With that proven at startup, the matching
  path only needs per-order range checks.

## 2. Identity model

| Identifier | Type | Assigned by | Rule |
|---|---|---|---|
| Participant ID | `uint32` | configuration | valid range `1..max_participants`; 0 is invalid |
| Client order ID (`cl_id`) | `uint64` | the participant | strictly increasing **per participant** |
| Exchange order ID (`order_id`) | `uint64` | the engine, on ACK | 1, 2, 3, ... across the venue, in ACK order |
| Command sequence (`seq`) | `uint64` | the sequencer at ingress | must be exactly `last_seq + 1`; first is 1 |
| Event sequence (`event_seq`) | `uint64` | the engine | contiguous from 1 across the whole run |

**Client order IDs and the high-water mark.** The engine keeps one high-water mark per participant:
the highest client ID that participant has *consumed*.

- A `NewOrder.cl_id` or `Replace.new_cl_id` that is `<=` the mark is rejected with
  `DUPLICATE_CL_ID` and does **not** move the mark.
- Any other new client ID is **consumed** (the mark moves to it) *even if the command is then
  rejected for another reason*. A participant therefore never reuses an ID, and duplicate detection
  needs one integer per participant, not a set of every ID ever seen.
- Marks are part of the snapshot, so a rejected ID cannot be reused after a restart.
- `Cancel`, `Reduce` and `Replace.orig_cl_id` name an existing order by `(participant, cl_id)`.
  A participant can only address its own orders: naming another participant's ID simply finds
  nothing (`UNKNOWN_ORDER`).

**Why both kinds of ID (spec fix F1).** The spec required one globally increasing order ID chosen
by the sender. In the simulator, participants have different latencies, so participant X can
create order 1000 before participant Y creates 1001 while 1001 *arrives* first; the exchange would
then reject 1000 as non-increasing. Real venues avoid this the same way we do: clients choose
their own IDs, and the exchange assigns its own IDs in arrival order. Exchange IDs are also what
the anonymous public market-data feed will carry (Phase 4), so the feed never reveals who owns an
order.

## 3. Commands

```cpp
struct NewOrder { participant; cl_id; side; type; tif; post_only; price; qty; };
struct Cancel   { participant; cl_id; };
struct Reduce   { participant; cl_id; new_leaves; };
struct Replace  { participant; orig_cl_id; new_cl_id; post_only; price; qty; };
using Command = std::variant<NewOrder, Cancel, Reduce, Replace>;
struct Envelope { Seq seq; TimeNs exchange_time; Command command; };
```

- **Order types:** `LMT` with `GTC` or `IOC`; `MKT` (must be `IOC`, price must be 0).
- **Post-only:** allowed only on a `GTC` limit order (and on a replace, which is always a `GTC`
  limit). It is rejected instead of trading if it would cross on arrival.
- **Replace** removes the old order and enters a new `GTC` limit order on the **same side**, at the
  new price and quantity, with a new client ID. The new order always loses time priority.
- `exchange_time` is carried for the simulator and the journal; the engine never matches on time.

## 4. Text formats

Every text format (these two, and the journal and snapshot of section 14) is strict: wrong magic,
wrong version, a missing, unknown or repeated header key, a wrong column header, a wrong column
count, a non-integer, an out-of-range number, a value in a column that must be empty, a blank line,
a line over 4096 bytes, or a **last line without its newline** (a truncated write) all raise
`CodecError`. The message names the line, the byte offset where that line starts, and the column:
`line 12 (byte 638): truncated record: ...`. Input echoed in a message is quoted with
non-printable bytes escaped (`'\x00'`) and cut after 40 bytes. Nothing is ever skipped. Writers
emit the canonical form, so read → write reproduces a file byte for byte.

Parsing is bounded: a reader never holds more than one line of 4096 bytes plus its line ending,
so an endless or binary input fails after at most 4098 bytes instead of exhausting memory.

**Command file** (`fixtures/golden.csv`):

```
#lob-commands,v1
#instrument,symbol=GOLDEN,min_price=1,max_price=10000,max_order_qty=1000000,tick_value=1,lot_multiplier=1
seq,time_ns,cmd,participant,cl_id,orig_cl_id,side,type,tif,post_only,price,qty
```

| `cmd` | `cl_id` | `orig_cl_id` | `side` `type` `tif` | `post_only` | `price` | `qty` |
|---|---|---|---|---|---|---|
| `NEW` | the new ID | empty | tokens (empty = unset → engine rejects) | `0`/`1` | ticks (0 for `MKT`) | lots |
| `CXL` | target | empty | empty | empty | empty | empty |
| `RED` | target | empty | empty | empty | empty | new leaves |
| `RPL` | the **new** ID | the old ID | empty | `0`/`1` | new price | new qty |

Tokens: side `B`/`S`; type `LMT`/`MKT`; tif `GTC`/`IOC`. Domain-invalid values (unset side,
negative price, ...) are representable on purpose. They reach the engine, get a sequence number,
and are answered with a `REJECT` event, which the journal records.

**Event file** (`fixtures/expected_events.csv`): `#lob-events,v1`, then
`event_seq,cmd_seq,type,cmd,participant,cl_id,order_id,side,price,qty,leaves,other_participant,other_cl_id,other_order_id,other_leaves,reason,reject`.
Numbers are always written (0 when not applicable); enum columns are empty when unset.

The journal (section 14) is this command format plus `#capacity` and `#origin` header lines and a
checksum column.

## 5. Validation order

Checks run in this order, and the **first failure** determines the reject code, so every engine
reports the same code for a command that is wrong in several ways. A `REJECT` never changes book
liquidity. `consumed` marks the point after which the client ID is consumed even on a reject.

**NewOrder**

1. participant outside `1..max_participants` → `INVALID_PARTICIPANT`
2. `cl_id <= mark` → `DUPLICATE_CL_ID` — *from here on the ID is consumed*
3. side not B/S → `INVALID_SIDE`
4. type not LMT/MKT → `INVALID_ORDER_TYPE`
5. tif not GTC/IOC → `UNSUPPORTED_TIF`
6. market and not IOC → `MARKET_NOT_IOC`
7. market with price ≠ 0, or limit with price ≤ 0 → `INVALID_PRICE`
8. limit price outside the band → `PRICE_OUT_OF_BAND`
9. qty ≤ 0 → `INVALID_QTY`; qty > `max_order_qty` → `QTY_TOO_LARGE`
10. post-only on a market or IOC order → `POST_ONLY_NOT_ALLOWED`
11. post-only and the price would cross the best opposite price → `POST_ONLY_WOULD_CROSS`
12. GTC limit and the book already holds `max_live_orders` → `ORDER_CAPACITY`
13. GTC limit, no level exists at its price on its side, and `max_price_levels` levels exist →
    `LEVEL_CAPACITY`

Steps 12–13 are **conservative**: a GTC order is rejected when the book is full even if it would
have filled completely, because the engine must guarantee space for the remainder *before* the first
fill. Trading partially and then failing is never allowed. IOC and market orders never rest, so
they skip 12–13.

**Cancel:** participant → `INVALID_PARTICIPANT`; no live order `(participant, cl_id)` →
`UNKNOWN_ORDER`.

**Reduce:** participant; unknown order; `new_leaves < 0` → `INVALID_QTY`;
`new_leaves >= current leaves` → `REDUCE_NOT_SMALLER`. `new_leaves == 0` is a cancel.

**Replace:**

1. participant → `INVALID_PARTICIPANT`
2. `new_cl_id <= mark` → `DUPLICATE_CL_ID` — *from here on `new_cl_id` is consumed*
3. no live order `(participant, orig_cl_id)` → `UNKNOWN_ORDER`
4. price ≤ 0 → `INVALID_PRICE`; outside the band → `PRICE_OUT_OF_BAND`
5. qty ≤ 0 → `INVALID_QTY`; > `max_order_qty` → `QTY_TOO_LARGE`
6. post-only and would cross → `POST_ONLY_WOULD_CROSS`
7. level capacity, counted **as if the old order were already removed** → `LEVEL_CAPACITY`
   (an order slot is always available: the old order's slot is freed first)

Every check happens **before** the old order is touched. If any fails, the old order is exactly as
it was.

**Stream errors** are not rejects: an envelope whose `seq` is not `last_seq + 1` returns
`SequenceError`, emits nothing, changes nothing, and stops a strict replay.

## 6. Matching and report order

**Crossing.** An incoming buy crosses while an ask exists and (the order is market, or its limit
price ≥ best ask). Sells are symmetric against the best bid. Each match fills
`min(incoming leaves, maker leaves)` at the **maker's resting price**; any price improvement goes to
the taker. Makers at one price fill in FIFO order. Empty makers leave the book and empty levels are
removed.

**Self-trade prevention (cancel aggressor).** If the next maker belongs to the incoming participant,
matching stops and the incoming remainder expires with reason `SELF_TRADE`. Trades already done in
the same command stand. The engine never skips the maker to trade through to a worse price. A GTC
remainder stopped by self-trade prevention does **not** rest.

**After matching:** a GTC limit remainder rests at the tail of its price FIFO; an IOC or market
remainder expires with reason `IOC_REMAINDER`.

**Report order.** The events of one command are contiguous, and no strategy callback can run in the
middle of them.

| Command | Events, in order |
|---|---|
| NewOrder accepted | `ACK`, then one `TRADE` per maker matched, then **at most one** of `RESTED` (GTC remainder) or `EXPIRED` (IOC/market remainder, or self-trade) |
| Replace accepted | `REPLACED` (old order removed), then the new order exactly as a NewOrder: `ACK`, `TRADE`*, `RESTED`/`EXPIRED` |
| Reduce accepted | `REDUCED`, or `CANCELLED` (reason `REDUCED_TO_ZERO`) when `new_leaves == 0` |
| Cancel accepted | `CANCELLED` (reason `USER_CANCEL`) |
| Any rejected | exactly one `REJECT` |

A fully filled order emits neither `RESTED` nor `EXPIRED`.

## 7. Event fields

Every event has `event_seq`, `cmd_seq`, `type`, and `cmd` (the kind of command that produced it).
Fields not listed for a type are 0 or unset, and engines must leave them so (differential tests
compare every field).

| Type | participant / cl_id / order_id / side / price | qty | leaves | other_* | reason / reject |
|---|---|---|---|---|---|
| `ACK` | the order; price = limit (0 for market) | accepted qty | = qty | — | — |
| `REJECT` | participant, cl_id (for RPL: `new_cl_id`); order_id 0 | 0 | 0 | RPL: `other_cl_id` = `orig_cl_id` | reject code |
| `TRADE` | the **taker**; price = execution price | fill qty | taker leaves after | the **maker**; `other_leaves` = maker leaves after | — |
| `RESTED` | the order; price = resting price | resting qty | = qty | — | — |
| `CANCELLED` | the order | qty removed | 0 | — | `USER_CANCEL` / `REDUCED_TO_ZERO` |
| `REDUCED` | the order | qty removed | new leaves | — | — |
| `REPLACED` | the **old** order | qty removed | 0 | the **new** order (participant, cl_id, order_id); `other_leaves` 0 | — |
| `EXPIRED` | the order | qty expired | 0 | — | `IOC_REMAINDER` / `SELF_TRADE` |

A maker's depletion is reported only inside the `TRADE`; there is no separate maker fill event, so
a ledger cannot double-count it.

## 8. Edge cases

| Situation | Result |
|---|---|
| IOC or market order fully filled | `ACK`, `TRADE`… — no `EXPIRED` |
| GTC order fully filled | `ACK`, `TRADE`… — no `RESTED` |
| Market order, opposite side empty | `ACK`, `EXPIRED(IOC_REMAINDER)` for the full qty |
| IOC limit that does not cross | `ACK`, `EXPIRED(IOC_REMAINDER)` |
| First maker is the taker's own order | `ACK`, `EXPIRED(SELF_TRADE)` for the full qty; nothing rests |
| Own order behind another participant's order at the best level | trade with the other order first, then `EXPIRED(SELF_TRADE)` |
| Post-only would cross only the participant's own order | still `POST_ONLY_WOULD_CROSS` (the check is on price, not owner) |
| Replace to a crossing price | `REPLACED`, `ACK`, `TRADE`…; the new order may self-trade-expire, and the old order is already gone |
| Replace rejected for any reason | old order untouched; `new_cl_id` consumed unless the reject is `INVALID_PARTICIPANT` or `DUPLICATE_CL_ID` |
| Cancel/Reduce/Replace of a filled, cancelled or replaced order | `UNKNOWN_ORDER` |
| Cancel of another participant's client ID | `UNKNOWN_ORDER` |
| Reduce to the same or a larger qty | `REDUCE_NOT_SMALLER` |
| Reduce to a negative qty | `INVALID_QTY` |
| Book holds `max_live_orders`, a crossing GTC order arrives | `ORDER_CAPACITY`, even if it would fully fill (conservative preflight) |
| Book holds `max_live_orders`, a Replace arrives | allowed: the old order's slot is freed first |
| `cl_id` (or `new_cl_id`) is 0 | always `DUPLICATE_CL_ID`: every mark starts at 0, and an ID must be greater than the mark |
| Command with `seq` gap or repeat | `SequenceError`; no event; replay stops |

## 9. Invariants (checked after every command in tests)

1. Every live order appears exactly once in its price FIFO and exactly once in the ID index.
2. Every live order has `leaves > 0`; every level total equals the sum of its orders' leaves and is
   positive.
3. After every command the book is not crossed: best bid < best ask.
4. For every accepted order: `ACK qty = filled + reduced + cancelled/replaced/expired + resting`.
   A replacement's new order is a new lineage.
5. A `REJECT` never changes liquidity; a rejected command may only move its participant's
   client-ID mark.
6. Event sequences are contiguous; command sequences are contiguous; exchange order IDs are
   contiguous in ACK order.

## 10. Determinism, hashing, and randomness

**Canonical encoding** (spec fix F5). Hashes are FNV-1a-64 (offset basis `0xcbf29ce484222325`,
prime `0x100000001b3`) over this byte encoding, where integers are fixed width and **little-endian**,
signed values are two's complement, `bool` is one byte (0/1), and enums are their one-byte value:

- **Envelope:** `u64 seq, i64 exchange_time, u8 kind`, then by kind
  - NEW: `u32 participant, u64 cl_id, u8 side, u8 type, u8 tif, u8 post_only, i64 price, i64 qty`
  - CXL: `u32 participant, u64 cl_id`
  - RED: `u32 participant, u64 cl_id, i64 new_leaves`
  - RPL: `u32 participant, u64 orig_cl_id, u64 new_cl_id, u8 post_only, i64 price, i64 qty`
- **Event:** every field in declaration order: `u64 event_seq, u64 cmd_seq, u8 type, u8 cmd,
  u32 participant, u64 cl_id, u64 order_id, u8 side, i64 price, i64 qty, i64 leaves,
  u32 other_participant, u64 other_cl_id, u64 other_order_id, i64 other_leaves, u8 reason, u8 reject`
- **Snapshot:** `u32 format_version, u64 last_seq, u64 last_event_seq, u64 last_order_id`,
  `u32 n` then `n × (u32 participant, u64 high_water)` in ascending participant order (non-zero
  marks only), then bids (best first) then asks (best first), each as `u32 n_levels` then per level
  `i64 price, u32 n_orders` then per order in FIFO order `u64 order_id, u32 participant, u64 cl_id,
  i64 leaves`.
- Stream hashes are the hash of the concatenated record encodings.

The snapshot contains no addresses, pool slot numbers, wall-clock times or hash-map iteration order.
`scripts/canonical_hash.py` implements the encoding independently; `ctest` checks the C++ and
Python results against `fixtures/golden_hashes.txt`.

**Randomness** (spec fix F4). Workloads come from xoshiro256\*\* seeded through SplitMix64, with
integer-only distributions (`uniform_below` by rejection sampling, `uniform_int`, `bernoulli`,
`weighted_index`). No `std::*_distribution`, whose output differs between libc++ and libstdc++, and
no `std::log`/`std::exp` in generators, since libm results differ in the last bit across platforms.
The build sets `-ffp-contract=off` so that any floating-point code that does exist cannot be fused
into FMA instructions differently on arm64 and x86-64. Pinned output sequences in
`tests/unit/test_rng.cpp` are the cross-platform contract.

## 11. Simulator contract

The simulator (`include/lob/sim/`, `lob_simulate`) drives one matching engine with simulated
participants on a virtual clock. Everything below holds for every engine; the run is a function of
the configuration alone.

### 11.1 Clock and scheduling

- Virtual time is an integer nanosecond clock, never mixed with a physical clock.
- Everything that happens is a scheduled item, processed in `(time_ns, phase, insertion order)`.
  The phases at one instant are: **arrivals** at the exchange, then **deliveries** (market data and
  execution reports) to participants, then **callbacks** (timers, the emergency stop, the end of
  trading).
- A participant acts only inside a delivery or a callback, and anything it sends arrives at least
  1 ns later; a timer must be set for a time after now. Nothing reacts in the instant it happens.

### 11.2 Sessions and delays

Each participant has three one-way channels with its own delays (`Latency`): orders to the
exchange, market data from it, execution reports from it. A delay is fixed, or fixed plus a seeded
jitter drawn uniformly from `[0, jitter_ns]`.

- **Orders (per-session FIFO, spec fix F2):** `arrival_i = max(send_i + delay + jitter_i,
  arrival_{i-1} + 1 ns)`. Jitter delays messages but never reorders them, so a cancel never
  overtakes the order it cancels.
- **Market data and reports:** `delivery_i = max(exchange_time + delay + jitter_i,
  delivery_{i-1})`; equal times keep insertion order, so a command's reports arrive together and
  in engine order. The two channels are independent: a participant may see a trade in the feed
  before or after its own fill report, as on a real venue.

### 11.3 The exchange step

On each arrival the exchange assigns the next sequence number, stamps the arrival time as
`exchange_time`, applies the command, and appends it to the journal (so `lob_recover` can rebuild
the run). Then it:

1. routes every event as an execution report: a `TRADE` to both the taker (`participant`) and the
   maker (`other_participant`), every other event to `participant`;
2. publishes the command's L3 feed batch (11.4) to every subscriber;
3. records the ground truth: each participant's position and cash at the moment of each fill
   (the *truth ledger*), the quantity each has resting, and the mid after the command.

### 11.4 L3 market data (gate A9)

The feed is anonymous and order by order. Each batch carries the command's `seq` and time, and
consecutive `feed_seq` numbers:

| Event | Message | Fields |
|---|---|---|
| `RESTED` | `Add` | order ID, side, price, quantity |
| `TRADE` | `Execute` | the **maker's** order ID, side and leaves; fill price and quantity |
| `REDUCED` | `Reduce` | order ID, quantity removed, leaves |
| `CANCELLED`, `REPLACED` | `Delete` | order ID, quantity removed (leaves 0) |
| `ACK`, `REJECT`, `EXPIRED` | none | they never change the book |

A client book (`FeedBook`) applies batches strictly: a sequence gap, an unknown order, a side or
price that differs, or leaves that do not add up is an error. **Gate A9:** with `check_feed`, an
exchange-side client book applies every batch and must equal the engine's snapshot (every price
level, the FIFO order of order IDs, and every order's leaves) after every command.

### 11.5 Participants

Participant 1 is the strategy. After it come the background traders, the informed traders, and
the invalid-command sender, in that order. Each draws randomness only from its own generator,
seeded from the run seed and its participant ID.

- **Fair value:** a hidden integer random walk, stepping every `step_ns` by one tick (with
  `move_per_mille` chance) or by `jump_ticks` (with `jump_per_mille`), kept inside the band. An
  agent can read the value *now*; nothing can read a future value.
- **Background traders** rest GTC limits at `fair ∓ (spread + U[0, depth])`, cancel and replace
  their own resting orders, and send market orders on a random side, with configurable weights,
  sizes, an order cap, and periodic bursts. They choose cancel and replace targets from their own
  delivered reports (a generator-side live-order model), so a target can have filled unseen, and
  the exchange then rejects the command (`UNKNOWN_ORDER`): a natural race.
- **Informed traders** see the fair value at once and the book after their feed delay. When the
  best ask is at least `threshold` below fair value they buy with a limit IOC at `fair -
  threshold` (sells are symmetric), at most once per `interval_ns`. They are what makes a slow
  quote lose money.
- **The invalid-command sender** sends only commands the engine must reject (unknown cancels,
  reduces and replaces, reused client IDs, zero or oversized quantities, prices outside the band,
  market orders that are not IOC). Every one is rejected; the tests check it.

### 11.6 Strategies and the risk gateway

A strategy sees its client book (rebuilt from its delayed feed), its own delivered reports, the
ledger of its delivered fills, and its gateway; never the fair value or the exchange's book. Every
command goes through the gateway first. A refusal is returned at once, locally, and nothing is
sent. On each delivery the host updates the gateway, then marks the ledger, then calls the
strategy.

The gateway checks maximum order size, the number of tracked orders, a price collar around the
observed mid (exact at a half-tick mid), and inventory with the worst case of every outstanding
order. An admitted order **reserves** its quantity on its side:

    buy:  known_position + reserved_buy  + qty <= max_position
    sell: known_position - reserved_sell - qty >= -max_position

A reservation shrinks **only on a definitive report**: a fill (the quantity moves into the known
position), an expiry, a reduce, a cancel, a replace (for the old order), or a reject. Sending a
cancel releases nothing, because the order can still fill until its `CANCELLED` arrives. A replace
reserves the new order while the old one stays reserved, because the old order can fill before
the replace arrives and the new one can fill after.

**The guarantee, checked after every command and every strategy callback:**

    true_position + resting_buys  + buys_in_flight  <= known_position + reserved_buy  <= max
    true_position - resting_sells - sells_in_flight >= known_position - reserved_sell >= -max

where the left side is the exchange's ground truth (every fill made, even if unreported). After the
drain the reservations equal the strategy's resting orders exactly. *Can a delayed cancel
acknowledgement release risk too early?* No: nothing is released until the report arrives, and a
gateway that released on sending would break the inequality at the next fill (a test and a mutant
show it).

The **emergency stop** stops the gateway (only cancels, and IOC orders that reduce the position,
pass) and cancels every tracked order. The cancels take their order delay to arrive, so fills
already in flight still land: the result reports the true position at the stop, the fills after
it, and the largest position afterwards.

### 11.7 The market maker

The default strategy quotes one order per side around the market mid `m`, which excludes its own
quotes. With inventory `q`, half-spread `h` and skew `k` (in milliticks per lot):

    bid = floor(m - h - k q)        ask = ceil(m + h - k q)

computed exactly in 1/2000 tick. Each side's size is `min(quote_qty, inventory_cap ∓ q)`; at the
cap that side is withdrawn. Each side moves through Idle → PendingNew → Live → PendingReplace or
PendingCancel, and client order IDs version the quotes, so a late report about an older quote is
ignored. It requotes (by `Replace`, post-only) only when a target price or size changes or after a
fill, at most once per `throttle_ns`. If the gateway refuses a replace, it cancels and quotes again
from Idle; if it refuses a new quote, that side waits until the inventory changes.

### 11.8 Ledger and P&L

Cash is an integer in currency subunits: a fill of `q` lots at `p` ticks moves `p × q ×
tick_value`, checked for overflow, and a declared fee (`per_fill` plus `per_lot × q`) is charged on
every fill. A `TRADE` is booked once per participant, on its own side. Realized P&L closes
positions first in, first out, before fees. Equity is `cash + position × mid`; a mid can be half a
tick, so equity is kept in half subunits and prints exactly (`-12.5`). The mark is the last mid the
strategy observed with both sides; if its book lacks a side at the end, the mark is the last valid
one and is labelled stale. Drawdown is measured on every delivery.

From the exchange's ground truth the result also reports **spread capture** (each fill against
the true mid just before it) and **markouts** 1, 10 and 100 ms later, against the true mid and
against the hidden fair value, counting only fills whose horizon ended before the run did.

**Reconciliation:** after the drain, every participant's delivered ledger must equal its truth
ledger (position, cash, fees, realized, volume, fills). A difference is an error.

### 11.9 End of the run

At `duration_ns` trading ends: agents stop starting activity, and the strategy's gateway stops and
cancels everything outstanding. In-flight messages then drain for up to `drain_ns`. The terminal
inventory is never liquidated by invention:

- `mark_to_market`: kept, and valued at the mark, labelled as a mark, not a realized result;
- `flatten`: once every order is definitively closed, market IOC orders (at most the gateway's
  order size each) close the position; if the book runs out, the residual is reported.

A run that does not drain in time is reported (`drained = false`), and reconciliation is skipped.

### 11.10 Determinism (gate A10) and configuration

No floating point, no wall clock, no unordered iteration that reaches an output, and every tie
broken by insertion order: the same configuration gives the same journal, events, feed, ledgers
and `sim_hash` on macOS and Linux, in every build type, and on every engine (all three are pinned
by a test). Configuration files are a strict JSON subset: objects, integers, strings and booleans
only (no floats); unknown or duplicate keys, trailing commas, `null`, arrays and `\u` escapes are
refused with their line and column; every key is optional; the result must pass `validate()`.
The canonical form (`to_json`, written as `config.json`) lists every key, and its FNV-1a hash
identifies the workload.

## 12. Golden trace (spec section 04)

Participants A–E are IDs 1–5; client IDs keep the spec's order numbers, which here also equal the
exchange order IDs. Instrument band 1–10000.

| seq | Command | Events | Asks at 101 afterwards (FIFO, `order:leaves`) |
|---|---|---|---|
| 1 | A sells 5 @ 101 GTC (cl 1) | `ACK` #1, `RESTED` 5 | `1:5` |
| 2 | B sells 4 @ 101 GTC (cl 2) | `ACK` #2, `RESTED` 4 | `1:5, 2:4` |
| 3 | C buys 7 @ 102 IOC (cl 3) | `ACK` #3; `TRADE` 5 @ 101 vs #1 (taker leaves 2, maker 0); `TRADE` 2 @ 101 vs #2 (taker 0, maker 2) | `2:2` |
| 4 | B reduces cl 2 to 1 | `REDUCED` qty 1, leaves 1 (priority kept) | `2:1` |
| 5 | D sells 3 @ 101 GTC (cl 4) | `ACK` #4, `RESTED` 3 | `2:1, 4:3` |
| 6 | B replaces cl 2 → cl 5, 2 @ 101 | `REPLACED` #2 (qty 1) → #5; `ACK` #5; `RESTED` 2 | `4:3, 5:2` |
| 7 | E buys 4 market IOC (cl 6) | `ACK` #6; `TRADE` 3 @ 101 vs #4 (taker 1, maker 0); `TRADE` 1 @ 101 vs #5 (taker 0, maker 1) | `5:1` |

Bids are empty throughout. Final state: `last_seq 7, last_event_seq 16, last_order_id 6`, marks
`{1:1, 2:5, 3:3, 4:4, 5:6}`. The exact 16 events are in `fixtures/expected_events.csv`; the
pinned hashes are in `fixtures/golden_hashes.txt`.

## 13. Deviations from spec v1.0

| Spec v1.0 | This project | Why |
|---|---|---|
| One global, sender-chosen, increasing `OrderId`; cancel/reduce/replace by it | Per-participant client IDs plus exchange-assigned order IDs (F1) | The global rule breaks when participants with different latencies interleave |
| Non-increasing ID stops strict replay | `REJECT(DUPLICATE_CL_ID)`; only `seq` gaps are fatal | One participant's bug must not halt the venue; still fully deterministic |
| "Unauthorized cancel/reduce/replace" reject | Impossible by construction; reported as `UNKNOWN_ORDER` | Each participant addresses only its own ID space |
| Event list has no `RESTED` | `RESTED` event added (F3) | The spec's report-ordering rule requires it |
| Hash function unspecified | FNV-1a-64 over the encoding in section 10 (F5) | Must be identical on every platform and documented |
| Jitter ordering unspecified | Per-session FIFO delivery (F2) | Otherwise a cancel can overtake its order |
| Random distributions "may vary" | Own integer-only RNG and distributions; `-ffp-contract=off` (F4) | Identical workloads on macOS (dev) and Linux (CI) |
| `enum { Buy, Sell }` starting at 0; `bool is_market` | Enums start at 1 with 0 = unset; `OrderType` enum | Zero-initialised fields are visibly "not set"; clearer types |
| — | Price band and `QTY_TOO_LARGE` | Real venue rule; makes overflow impossible by construction; bounds the ladder engine |
| — | Post-only flag on NEW and RPL | The market maker's requotes must never take liquidity by accident |
| Virtual `IBook` interface | `OrderBook` concept; tools select an engine by name and call a template over it | No virtual dispatch anywhere, so engines are measured on equal terms |

## 14. Journals, snapshots and recovery

A run can be journaled and snapshotted, and after a crash rebuilt from the latest snapshot plus
the journal records after it. The rebuilt engine continues exactly as the uninterrupted run would
have: same events, same state hash (gate LOB-A6).

### Configuration limits

A journal or snapshot carries the whole `EngineConfig`, and a reader allocates from it, so the
capacity has hard upper limits on top of section 5's rules: `max_live_orders` and
`max_price_levels` at most 2^24, `max_participants` at most 2^16. A file asking for more is
rejected before anything is allocated. Header lines:

```
#instrument,symbol=GOLDEN,min_price=1,max_price=10000,max_order_qty=1000000,tick_value=1,lot_multiplier=1
#capacity,max_live_orders=100000,max_price_levels=10000,max_participants=1024
```

### Journal

```
#lob-journal,v1
#instrument,symbol=GOLDEN,min_price=1,max_price=10000,max_order_qty=1000000,tick_value=1,lot_multiplier=1
#capacity,max_live_orders=100000,max_price_levels=10000,max_participants=1024
#origin,seed=0,generator_hash=0x0000000000000000
seq,time_ns,cmd,participant,cl_id,orig_cl_id,side,type,tif,post_only,price,qty,checksum
1,1000,NEW,1,1,,S,LMT,GTC,0,101,5,0x1c3031047cb7c2c5
2,2000,NEW,2,2,,S,LMT,GTC,0,101,4,0xa76fcfa68e2047a4
```

- **Write-ahead.** Each command is appended and flushed *before* the engine applies it. If the
  record cannot be written the run stops with an output error and the command is not applied, so
  every state the engine ever reached is reproducible from the journal.
- **`#origin`** records the workload generator's seed and configuration hash (both 0 when the
  commands came from a file), so a journal says where its commands came from.
- **Checksum chain.** Record *i*'s checksum is FNV-1a-64 over record *i−1*'s checksum (as a
  little-endian `u64`) followed by the record's text up to, not including, `,checksum`. The chain
  starts from the FNV-1a-64 of the five header lines, each followed by `\n`. One damaged byte breaks
  exactly one record's checksum; a record copied from another journal, or a changed header, breaks
  the chain. FNV detects accidents, not tampering.
- **Sequences** must be contiguous. The first record may have any `seq` ≥ 1, so a journal can be a
  segment that starts after a snapshot. A gap, or a first record with `seq` 0, is always an error.
- `hex` values are always `0x` followed by exactly 16 lowercase hex digits.

### Snapshot file

```
#lob-snapshot,v1
#instrument,symbol=GOLDEN,min_price=1,max_price=10000,max_order_qty=1000000,tick_value=1,lot_multiplier=1
#capacity,max_live_orders=100000,max_price_levels=10000,max_participants=1024
#state,last_seq=7,last_event_seq=16,last_order_id=6
record,side,price,order_id,participant,cl_id,leaves
MARK,,,,1,1,
MARK,,,,2,5,
MARK,,,,3,3,
MARK,,,,4,4,
MARK,,,,5,6,
ORDER,S,101,5,2,5,1
#end,state_hash=0x57df9149cfe63eb2,checksum=0x931da02c6b667ecd
```

- It is section 10's canonical snapshot written as text. `MARK` rows are the non-zero client-ID
  high-water marks in ascending participant order, so a client ID consumed before a restart is
  still refused after it. `ORDER` rows are bids best first, then asks best first, FIFO order within
  a level; priority survives the restart.
- **Trailer.** `state_hash` is section 10's hash of the state, the number to compare across a
  restart. `checksum` is FNV-1a-64 over every line before the trailer, each followed by `\n`. A
  missing trailer means a truncated file; data after it, any changed byte, or a `state_hash` that
  does not match the rows is an error.
- **Validation.** A well-formed file must also describe a state the engine could have reached, or
  it is refused with `invalid snapshot: ...`: counters at most 2^63−1;
  `last_order_id ≤ last_event_seq` and `last_seq ≤ last_event_seq`, with an empty state when
  `last_seq` is 0; marks for valid participants, strictly ascending, non-zero; levels inside the
  price band, strictly best first and non-empty; order IDs unique, in `1..last_order_id` and
  increasing along each FIFO; each order's participant valid and its `cl_id` in `1..` that
  participant's mark; `(participant, cl_id)` unique; leaves in `1..max_order_qty`; capacity
  respected; book not crossed. Engines restore only through this check.
- **Atomic save.** A snapshot is written to `<name>.tmp` and renamed over `<name>`, so a reader
  sees the old file or the new one, never half of one. There is no `fsync`; see
  `docs/limitations.md`.
- `lob_replay --snapshot-dir D --snapshot-every N` writes `D/snapshot-<seq>.csv` (`seq` zero-padded
  to 12 digits, so names sort by sequence) after every command whose `seq` is a multiple of `N`, and
  after the last command.

### Recovery

`lob_recover JOURNAL [--snapshot FILE]`:

1. Read the journal header, and the snapshot if given. A snapshot whose configuration differs from
   the journal's is refused.
2. Restore the engine from the snapshot (or start empty) and read the journal from its start. Every
   record's checksum is verified, including those at or before the snapshot's `last_seq`, which
   are skipped, not applied.
3. The first applied record must be `last_seq + 1`. A journal that ends before the snapshot
   ("the journal ends at seq L, before the snapshot's seq S") or continues after a gap ("the
   snapshot ends at seq S but the journal continues at seq F") is refused.
4. Apply the rest. With `--expect`, the expected events at or before the snapshot's
   `last_event_seq` are skipped and the rest must match exactly.

**Torn final record.** A crash during an append can leave the last line unterminated, cut short or
followed by garbage (for example a zero-filled block). By default `lob_recover` drops such a line
and reports it (line, byte offset, bytes discarded, reason); everything before it is recovered.
`--strict` treats it as an error instead. Only a line that could be one interrupted append is
dropped:

| Damage | Default | `--strict` |
|---|---|---|
| Last line unterminated, malformed, or failing its checksum, with fewer than 13 commas | dropped and reported | error |
| Last line longer than 4096 bytes | dropped and reported | error |
| A damaged line followed by more lines | error: `not a torn final record: more records follow` | error |
| A damaged line with 13 or more commas (two records merged by a lost newline) | error: `not a torn final record: the line has more columns than one record` | error |
| Sequence gap, or a first record with `seq` 0 | error | error |

Dropping anything more would silently lose commands that were completely written and may already
have been acknowledged.

**Exit codes** of `lob_replay` and `lob_recover`: 0 ok, 1 events differ from `--expect`, 2 usage
error, 3 input error (malformed, invalid or inconsistent input; the message names the file, line
and byte), 4 output error (an events, journal or snapshot file could not be written),
5 invariant violated (`--check-invariants`), 6 internal error.
