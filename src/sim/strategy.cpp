#include "lob/sim/strategy.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <variant>

namespace lob::sim {

namespace {

constexpr std::uint64_t kThrottleTimer = 1;
// Quote arithmetic works in 1/2000 tick: exact for a half-tick mid and a skew in milliticks.
constexpr std::int64_t kScale = 2000;

std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept {  // b > 0
  const std::int64_t q = a / b;
  return (a % b != 0 && a < 0) ? q - 1 : q;
}

std::int64_t ceil_div(std::int64_t a, std::int64_t b) noexcept {  // b > 0
  const std::int64_t q = a / b;
  return (a % b != 0 && a > 0) ? q + 1 : q;
}

std::size_t index(Side side) noexcept { return side == Side::Buy ? 0 : 1; }

}  // namespace

// ---- market maker ------------------------------------------------------------------------------

std::optional<MarketMaker::Quote> MarketMaker::quote(const MarketMakerConfig& config, Side side,
                                                     std::int64_t mid_x2, Qty position) noexcept {
  // (m - k q) in 1/2000 tick: m = mid_x2 / 2, k = skew / 1000.
  const std::int64_t center =
      (mid_x2 * (kScale / 2)) - (2 * config.skew_milliticks_per_lot * position);
  const std::int64_t half_spread = config.half_spread_ticks * kScale;
  if (side == Side::Buy) {
    const Qty qty = std::min(config.quote_qty, config.inventory_cap - position);
    const Price price = floor_div(center - half_spread, kScale);
    if (qty <= 0 || price < 1) return std::nullopt;
    return Quote{.price = price, .qty = qty};
  }
  const Qty qty = std::min(config.quote_qty, config.inventory_cap + position);
  const Price price = ceil_div(center + half_spread, kScale);
  if (qty <= 0 || price < 1) return std::nullopt;
  return Quote{.price = price, .qty = qty};
}

std::optional<std::int64_t> MarketMaker::market_mid(const StrategyContext& context) const {
  const Price bid = context.book().best(Side::Buy, sides_[0].order_id);
  const Price ask = context.book().best(Side::Sell, sides_[1].order_id);
  if (bid == 0 || ask == 0) return std::nullopt;
  return bid + ask;
}

MarketMaker::SideState* MarketMaker::find(ClientOrderId cl_id) {
  if (cl_id == 0) return nullptr;
  for (SideState& s : sides_) {
    if (s.live == cl_id || s.pending == cl_id) return &s;
  }
  return nullptr;
}

void MarketMaker::on_market_data(StrategyContext& context, const FeedBatch& /*batch*/) {
  requote(context);
}

void MarketMaker::on_timer(StrategyContext& context, std::uint64_t /*token*/) {
  timer_pending_ = false;
  requote(context);
}

void MarketMaker::requote(StrategyContext& context) {
  if (!active_ || !context.trading()) return;
  const std::optional<std::int64_t> mid = market_mid(context);
  if (!mid) return;  // no reference price: leave the quotes as they are
  const Qty position = context.ledger().position();
  const std::optional<Quote> bid = quote(config_, Side::Buy, *mid, position);
  const std::optional<Quote> ask = quote(config_, Side::Sell, *mid, position);
  for (std::optional<Qty>& blocked : blocked_) {
    if (blocked && *blocked != position) blocked.reset();
  }
  if (!wants(Side::Buy, bid) && !wants(Side::Sell, ask)) return;
  if (throttled(context)) return;
  const bool sent_bid = update(context, Side::Buy, bid, position);
  const bool sent_ask = update(context, Side::Sell, ask, position);
  if (sent_bid || sent_ask) {
    ++stats_.updates;
    updated_ = true;
    last_update_ = context.now();
    count_shape(*mid, bid, ask);
  }
}

bool MarketMaker::wants(Side side, const std::optional<Quote>& target) const {
  const SideState& s = sides_[index(side)];
  switch (s.state) {
    case State::Idle:
      return target.has_value() && !blocked_[index(side)].has_value();
    case State::Live:
      return !target || target->price != s.price || target->qty != s.leaves;
    default:
      return false;  // a command is in flight: wait for its report
  }
}

bool MarketMaker::throttled(StrategyContext& context) {
  if (!updated_ || context.now() >= last_update_ + config_.throttle_ns) return false;
  if (!timer_pending_) {
    ++stats_.throttled;
    context.set_timer(last_update_ + config_.throttle_ns, kThrottleTimer);
    timer_pending_ = true;
  }
  return true;
}

void MarketMaker::count_shape(std::int64_t mid_x2, const std::optional<Quote>& bid,
                              const std::optional<Quote>& ask) {
  const std::optional<Quote> flat_bid = quote(config_, Side::Buy, mid_x2, 0);
  const std::optional<Quote> flat_ask = quote(config_, Side::Sell, mid_x2, 0);
  if ((bid && flat_bid && bid->price != flat_bid->price) ||
      (ask && flat_ask && ask->price != flat_ask->price)) {
    ++stats_.skewed;
  }
  if ((bid ? bid->qty : 0) < config_.quote_qty || (ask ? ask->qty : 0) < config_.quote_qty) {
    ++stats_.capped;
  }
}

bool MarketMaker::update(StrategyContext& context, Side side, const std::optional<Quote>& target,
                         Qty position) {
  SideState& s = sides_[index(side)];
  const ParticipantId p = context.participant();
  if (s.state == State::Idle) {
    if (!target || blocked_[index(side)]) return false;
    const ClientOrderId cl_id = context.next_cl_id();
    const RiskReject refused = context.send(NewOrder{.participant = p,
                                                     .cl_id = cl_id,
                                                     .side = side,
                                                     .type = OrderType::Limit,
                                                     .tif = Tif::Gtc,
                                                     .post_only = true,
                                                     .price = target->price,
                                                     .qty = target->qty});
    if (refused != RiskReject::None) {
      ++stats_.refused;
      blocked_[index(side)] = position;
      return false;
    }
    s.state = State::PendingNew;
    s.pending = cl_id;
    return true;
  }
  if (s.state != State::Live) return false;
  if (target && target->price == s.price && target->qty == s.leaves) return false;
  if (target) {
    const ClientOrderId cl_id = context.next_cl_id();
    const RiskReject refused = context.send(Replace{.participant = p,
                                                    .orig_cl_id = s.live,
                                                    .new_cl_id = cl_id,
                                                    .post_only = true,
                                                    .price = target->price,
                                                    .qty = target->qty});
    if (refused == RiskReject::None) {
      s.state = State::PendingReplace;
      s.pending = cl_id;
      return true;
    }
    // The gateway counts the old and the new order while a replace is pending; if that does not
    // fit, pull the quote instead and quote again from Idle.
    ++stats_.refused;
  }
  cancel(context, s);
  return s.state == State::PendingCancel;
}

void MarketMaker::cancel(StrategyContext& context, SideState& s) {
  const RiskReject refused =
      context.send(Cancel{.participant = context.participant(), .cl_id = s.live});
  if (refused != RiskReject::None) {
    ++stats_.refused;
    return;
  }
  s.state = State::PendingCancel;
}

void MarketMaker::on_report(StrategyContext& context, const Event& e) {
  switch (e.type) {
    case EventType::Trade:
      if (const std::optional<Fill> fill = our_fill(e, context.participant())) {
        on_fill(*fill);
      } else {
        ++stats_.stale;
      }
      break;
    case EventType::Rested:
      on_rested(e);
      break;
    case EventType::Replaced:  // the old order is gone; the replacement's reports follow
      if (SideState* s = find(e.cl_id); s != nullptr && s->live == e.cl_id) {
        s->live = 0;
        s->order_id = 0;
      } else {
        ++stats_.stale;
      }
      break;
    case EventType::Cancelled:
    case EventType::Expired:
      if (SideState* s = find(e.cl_id); s != nullptr) {
        *s = SideState{};
      } else {
        ++stats_.stale;
      }
      break;
    case EventType::Reduced:
      if (SideState* s = find(e.cl_id); s != nullptr && s->live == e.cl_id) s->leaves = e.leaves;
      break;
    case EventType::Reject:
      on_reject(e);
      break;
    case EventType::Ack:
      break;
  }
  requote(context);
}

void MarketMaker::on_fill(const Fill& fill) {
  SideState* s = find(fill.cl_id);
  if (s == nullptr) {
    ++stats_.stale;
    return;
  }
  if (s->live == fill.cl_id) {
    s->leaves = fill.leaves;
    if (fill.leaves == 0) {
      s->live = 0;
      s->order_id = 0;
      // A pending replace or cancel of a filled order will be rejected; wait for that.
      if (s->state == State::Live || s->state == State::PendingCancel) s->state = State::Idle;
    }
  } else if (fill.leaves == 0 && s->state == State::PendingNew) {
    *s = SideState{};  // filled on entry (not possible for post-only quotes)
  }
}

void MarketMaker::on_rested(const Event& e) {
  SideState* s = find(e.cl_id);
  if (s == nullptr || s->pending != e.cl_id) {
    ++stats_.stale;
    return;
  }
  *s = SideState{.state = State::Live,
                 .live = e.cl_id,
                 .order_id = e.order_id,
                 .price = e.price,
                 .leaves = e.qty,
                 .pending = 0};
}

void MarketMaker::on_reject(const Event& e) {
  SideState* s = find(e.cl_id);
  if (s == nullptr) {
    ++stats_.stale;  // e.g. the cancel of an order that has since filled
  } else if (s->pending == e.cl_id) {
    // A refused new order leaves nothing; a refused replace leaves the old order untouched.
    s->pending = 0;
    s->state = s->live != 0 ? State::Live : State::Idle;
  } else {
    *s = SideState{};  // a cancel the exchange did not know: the order is already gone
  }
}

// ---- strategy agent ----------------------------------------------------------------------------

class StrategyAgent::Bind {
 public:
  Bind(StrategyAgent& agent, Context& context) : agent_(agent), previous_(agent.context_) {
    agent.context_ = &context;
  }
  ~Bind() { agent_.context_ = previous_; }
  Bind(const Bind&) = delete;
  Bind& operator=(const Bind&) = delete;
  Bind(Bind&&) = delete;
  Bind& operator=(Bind&&) = delete;

