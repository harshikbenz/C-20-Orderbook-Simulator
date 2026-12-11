#include "lob/sim/risk.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "lob/detail/overloaded.hpp"
#include "lob/sim/ledger.hpp"

namespace lob::sim {

namespace {

std::size_t index(Side side) noexcept { return side == Side::Buy ? 0 : 1; }

}  // namespace

std::string_view to_string(RiskReject reject) noexcept {
  switch (reject) {
    case RiskReject::None:
      return "none";
    case RiskReject::Stopped:
      return "stopped";
    case RiskReject::OrderTooLarge:
      return "order_too_large";
    case RiskReject::TooManyOpenOrders:
      return "too_many_open_orders";
    case RiskReject::NoReferencePrice:
      return "no_reference_price";
    case RiskReject::OutsideCollar:
      return "outside_collar";
    case RiskReject::PositionLimit:
      return "position_limit";
    case RiskReject::UnknownOrder:
      return "unknown_order";
    case RiskReject::AlreadyCancelling:
      return "already_cancelling";
  }
  return "?";
}

RiskGateway::RiskGateway(ParticipantId participant, RiskLimits limits)
    : participant_(participant), limits_(limits) {}

Qty RiskGateway::reserved(Side side) const noexcept { return reserved_[index(side)]; }

RiskReject RiskGateway::admit(const Command& command, Qty position,
                              std::optional<std::int64_t> mid_x2) {
  return std::visit(detail::Overloaded{
                        [&](const NewOrder& c) { return admit_new(c, position, mid_x2); },
                        [&](const Replace& c) { return admit_replace(c, position, mid_x2); },
                        [&](const Cancel& c) { return admit_cancel(c.cl_id); },
                        [&](const Reduce& c) {
                          return orders_.contains(c.cl_id) ? RiskReject::None
                                                           : RiskReject::UnknownOrder;
                        },
                    },
                    command);
}

RiskReject RiskGateway::admit_new(const NewOrder& c, Qty position,
                                  std::optional<std::int64_t> mid_x2) {
  if (c.qty > limits_.max_order_qty) return RiskReject::OrderTooLarge;
  if (stopped_) {
    // Only an IOC order that brings the position toward zero, counting every order on that side.
    const bool reduces =
        c.tif == Tif::Ioc &&
        (c.side == Side::Buy ? position < 0 && position + reserved(Side::Buy) + c.qty <= 0
                             : position > 0 && position - reserved(Side::Sell) - c.qty >= 0);
    if (!reduces) return RiskReject::Stopped;
  }
  if (orders_.size() + 1 > limits_.max_open_orders) return RiskReject::TooManyOpenOrders;
  if (c.type == OrderType::Limit) {
    if (const RiskReject r = collar(c.price, mid_x2); r != RiskReject::None) return r;
  }
  if (const RiskReject r = exposure(c.side, c.qty, position); r != RiskReject::None) return r;
  track(c.cl_id, c.side, c.qty);
  return RiskReject::None;
}

RiskReject RiskGateway::admit_replace(const Replace& c, Qty position,
                                      std::optional<std::int64_t> mid_x2) {
  if (stopped_) return RiskReject::Stopped;
  const auto old = orders_.find(c.orig_cl_id);
  if (old == orders_.end()) return RiskReject::UnknownOrder;
  if (old->second.cancelling) return RiskReject::AlreadyCancelling;
  if (c.qty > limits_.max_order_qty) return RiskReject::OrderTooLarge;
  if (orders_.size() + 1 > limits_.max_open_orders) return RiskReject::TooManyOpenOrders;
  if (const RiskReject r = collar(c.price, mid_x2); r != RiskReject::None) return r;
  // The old order stays reserved until the REPLACED report: it can fill before the replace
  // arrives, and then the new order can fill too.
  const Side side = old->second.side;
  if (const RiskReject r = exposure(side, c.qty, position); r != RiskReject::None) return r;
  track(c.new_cl_id, side, c.qty);
  return RiskReject::None;
}

RiskReject RiskGateway::admit_cancel(ClientOrderId cl_id) {
  const auto it = orders_.find(cl_id);
  if (it == orders_.end()) return RiskReject::UnknownOrder;
  if (it->second.cancelling) return RiskReject::AlreadyCancelling;
  it->second.cancelling = true;  // still reserved: it can fill until the CANCELLED report
  return RiskReject::None;
}

RiskReject RiskGateway::exposure(Side side, Qty qty, Qty position) const {
  const bool fits = side == Side::Buy
                        ? position + reserved(Side::Buy) + qty <= limits_.max_position
                        : position - reserved(Side::Sell) - qty >= -limits_.max_position;
  return fits ? RiskReject::None : RiskReject::PositionLimit;
}

RiskReject RiskGateway::collar(Price price, std::optional<std::int64_t> mid_x2) const {
  if (!mid_x2) return RiskReject::NoReferencePrice;
  const std::int64_t distance_x2 = (2 * price) - *mid_x2;
  const std::int64_t limit_x2 = 2 * limits_.collar_ticks;
  return distance_x2 > limit_x2 || distance_x2 < -limit_x2 ? RiskReject::OutsideCollar
                                                           : RiskReject::None;
}

void RiskGateway::track(ClientOrderId cl_id, Side side, Qty qty) {
  orders_[cl_id] = Tracked{.side = side, .open = qty, .cancelling = false};
  reserved_[index(side)] += qty;
}

void RiskGateway::release(ClientOrderId cl_id, Qty qty) {
  const auto it = orders_.find(cl_id);
  if (it == orders_.end()) return;
  reserved_[index(it->second.side)] -= qty;
  it->second.open -= qty;
  if (it->second.open <= 0) {
    reserved_[index(it->second.side)] -= it->second.open;  // never release more than was held
    orders_.erase(it);
  }
}

void RiskGateway::forget(ClientOrderId cl_id) {
  const auto it = orders_.find(cl_id);
  if (it == orders_.end()) return;
  reserved_[index(it->second.side)] -= it->second.open;
  orders_.erase(it);
}

void RiskGateway::on_report(const Event& e) {
  switch (e.type) {
    case EventType::Trade:
      if (const std::optional<Fill> fill = our_fill(e, participant_))
        release(fill->cl_id, fill->qty);
      break;
    case EventType::Expired:
    case EventType::Reduced:
      release(e.cl_id, e.qty);
      break;
    case EventType::Cancelled:
    case EventType::Replaced:  // the old order; its leaves are gone
      forget(e.cl_id);
      break;
    case EventType::Reject:
      if (e.cmd == CommandKind::New || e.cmd == CommandKind::Replace) {
        forget(e.cl_id);  // the order (for a replace, the new one) never existed
      } else if (const auto it = orders_.find(e.cl_id); it != orders_.end()) {
        it->second.cancelling = false;  // the cancel or reduce did not happen
      }
      break;
    case EventType::Ack:
    case EventType::Rested:
      break;
  }
}

std::vector<ClientOrderId> RiskGateway::cancellable() const {
  std::vector<ClientOrderId> ids;
  for (const auto& [cl_id, order] : orders_) {
    if (!order.cancelling) ids.push_back(cl_id);
  }
  return ids;
}

std::optional<std::string> RiskGateway::check() const {
  std::array<Qty, 2> sum{};
  for (const auto& [cl_id, order] : orders_) {
    if (order.open <= 0) return "order " + std::to_string(cl_id) + " tracked with no open qty";
    sum[index(order.side)] += order.open;
  }
  if (sum != reserved_) {
    return "reservations (buy " + std::to_string(reserved_[0]) + ", sell " +
           std::to_string(reserved_[1]) + ") differ from the tracked orders (buy " +
           std::to_string(sum[0]) + ", sell " + std::to_string(sum[1]) + ")";
  }
  return std::nullopt;
}

std::optional<std::string> check_exposure(const Exposure& truth, Qty known_position,
                                          const RiskGateway& gateway) {
  const Qty max = gateway.limits().max_position;
  const Qty long_limit = known_position + gateway.reserved(Side::Buy);
  const Qty short_limit = known_position - gateway.reserved(Side::Sell);
  const Qty worst_long = truth.position + truth.resting[0] + truth.in_flight[0];
  const Qty worst_short = truth.position - truth.resting[1] - truth.in_flight[1];
  const auto text = [&](const char* what, Qty a, Qty b) {
    return std::string(what) + " (" + std::to_string(a) + " vs " + std::to_string(b) +
           "; true position " + std::to_string(truth.position) + ", known " +
           std::to_string(known_position) + ")";
  };
  if (worst_long > long_limit) {
    return text("worst-case long exposure exceeds known position + reserved buys", worst_long,
                long_limit);
  }
  if (worst_short < short_limit) {
    return text("worst-case short exposure exceeds known position - reserved sells", worst_short,
                short_limit);
  }
  if (long_limit > max)
    return text("known position + reserved buys exceeds the limit", long_limit, max);
  if (short_limit < -max) {
    return text("known position - reserved sells exceeds the limit", short_limit, -max);
  }
  return gateway.check();
}

}  // namespace lob::sim
