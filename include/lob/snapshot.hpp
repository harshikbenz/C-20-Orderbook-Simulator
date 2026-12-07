#pragma once

// Canonical book state (docs/semantics.md section 10). It contains only what determines future
// behaviour, in a fixed order: no pointers, pool slot numbers, or hash-map iteration order. Two
// engines are equivalent at a point in the stream if and only if their snapshots are equal.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "lob/config.hpp"
#include "lob/types.hpp"

namespace lob {

struct OrderEntry {
  OrderId order_id{};
  ParticipantId participant{};
  ClientOrderId cl_id{};
  Qty leaves{};
  friend bool operator==(const OrderEntry&, const OrderEntry&) = default;
};

struct LevelEntry {
  Price price{};
  std::vector<OrderEntry> orders;  // FIFO: front has the highest time priority
  friend bool operator==(const LevelEntry&, const LevelEntry&) = default;
};

struct ClientIdMark {
  ParticipantId participant{};
  ClientOrderId high_water{};  // highest consumed client order ID
  friend bool operator==(const ClientIdMark&, const ClientIdMark&) = default;
};

struct Snapshot {
  static constexpr std::uint32_t kFormatVersion = 1;

  std::uint32_t format_version{kFormatVersion};
  Seq last_seq{};                             // last applied command sequence (0 = none)
  EventSeq last_event_seq{};                  // last emitted event sequence (0 = none)
  OrderId last_order_id{};                    // last exchange order ID assigned (0 = none)
  std::vector<ClientIdMark> client_id_marks;  // ascending participant; only non-zero marks
  std::vector<LevelEntry> bids;               // best (highest price) first
  std::vector<LevelEntry> asks;               // best (lowest price) first
  friend bool operator==(const Snapshot&, const Snapshot&) = default;
};

// Restored counters must not exceed this, so the engine's `+ 1` can never wrap. At one event per
// nanosecond, a run would take 292 years to get there.
inline constexpr std::uint64_t kMaxCounter = (std::uint64_t{1} << 63U) - 1;

// Checks that `snapshot` describes a book an engine could hold under `config`: the format
// version, counters, client-ID marks, price order and band, FIFO order, field ranges, unique
// order IDs and client IDs, capacity, and an uncrossed book (docs/semantics.md section 9).
// Returns the first problem, or nullopt. Every engine validates before restoring, so a damaged or
// hand-edited snapshot can never produce a book that breaks an invariant.
[[nodiscard]] std::optional<std::string> validate(const Snapshot& snapshot,
                                                  const EngineConfig& config);

}  // namespace lob
