#include "lob/snapshot.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "lob/validation.hpp"

namespace lob {
namespace {

using Problem = std::optional<std::string>;

std::string at(Side side, Price price) {
  return std::string(side == Side::Buy ? "bid" : "ask") + " level " + std::to_string(price) + ": ";
}

class SnapshotChecker {
 public:
  SnapshotChecker(const Snapshot& snapshot, const EngineConfig& config)
      : s_(&snapshot), config_(&config) {}

  Problem run() {
    if (s_->format_version != Snapshot::kFormatVersion) {
      return "unsupported snapshot format version " + std::to_string(s_->format_version);
    }
    if (auto problem = check_counters()) return problem;
    if (auto problem = check_marks()) return problem;
    if (s_->bids.size() + s_->asks.size() > config_->capacity.max_price_levels) {
      return std::string("more price levels than max_price_levels");
    }
    if (auto problem = check_side(Side::Buy, s_->bids)) return problem;
    if (auto problem = check_side(Side::Sell, s_->asks)) return problem;
    if (!s_->bids.empty() && !s_->asks.empty() &&
        s_->bids.front().price >= s_->asks.front().price) {
      return std::string("book is crossed: best bid ") + std::to_string(s_->bids.front().price) +
             " >= best ask " + std::to_string(s_->asks.front().price);
    }
    return check_unique();
  }

 private:
  [[nodiscard]] Problem check_counters() const {
    if (s_->last_seq > kMaxCounter || s_->last_event_seq > kMaxCounter ||
        s_->last_order_id > kMaxCounter) {
      return std::string("a counter exceeds 2^63 - 1");
    }
    // Every applied command emits at least one event, and every order ID is assigned by an ACK.
    if (s_->last_event_seq < s_->last_seq) return std::string("last_event_seq < last_seq");
    if (s_->last_order_id > s_->last_event_seq)
      return std::string("last_order_id > last_event_seq");
    const bool empty = s_->client_id_marks.empty() && s_->bids.empty() && s_->asks.empty();
    if (s_->last_seq == 0 && (s_->last_event_seq != 0 || !empty)) {
      return std::string("state present although no command was applied (last_seq 0)");
    }
    return std::nullopt;
  }

  [[nodiscard]] Problem check_marks() const {
    if (s_->client_id_marks.size() > config_->capacity.max_participants) {
      return std::string("more client-ID marks than participants");
    }
    ParticipantId previous = 0;
    for (const ClientIdMark& mark : s_->client_id_marks) {
      const std::string who = "client-ID mark for participant " + std::to_string(mark.participant);
      if (!is_valid_participant(mark.participant, config_->capacity)) {
        return who + ": invalid participant";
      }
      if (mark.participant <= previous) return who + ": not in ascending participant order";
      if (mark.high_water == 0) return who + ": zero (zero marks are omitted)";
      previous = mark.participant;
    }
    return std::nullopt;
  }

  // The highest client ID `participant` has consumed (0 if none).
  [[nodiscard]] ClientOrderId mark_of(ParticipantId participant) const {
    const auto it =
        std::ranges::lower_bound(s_->client_id_marks, participant, {}, &ClientIdMark::participant);
    return it != s_->client_id_marks.end() && it->participant == participant ? it->high_water : 0;
  }

  [[nodiscard]] Problem check_side(Side side, std::span<const LevelEntry> levels) {
    const InstrumentConfig& inst = config_->instrument;
    for (std::size_t i = 0; i < levels.size(); ++i) {
      const LevelEntry& level = levels[i];
      const std::string where = at(side, level.price);
      if (level.price < inst.min_price || level.price > inst.max_price) {
        return where + "price outside the band";
      }
      // Bids best (highest) first, asks best (lowest) first; equal prices would be one level.
      if (i > 0 && (side == Side::Buy ? level.price >= levels[i - 1].price
                                      : level.price <= levels[i - 1].price)) {
        return where + "levels not in strict best-first price order";
      }
      if (level.orders.empty()) return where + "empty level";
      if (level.orders.size() > config_->capacity.max_live_orders - orders_seen_) {
        return std::string("more orders than max_live_orders");
      }
      OrderId previous = 0;
      for (const OrderEntry& order : level.orders) {
        if (auto problem = check_order(order, previous)) return where + *problem;
        previous = order.order_id;
        order_ids_.push_back(order.order_id);
        client_ids_.emplace_back(order.participant, order.cl_id);
      }
      orders_seen_ += level.orders.size();
    }
    return std::nullopt;
  }

  [[nodiscard]] Problem check_order(const OrderEntry& order, OrderId previous) const {
    const std::string who = "order " + std::to_string(order.order_id) + ": ";
    if (order.order_id == 0 || order.order_id > s_->last_order_id) {
      return who + "order ID outside 1..last_order_id";
    }
    // Arrival order: an order rests when it is ACKed, and keeps its place only while it lives.
    if (order.order_id <= previous) return who + "FIFO not in arrival (order ID) order";
    if (!is_valid_participant(order.participant, config_->capacity)) {
      return who + "invalid participant";
    }
    if (order.cl_id == 0 || order.cl_id > mark_of(order.participant)) {
      return who + "client ID above its participant's consumed mark";
    }
    if (order.leaves <= 0 || order.leaves > config_->instrument.max_order_qty) {
      return who + "leaves outside 1..max_order_qty";
    }
    return std::nullopt;
  }

  [[nodiscard]] Problem check_unique() {
    std::ranges::sort(order_ids_);
    if (std::ranges::adjacent_find(order_ids_) != order_ids_.end()) {
      return std::string("an order ID appears twice");
    }
    std::ranges::sort(client_ids_);
    if (std::ranges::adjacent_find(client_ids_) != client_ids_.end()) {
      return std::string("a (participant, client ID) pair appears twice");
    }
    return std::nullopt;
  }

  const Snapshot* s_;
  const EngineConfig* config_;
  std::size_t orders_seen_ = 0;
  std::vector<OrderId> order_ids_;
  std::vector<std::pair<ParticipantId, ClientOrderId>> client_ids_;
};

}  // namespace

std::optional<std::string> validate(const Snapshot& snapshot, const EngineConfig& config) {
  if (auto problem = validate(config)) return "invalid configuration: " + *problem;
  return SnapshotChecker(snapshot, config).run();
}

}  // namespace lob
