#include "lob/sim/generator.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <vector>

#include "lob/sim/ledger.hpp"

namespace lob::sim {

namespace {

constexpr std::uint64_t kActTimer = 1;

}  // namespace

std::optional<std::int64_t> mid_x2(const TopOfBook& top) noexcept {
  if (top.bid_price == 0 || top.ask_price == 0) return std::nullopt;
  return top.bid_price + top.ask_price;
}

// ---- fair value --------------------------------------------------------------------------------

FairValue::FairValue(FairValueConfig config, FairBounds bounds, std::uint64_t seed)
    : config_(config),
      bounds_(bounds),
      rng_(seed),
      next_step_(config.step_ns),
      value_(config.initial),
      history_{{0, config.initial}} {}

Price FairValue::at(TimeNs t) {
  while (next_step_ <= t) {
    // One roll per step, and a sign draw only when the value moves: the same draws for any
    // query pattern.
    const std::uint64_t roll = uniform_below(rng_, 1000);
    Price move = 0;
    if (roll < config_.jump_per_mille) {
      move = config_.jump_ticks;
    } else if (roll < config_.jump_per_mille + config_.move_per_mille) {
      move = 1;
    }
    if (move != 0) {
      if (bernoulli(rng_, 1, 2)) move = -move;
      const Price next = std::clamp(value_ + move, bounds_.floor, bounds_.ceiling);
      if (next != value_) {
        value_ = next;
        history_.emplace_back(next_step_, value_);
      }
    }
    next_step_ += config_.step_ns;
  }
  const auto after =
      std::ranges::upper_bound(history_, t, std::ranges::less{}, &std::pair<TimeNs, Price>::first);
  return std::prev(after)->second;
}

// ---- background flow ---------------------------------------------------------------------------

void BackgroundTrader::on_start(Context& context) { schedule_next(context); }

void BackgroundTrader::on_timer(Context& context, std::uint64_t /*token*/) {
  if (!context.trading()) return;
  act(context);
  schedule_next(context);
}

void BackgroundTrader::schedule_next(Context& context) const {
  // Uniform on [1, 2 * mean - 1]: integer-only, with the configured mean.
  TimeNs gap = uniform_int(context.rng(), 1, (2 * config_.mean_interval_ns) - 1);
  if (config_.burst_every_ns > 0 && config_.burst_length_ns > 0 &&
      context.now() % config_.burst_every_ns < config_.burst_length_ns) {
    gap = std::max<TimeNs>(1, gap / config_.burst_factor);
  }
  context.set_timer(context.now() + gap, kActTimer);
}

std::vector<ClientOrderId> BackgroundTrader::targets() const {
  std::vector<ClientOrderId> ids;
  for (const auto& [cl_id, order] : orders_) {
    if (order.resting && !order.busy) ids.push_back(cl_id);
  }
  return ids;
}

void BackgroundTrader::act(Context& context) {
  const std::array<std::uint64_t, 4> weights{config_.add_weight, config_.cancel_weight,
                                             config_.replace_weight, config_.take_weight};
  std::size_t choice = weighted_index(context.rng(), weights);
  const std::vector<ClientOrderId> valid = targets();
  if ((choice == 1 || choice == 2) && valid.empty()) choice = 0;
  if (choice == 0 && orders_.size() >= config_.max_orders) {
    if (valid.empty()) return;
    choice = 1;
  }
  switch (choice) {
    case 0:
      add(context);
      break;
    case 1:
      cancel(context, valid[uniform_below(context.rng(), valid.size())]);
      break;
    case 2:
      replace(context, valid[uniform_below(context.rng(), valid.size())]);
      break;
    default:
      take(context);
      break;
  }
}

Price BackgroundTrader::passive_price(Context& context, Side side) const {
  const Price fair = context.fair_value();
  const Price offset = config_.spread_ticks + uniform_int(context.rng(), 0, config_.depth_ticks);
  return side == Side::Buy ? fair - offset : fair + offset;
}

void BackgroundTrader::add(Context& context) {
  const Side side = bernoulli(context.rng(), 1, 2) ? Side::Buy : Side::Sell;
  const Price price = passive_price(context, side);
  const Qty qty = uniform_int(context.rng(), config_.min_qty, config_.max_qty);
  const ClientOrderId cl_id = ++last_cl_id_;
  context.send(NewOrder{.participant = context.participant(),
                        .cl_id = cl_id,
                        .side = side,
                        .type = OrderType::Limit,
                        .tif = Tif::Gtc,
                        .post_only = false,
                        .price = price,
                        .qty = qty});
  orders_[cl_id] = Order{.side = side, .price = price, .leaves = qty};
}

void BackgroundTrader::cancel(Context& context, ClientOrderId target) {
  context.send(Cancel{.participant = context.participant(), .cl_id = target});
  orders_[target].busy = true;
}

void BackgroundTrader::replace(Context& context, ClientOrderId target) {
  Order& old = orders_[target];
  const Side side = old.side;
  const Price price = passive_price(context, side);
  const Qty qty = uniform_int(context.rng(), config_.min_qty, config_.max_qty);
  const ClientOrderId cl_id = ++last_cl_id_;
  context.send(Replace{.participant = context.participant(),
                       .orig_cl_id = target,
                       .new_cl_id = cl_id,
                       .post_only = false,
                       .price = price,
                       .qty = qty});
  old.busy = true;
  orders_[cl_id] = Order{.side = side, .price = price, .leaves = qty};
  replacing_[cl_id] = target;
}

void BackgroundTrader::take(Context& context) {
  context.send(NewOrder{.participant = context.participant(),
                        .cl_id = ++last_cl_id_,
                        .side = bernoulli(context.rng(), 1, 2) ? Side::Buy : Side::Sell,
                        .type = OrderType::Market,
                        .tif = Tif::Ioc,
                        .post_only = false,
                        .price = 0,
                        .qty = uniform_int(context.rng(), config_.min_qty, config_.max_qty)});
}

void BackgroundTrader::on_report(Context& context, const Event& e) {
  const auto forget = [this](ClientOrderId cl_id) {
    orders_.erase(cl_id);
    replacing_.erase(cl_id);
  };
  switch (e.type) {
    case EventType::Trade:
      if (const std::optional<Fill> fill = our_fill(e, context.participant())) {
        const auto it = orders_.find(fill->cl_id);
        if (it != orders_.end()) {
          it->second.leaves = fill->leaves;
          if (fill->leaves == 0) forget(fill->cl_id);
        }
      }
      break;
    case EventType::Rested:
      if (const auto it = orders_.find(e.cl_id); it != orders_.end()) {
        it->second.resting = true;
        it->second.leaves = e.qty;
      }
      replacing_.erase(e.cl_id);
      break;
    case EventType::Cancelled:
    case EventType::Replaced:  // the old order; the new one's ACK and RESTED follow
    case EventType::Expired:
      forget(e.cl_id);
      break;
    case EventType::Reject:
      if (e.cmd == CommandKind::New) {
        forget(e.cl_id);
      } else if (e.cmd == CommandKind::Replace) {
        if (const auto r = replacing_.find(e.cl_id); r != replacing_.end()) {
          if (const auto old = orders_.find(r->second); old != orders_.end()) {
            old->second.busy = false;
          }
        }
        forget(e.cl_id);
      } else if (const auto it = orders_.find(e.cl_id); it != orders_.end()) {
        it->second.busy = false;
      }
      break;
    case EventType::Reduced:
      if (const auto it = orders_.find(e.cl_id); it != orders_.end()) it->second.leaves = e.leaves;
      break;
    case EventType::Ack:
      break;
  }
}

// ---- informed flow -----------------------------------------------------------------------------

void InformedTrader::on_start(Context& context) {
  context.set_timer(context.now() + config_.interval_ns, kActTimer);
}

void InformedTrader::on_feed(Context& context, const FeedBatch& /*batch*/) { consider(context); }

void InformedTrader::on_timer(Context& context, std::uint64_t /*token*/) {
  if (!context.trading()) return;
  consider(context);
  context.set_timer(context.now() + config_.interval_ns, kActTimer);
}

void InformedTrader::consider(Context& context) {
  if (!context.trading() || context.now() < next_allowed_) return;
  const Price fair = context.fair_value();
  const TopOfBook top = context.book().top();
  Side side{};
  Price limit = 0;
  if (top.ask_price != 0 && top.ask_price <= fair - config_.threshold_ticks) {
    side = Side::Buy;
    limit = fair - config_.threshold_ticks;
  } else if (top.bid_price != 0 && top.bid_price >= fair + config_.threshold_ticks) {
    side = Side::Sell;
    limit = fair + config_.threshold_ticks;
  } else {
    return;
  }
  context.send(NewOrder{.participant = context.participant(),
                        .cl_id = ++last_cl_id_,
                        .side = side,
                        .type = OrderType::Limit,
                        .tif = Tif::Ioc,
                        .post_only = false,
                        .price = limit,
                        .qty = config_.max_qty});
  next_allowed_ = context.now() + config_.interval_ns;
}

// ---- invalid-command workload ------------------------------------------------------------------

void InvalidSender::on_start(Context& context) {
  if (config_.interval_ns > 0) context.set_timer(context.now() + config_.interval_ns, kActTimer);
}

void InvalidSender::on_timer(Context& context, std::uint64_t /*token*/) {
  if (!context.trading()) return;
  const ParticipantId p = context.participant();
  // Client IDs this participant never uses, so cancels and replaces of them are always unknown.
  const ClientOrderId unknown = (ClientOrderId{1} << 62U) + sent_;
  const Price price = instrument_.min_price + ((instrument_.max_price - instrument_.min_price) / 2);
  NewOrder order{.participant = p,
                 .cl_id = 0,
                 .side = bernoulli(context.rng(), 1, 2) ? Side::Buy : Side::Sell,
                 .type = OrderType::Limit,
                 .tif = Tif::Gtc,
                 .post_only = false,
                 .price = price,
                 .qty = 1};
  Command command = order;
  switch (uniform_below(context.rng(), 8)) {
    case 0:
      command = Cancel{.participant = p, .cl_id = unknown};
      break;
    case 1:
      command = Reduce{.participant = p, .cl_id = unknown, .new_leaves = 0};
      break;
    case 2:
      command = Replace{.participant = p,
                        .orig_cl_id = unknown,
                        .new_cl_id = ++last_cl_id_,
                        .post_only = false,
                        .price = price,
                        .qty = 1};
      break;
    case 3:  // the previous client ID again, or a zero quantity if there is none yet
      if (last_cl_id_ > 0) {
        order.cl_id = last_cl_id_;
      } else {
        order.cl_id = ++last_cl_id_;
        order.qty = 0;
      }
      command = order;
      break;
    case 4:
      order.cl_id = ++last_cl_id_;
      order.qty = 0;
      command = order;
      break;
    case 5:
      order.cl_id = ++last_cl_id_;
      order.price = instrument_.max_price + 1;
      command = order;
      break;
    case 6:
      order.cl_id = ++last_cl_id_;
      order.type = OrderType::Market;
      order.price = 0;  // a market order must be IOC
      command = order;
      break;
    default:
      order.cl_id = ++last_cl_id_;
      order.qty = instrument_.max_order_qty + 1;
      command = order;
      break;
  }
  context.send(command);
  ++sent_;
  context.set_timer(context.now() + config_.interval_ns, kActTimer);
}

void InvalidSender::on_report(Context& /*context*/, const Event& event) {
  if (event.type != EventType::Reject) ++accepted_;
}

}  // namespace lob::sim