 private:
  StrategyAgent& agent_;
  Context* previous_;
};

StrategyAgent::StrategyAgent(std::unique_ptr<Strategy> strategy, ParticipantId participant,
                             RiskLimits limits, Terminal terminal)
    : strategy_(std::move(strategy)), risk_(participant, limits), terminal_(terminal) {}

TimeNs StrategyAgent::now() const { return context_->now(); }
ParticipantId StrategyAgent::participant() const { return context_->participant(); }
bool StrategyAgent::trading() const { return context_->trading(); }
const FeedBook& StrategyAgent::book() const { return context_->book(); }
const Ledger& StrategyAgent::ledger() const { return context_->ledger(); }

void StrategyAgent::set_timer(TimeNs at, std::uint64_t token) { context_->set_timer(at, token); }

RiskReject StrategyAgent::send(const Command& command) {
  // Keep next_cl_id() above every ID the strategy has used, whoever chose it: the exchange
  // rejects a client ID that does not increase.
  if (const auto* order = std::get_if<NewOrder>(&command)) {
    last_cl_id_ = std::max(last_cl_id_, order->cl_id);
  } else if (const auto* replace = std::get_if<Replace>(&command)) {
    last_cl_id_ = std::max(last_cl_id_, replace->new_cl_id);
  }
  const RiskReject refused =
      risk_.admit(command, context_->ledger().position(), mid_x2(context_->book().top()));
  if (refused != RiskReject::None) {
    ++stats_.refused[static_cast<std::size_t>(refused)];
    return refused;
  }
  context_->send(command);
  ++stats_.commands;
  return RiskReject::None;
}

void StrategyAgent::on_start(Context& context) {
  const Bind bind(*this, context);
  strategy_->on_start(*this);
}

void StrategyAgent::on_feed(Context& context, const FeedBatch& batch) {
  const Bind bind(*this, context);
  mark();
  strategy_->on_market_data(*this, batch);
}

void StrategyAgent::on_report(Context& context, const Event& event) {
  const Bind bind(*this, context);
  risk_.on_report(event);
  if (event.type == EventType::Expired && flatten_ids_.contains(event.cl_id) && event.qty > 0) {
    flatten_exhausted_ = true;  // the market order found no more liquidity
  }
  mark();
  strategy_->on_report(*this, event);
  if (stats_.ended) flatten();
}

void StrategyAgent::on_timer(Context& context, std::uint64_t token) {
  const Bind bind(*this, context);
  strategy_->on_timer(*this, token);
}

void StrategyAgent::on_control(Context& context, Control control) {
  const Bind bind(*this, context);
  if (control == Control::EmergencyStop) {
    if (stats_.stopped) return;
    stats_.stopped = true;
    stats_.stop_time = context.now();
    stats_.position_at_stop = context.ledger().position();
    risk_.stop();
    strategy_->on_stop(*this);
    stats_.stop_cancels = cancel_all();
    return;
  }
  stats_.ended = true;
  risk_.stop();
  strategy_->on_end(*this);
  stats_.end_cancels = cancel_all();
  flatten();
}

void StrategyAgent::mark() {
  const std::optional<std::int64_t> mid = mid_x2(context_->book().top());
  stats_.mark_stale = !mid.has_value();
  if (mid) stats_.mark_mid_x2 = mid;
  if (!stats_.mark_mid_x2) return;
  const Money equity = context_->ledger().equity(*stats_.mark_mid_x2);
  if (!stats_.peak_equity || equity > *stats_.peak_equity) stats_.peak_equity = equity;
  stats_.max_drawdown = std::max(stats_.max_drawdown, *stats_.peak_equity - equity);
}

std::uint64_t StrategyAgent::cancel_all() {
  std::uint64_t sent = 0;
  for (const ClientOrderId cl_id : risk_.cancellable()) {
    if (send(Cancel{.participant = participant(), .cl_id = cl_id}) == RiskReject::None) ++sent;
  }
  return sent;
}

void StrategyAgent::flatten() {
  if (terminal_ != Terminal::Flatten || stats_.flatten_done) return;
  // Wait until every order is definitively closed: then the delivered position is final.
  if (risk_.open_orders() != 0) return;
  const Qty position = context_->ledger().position();
  if (position == 0 || flatten_exhausted_) {
    stats_.flatten_done = true;
    stats_.flatten_residual = position;
    return;
  }
  const ClientOrderId cl_id = next_cl_id();
  const RiskReject refused = send(
      NewOrder{.participant = participant(),
               .cl_id = cl_id,
               .side = position > 0 ? Side::Sell : Side::Buy,
               .type = OrderType::Market,
               .tif = Tif::Ioc,
               .post_only = false,
               .price = 0,
               .qty = std::min(position > 0 ? position : -position, risk_.limits().max_order_qty)});
  if (refused != RiskReject::None) {
    stats_.flatten_done = true;
    stats_.flatten_residual = position;
    stats_.flatten_refused = refused;
    return;
  }
  ++stats_.flatten_orders;
  flatten_ids_.insert(cl_id);
}

}  // namespace lob::sim
