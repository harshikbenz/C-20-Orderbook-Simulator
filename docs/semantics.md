# Matching semantics — the contract

This document is the authority for what every engine (reference, pooled, ladder) must do. The
golden fixtures in `fixtures/` and every differential test check against it. Where it departs from
the original spec (v1.0, 6 Dec 2026), section 13 lists the change and the reason.

Status: Phase 0. Types, codecs, hashing and fixtures are implemented; the matching rules below are
implemented in Phase 1.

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

Both formats are strict: wrong magic, wrong version, a missing or unknown header key, a wrong
column header, a wrong column count, a non-integer, an out-of-range number, a value in a column that
must be empty, a blank line, a line over 4096 bytes, or a **last line without its newline** (a
truncated write) all raise `CodecError` naming the line and column. Nothing is ever skipped.
Writers emit the canonical form, so read → write reproduces a file byte for byte.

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

Journals (Phase 2) reuse the command format and add a per-row checksum column.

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

## 11. Simulator delivery rules (Phase 4 preview)

- Virtual time is an integer nanosecond clock; it is never mixed with the benchmark's physical clock.
- Events are scheduled by `(time_ns, phase, insertion_seq)`; at equal time: exchange arrivals, then
  report deliveries, then strategy callbacks. A strategy-generated arrival is at least 1 ns later.
- **Per-session FIFO (spec fix F2).** Each participant's messages travel over one ordered session,
  like a TCP connection: `arrival_i = max(send_i + latency_i, arrival_{i-1} + 1 ns)`. Jitter can
  delay messages but never reorders them, so a cancel can never overtake the order it cancels.
- The strategy sees the market only through the delayed public feed and its own delayed reports.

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
