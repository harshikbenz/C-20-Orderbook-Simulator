#!/usr/bin/env python3
"""Independent implementation of the canonical encoding in docs/semantics.md section 10.

Reads a command fixture and its expected event stream, then computes:
  commands     FNV-1a-64 of the command stream (workload hash)
  events       FNV-1a-64 of the event stream
  final_state  FNV-1a-64 of the book snapshot rebuilt *from the events alone*

The C++ code computes the same three values its own way; tests compare both against
fixtures/golden_hashes.txt. Two implementations agreeing is the evidence that the documented
encoding is the one actually implemented.

Usage:
  canonical_hash.py FIXTURE_DIR            print the hashes
  canonical_hash.py --check FIXTURE_DIR    compare with FIXTURE_DIR/golden_hashes.txt (exit 1 on
                                           mismatch)

Limitation: client-ID high-water marks are taken as the maximum new client ID per participant,
which equals the engine's mark for streams without invalid participant IDs (true of the fixtures).
"""

import argparse
import pathlib
import sys

FNV_OFFSET = 0xCBF29CE484222325
FNV_PRIME = 0x100000001B3
MASK64 = (1 << 64) - 1

SIDE = {"": 0, "B": 1, "S": 2}
ORDER_TYPE = {"": 0, "LMT": 1, "MKT": 2}
TIF = {"": 0, "GTC": 1, "IOC": 2}
CMD = {"NEW": 1, "CXL": 2, "RED": 3, "RPL": 4}
EVENT_TYPE = {"ACK": 1, "REJECT": 2, "TRADE": 3, "RESTED": 4, "CANCELLED": 5, "REDUCED": 6,
              "REPLACED": 7, "EXPIRED": 8}
REASON = {"": 0, "USER_CANCEL": 1, "REDUCED_TO_ZERO": 2, "IOC_REMAINDER": 3, "SELF_TRADE": 4}
REJECT = {"": 0, "INVALID_PARTICIPANT": 1, "DUPLICATE_CL_ID": 2, "INVALID_SIDE": 3,
          "INVALID_ORDER_TYPE": 4, "UNSUPPORTED_TIF": 5, "MARKET_NOT_IOC": 6, "INVALID_PRICE": 7,
          "PRICE_OUT_OF_BAND": 8, "INVALID_QTY": 9, "QTY_TOO_LARGE": 10,
          "POST_ONLY_NOT_ALLOWED": 11, "POST_ONLY_WOULD_CROSS": 12, "UNKNOWN_ORDER": 13,
          "REDUCE_NOT_SMALLER": 14, "ORDER_CAPACITY": 15, "LEVEL_CAPACITY": 16}
SNAPSHOT_FORMAT_VERSION = 1


class Fnv:
    def __init__(self):
        self.h = FNV_OFFSET

    def _bytes(self, data):
        for b in data:
            self.h = ((self.h ^ b) * FNV_PRIME) & MASK64

    def u8(self, v):
        self._bytes(v.to_bytes(1, "little"))

    def u32(self, v):
        self._bytes(v.to_bytes(4, "little"))

    def u64(self, v):
        self._bytes(v.to_bytes(8, "little"))

    def i64(self, v):
        self._bytes(v.to_bytes(8, "little", signed=True))


def data_rows(path, header_lines):
    lines = path.read_text().split("\n")
    assert lines[-1] == "", f"{path}: missing final newline"
    return [line.split(",") for line in lines[header_lines:-1]]


def hash_commands(rows):
    h = Fnv()
    for (seq, time_ns, cmd, participant, cl_id, orig_cl_id, side, otype, tif, post_only, price,
         qty) in rows:
        h.u64(int(seq))
        h.i64(int(time_ns))
        h.u8(CMD[cmd])
        h.u32(int(participant))
        if cmd == "NEW":
            h.u64(int(cl_id))
            h.u8(SIDE[side])
            h.u8(ORDER_TYPE[otype])
            h.u8(TIF[tif])
            h.u8(int(post_only))
            h.i64(int(price))
            h.i64(int(qty))
        elif cmd == "CXL":
            h.u64(int(cl_id))
        elif cmd == "RED":
            h.u64(int(cl_id))
            h.i64(int(qty))
        elif cmd == "RPL":
            h.u64(int(orig_cl_id))
            h.u64(int(cl_id))
            h.u8(int(post_only))
            h.i64(int(price))
            h.i64(int(qty))
    return h.h


