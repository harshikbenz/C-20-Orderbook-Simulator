#pragma once

// Pre-trade risk for one participant: the gateway between a strategy and its order session.
//
// Every command is checked before it is sent: maximum order size, open-order count, a price
// collar around the observed mid, and inventory including the worst case of every outstanding
// order. An admitted order *reserves* its quantity on its side:
//
//   buy:  position + reserved_buy  + qty <= max_position
//   sell: position - reserved_sell - qty >= -max_position
//
// where position comes from delivered fills only. A reservation shrinks only on a definitive
// report: a fill (the quantity moves into the position), an expiry, a cancel, a reduce, a replace
// (for the old order), or a reject. Sending a cancel releases nothing: the order can still fill
// until the CANCELLED report says otherwise. A replace reserves its new order while the old one is
// still reserved, because the old order can fill before the replace arrives (the conservative
// rule for pending replacement exposure).
//
// The guarantee, checked after every exchange command in the simulator: the true worst-case
// exposure on each side (true position, plus true open orders, plus orders still in flight) never
// exceeds position + reservation as the gateway knows them, which never exceeds max_position.
//
// An emergency stop blocks new exposure. Cancels are still allowed, and so is an IOC order that
// only reduces the position (used to flatten at the end of a run).

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "lob/commands.hpp"
#include "lob/events.hpp"
#include "lob/types.hpp"

namespace lob::sim {

struct RiskLimits {
  Qty max_order_qty{50};
  std::uint32_t max_open_orders{4};  // tracked orders: sent or live, until a definitive report
  Price collar_ticks{50};            // limit price within this many ticks of the observed mid
  Qty max_position{100};             // |inventory| bound, including the worst case of open orders
  friend bool operator==(const RiskLimits&, const RiskLimits&) = default;
};

enum class RiskReject : std::uint8_t {
  None = 0,
  Stopped = 1,            // emergency stop: only cancels and reducing IOC orders pass
  OrderTooLarge = 2,      // qty > max_order_qty
  TooManyOpenOrders = 3,  // would exceed max_open_orders
  NoReferencePrice = 4,   // no mid observed yet, so the collar cannot be checked
  OutsideCollar = 5,      // limit price too far from the observed mid
  PositionLimit = 6,      // worst-case inventory would exceed max_position
  UnknownOrder = 7,       // cancel, reduce or replace of an order the gateway is not tracking
  AlreadyCancelling = 8,  // a cancel for this order is already in flight
};
inline constexpr std::size_t kRiskRejectCount = 9;

[[nodiscard]] std::string_view to_string(RiskReject reject) noexcept;

class RiskGateway {
 public:
  RiskGateway(ParticipantId participant, RiskLimits limits);

  // Checks a command about to be sent; if it passes, reserves its exposure and starts tracking
  // the order. `position` is the inventory from delivered fills; `mid_x2` is twice the observed
  // mid (bid + ask), if both sides have been seen.
  [[nodiscard]] RiskReject admit(const Command& command, Qty position,
                                 std::optional<std::int64_t> mid_x2);

  // Updates tracking from one of our delivered reports. The only place reservations shrink.
  void on_report(const Event& event);

  void stop() noexcept { stopped_ = true; }
  [[nodiscard]] bool stopped() const noexcept { return stopped_; }

  [[nodiscard]] Qty reserved(Side side) const noexcept;
  [[nodiscard]] std::size_t open_orders() const noexcept { return orders_.size(); }
  [[nodiscard]] bool tracking(ClientOrderId cl_id) const { return orders_.contains(cl_id); }
  // Tracked orders with no cancel in flight, ascending client ID: what an emergency stop cancels.
  [[nodiscard]] std::vector<ClientOrderId> cancellable() const;
  [[nodiscard]] const RiskLimits& limits() const noexcept { return limits_; }

  // Every reservation equals the sum of its tracked orders' open quantity, and none is negative.
  [[nodiscard]] std::optional<std::string> check() const;

 private:
  struct Tracked {
    Side side{};
    Qty open{};  // worst case still to fill: the order's quantity less what reports have removed
    bool cancelling = false;
  };

  RiskReject admit_new(const NewOrder& c, Qty position, std::optional<std::int64_t> mid_x2);
  RiskReject admit_replace(const Replace& c, Qty position, std::optional<std::int64_t> mid_x2);
  RiskReject admit_cancel(ClientOrderId cl_id);
  [[nodiscard]] RiskReject exposure(Side side, Qty qty, Qty position) const;
  [[nodiscard]] RiskReject collar(Price price, std::optional<std::int64_t> mid_x2) const;
  void track(ClientOrderId cl_id, Side side, Qty qty);
  void release(ClientOrderId cl_id, Qty qty);
  void forget(ClientOrderId cl_id);

  ParticipantId participant_;
  RiskLimits limits_;
  bool stopped_ = false;
  std::map<ClientOrderId, Tracked> orders_;
  std::array<Qty, 2> reserved_{};  // [0] buy, [1] sell
};

// What the exchange knows about one participant, for checking its gateway: every fill made so
// far, the quantity resting in the book, and the quantity of new orders (and replacements) sent but
// not yet arrived. [0] is buy, [1] is sell.
struct Exposure {
  Qty position{};
  std::array<Qty, 2> resting{};
  std::array<Qty, 2> in_flight{};
};

// The gateway's safety guarantee, given the true exposure and the position the participant knows
// from its delivered fills. Each side's worst case must fit inside what the gateway reserves:
//
//   true position + resting buys  + buys in flight  <= known position + reserved buys  <= max
//   true position - resting sells - sells in flight >= known position - reserved sells >= -max
//
// Returns the first violation. A gateway that released a reservation too early (say, when it sent
// a cancel instead of when the cancel was confirmed) fails this as soon as the order then fills.
[[nodiscard]] std::optional<std::string> check_exposure(const Exposure& truth, Qty known_position,
                                                        const RiskGateway& gateway);

}  // namespace lob::sim
