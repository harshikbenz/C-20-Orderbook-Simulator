#pragma once

// Canonical book state (docs/semantics.md section 10). It contains only what determines future
// behaviour, in a fixed order: no pointers, pool slot numbers, or hash-map iteration order. Two
// engines are equivalent at a point in the stream if and only if their snapshots are equal.

#include <cstdint>
#include <vector>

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

}  // namespace lob