def hash_events(rows):
    h = Fnv()
    for r in rows:
        h.u64(int(r[0]))
        h.u64(int(r[1]))
        h.u8(EVENT_TYPE[r[2]])
        h.u8(CMD[r[3]])
        h.u32(int(r[4]))
        h.u64(int(r[5]))
        h.u64(int(r[6]))
        h.u8(SIDE[r[7]])
        for v in r[8:11]:
            h.i64(int(v))
        h.u32(int(r[11]))
        h.u64(int(r[12]))
        h.u64(int(r[13]))
        h.i64(int(r[14]))
        h.u8(REASON[r[15]])
        h.u8(REJECT[r[16]])
    return h.h


def rebuild_state(command_rows, event_rows):
    """Replays the events onto an empty book (the same logic a market-data client uses)."""
    orders = {}  # order_id -> [side, price, participant, cl_id, leaves]
    levels = {"B": {}, "S": {}}  # side -> price -> [order_id, ...] in FIFO order

    def remove(order_id):
        side, price, *_ = orders.pop(order_id)
        fifo = levels[side][price]
        fifo.remove(order_id)
        if not fifo:
            del levels[side][price]

    last_order_id = 0
    for r in event_rows:
        etype = r[2]
        order_id, side, price, leaves = int(r[6]), r[7], int(r[8]), int(r[10])
        if etype == "ACK":
            last_order_id = max(last_order_id, order_id)
        elif etype == "RESTED":
            orders[order_id] = [side, price, int(r[4]), int(r[5]), leaves]
            levels[side].setdefault(price, []).append(order_id)
        elif etype == "TRADE":
            maker, maker_leaves = int(r[13]), int(r[14])
            assert orders[maker][4] - int(r[9]) == maker_leaves, f"maker leaves wrong in {r}"
            orders[maker][4] = maker_leaves
            if maker_leaves == 0:
                remove(maker)
        elif etype == "REDUCED":
            orders[order_id][4] = leaves
        elif etype in ("CANCELLED", "REPLACED"):
            remove(order_id)

    marks = {}
    for r in command_rows:
        participant = int(r[3])
        if r[2] in ("NEW", "RPL") and participant != 0:
            marks[participant] = max(marks.get(participant, 0), int(r[4]))

    h = Fnv()
    h.u32(SNAPSHOT_FORMAT_VERSION)
    h.u64(int(command_rows[-1][0]) if command_rows else 0)
    h.u64(int(event_rows[-1][0]) if event_rows else 0)
    h.u64(last_order_id)
    h.u32(len(marks))
    for participant in sorted(marks):
        h.u32(participant)
        h.u64(marks[participant])
    for side, best_first in (("B", True), ("S", False)):
        prices = sorted(levels[side], reverse=best_first)
        h.u32(len(prices))
        for price in prices:
            h.i64(price)
            h.u32(len(levels[side][price]))
            for order_id in levels[side][price]:
                _, _, participant, cl_id, leaves = orders[order_id]
                h.u64(order_id)
                h.u32(participant)
                h.u64(cl_id)
                h.i64(leaves)
    return h.h


def compute(fixture_dir):
    commands = data_rows(fixture_dir / "golden.csv", 3)
    events = data_rows(fixture_dir / "expected_events.csv", 2)
    return {
        "commands": hash_commands(commands),
        "events": hash_events(events),
        "final_state": rebuild_state(commands, events),
    }


def read_expected(path):
    expected = {}
    for line in path.read_text().splitlines():
        if line and not line.startswith("#"):
            key, value = line.split("=")
            expected[key] = int(value, 16)
    return expected


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("fixture_dir", type=pathlib.Path)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()

    actual = compute(args.fixture_dir)
    if not args.check:
        for key, value in actual.items():
            print(f"{key}=0x{value:016x}")
        return 0

    expected = read_expected(args.fixture_dir / "golden_hashes.txt")
    ok = True
    for key, value in actual.items():
        match = expected.get(key) == value
        ok &= match
        print(f"{'ok  ' if match else 'FAIL'} {key}: computed 0x{value:016x}, "
              f"expected 0x{expected.get(key, 0):016x}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
