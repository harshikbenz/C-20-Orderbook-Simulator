#include "lob/sim/simulator.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "lob/canonical.hpp"
#include "lob/checked.hpp"
#include "lob/detail/overloaded.hpp"
#include "lob/hash.hpp"
#include "lob/rng.hpp"
#include "lob/sim/feed.hpp"
#include "lob/sim/generator.hpp"
#include "lob/sim/scheduler.hpp"

namespace lob::sim {

namespace {

// Independent random streams, so adding a participant never shifts another one's draws.
enum class Stream : std::uint8_t { Fair = 1, Agent = 2, Latency = 3 };

std::uint64_t derive_seed(std::uint64_t seed, Stream stream, ParticipantId participant) noexcept {
  Fnv1a64 hasher;
  hasher.text("lob.sim");
  hasher.u64(seed);
  hasher.u64(static_cast<std::uint64_t>(stream));
  hasher.u32(participant);
  return hasher.value();
}

std::size_t side_index(Side side) noexcept { return side == Side::Buy ? 0 : 1; }

struct CollectingSink {
  std::vector<Event>* events{};
  void on_event(const Event& event) const { events->push_back(event); }
};

void encode(Fnv1a64& h, const FeedMessage& m) noexcept {
  h.u64(m.feed_seq);
  h.u64(m.cmd_seq);
  h.i64(m.time);
  h.u8(static_cast<std::uint8_t>(m.type));
  h.u64(m.order_id);
  h.u8(static_cast<std::uint8_t>(m.side));
  h.i64(m.price);
  h.i64(m.qty);
  h.i64(m.leaves);
}

// The value of a fill measured against a reference: (reference - price) for a buy, the other way
// for a sell, times quantity and tick value. Prices come doubled, so the result is in halves.
Money edge(Side side, std::int64_t reference_x2, Price price, Qty qty, std::int64_t tick_value) {
  std::optional<std::int64_t> v = checked_sub(reference_x2, 2 * price);
  if (v) v = checked_mul(*v, qty);
  if (v) v = checked_mul(*v, tick_value);
  if (v && side == Side::Sell) v = checked_sub(0, *v);
  if (!v) throw std::overflow_error("markout overflow");
  return Money{*v};
}

SimConfig validated(const SimConfig& config) {
  if (auto problem = validate(config))
    throw std::invalid_argument("simulation config: " + *problem);
  return config;
}

template <OrderBook Book>
class Simulation {
 public:
  Simulation(const SimConfig& config, SimOptions options);
  SimResult run();

 private:
  struct Participant;

  class AgentContext final : public Context {
   public:
    AgentContext(Simulation& sim, Participant& self) : sim_(sim), self_(self) {}
    AgentContext(const AgentContext&) = delete;
    AgentContext& operator=(const AgentContext&) = delete;
    AgentContext(AgentContext&&) = delete;
    AgentContext& operator=(AgentContext&&) = delete;
    ~AgentContext() override = default;

    [[nodiscard]] TimeNs now() const override { return sim_.now_; }
    [[nodiscard]] ParticipantId participant() const override { return self_.id; }
    [[nodiscard]] bool trading() const override { return sim_.trading_; }
    [[nodiscard]] const FeedBook& book() const override { return self_.book; }
    [[nodiscard]] const Ledger& ledger() const override { return self_.delivered; }
    [[nodiscard]] Price fair_value() override { return sim_.fair_.at(sim_.now_); }
    [[nodiscard]] Xoshiro256ss& rng() override { return self_.agent_rng; }
    void send(const Command& command) override { sim_.send(self_, command); }
    void set_timer(TimeNs at, std::uint64_t token) override { sim_.set_timer(self_, at, token); }

   private:
    Simulation& sim_;
    Participant& self_;
  };

  struct Participant {
    Participant(Simulation& sim, ParticipantId pid, std::unique_ptr<Agent> a,
                const Latency& latency, const LedgerConfig& ledger, std::uint64_t seed)
        : id(pid),
          agent(std::move(a)),
          context(sim, *this),
          orders(latency.order_ns, latency.jitter_ns, true),
          feed(latency.market_data_ns, latency.jitter_ns, false),
          reports(latency.report_ns, latency.jitter_ns, false),
          latency_rng(derive_seed(seed, Stream::Latency, pid)),
          agent_rng(derive_seed(seed, Stream::Agent, pid)),
          delivered(ledger),
          truth(ledger) {}

    ParticipantId id;
    std::unique_ptr<Agent> agent;
    AgentContext context;
    Channel orders;
    Channel feed;
    Channel reports;
    Xoshiro256ss latency_rng;
    Xoshiro256ss agent_rng;
    FeedBook book;                 // the participant's client book, from delivered batches
    Ledger delivered;              // from delivered reports
    Ledger truth;                  // from fills as the exchange makes them
    std::array<Qty, 2> resting{};  // ground truth: quantity resting in the book, per side
    std::uint64_t commands = 0;
    std::uint64_t rejects = 0;
  };

  struct MidPoint {
    TimeNs time{};
    std::int64_t mid_x2{};
  };
  struct MarketMakerFill {
    TimeNs time{};
    Side side{};
    Price price{};
    Qty qty{};
    bool maker{};
    std::optional<std::int64_t> mid_before_x2 = std::nullopt;
  };

  void add(std::unique_ptr<Agent> agent, const Latency& latency, const LedgerConfig& ledger);
  Participant& at(ParticipantId id);
  [[noreturn]] void fail(const std::string& what) const;

  // Agents -> exchange.
  void send(Participant& p, const Command& command);
  void set_timer(Participant& p, TimeNs at, std::uint64_t token);

  // Exchange.
  void arrive(const ArrivalItem& arrival);
  void record(const Event& event);
  void route(Participant& p, const Event& event);
  void publish();
  void record_mid();
  [[nodiscard]] std::optional<std::int64_t> mid_at(TimeNs t) const;

  // Exchange -> agents.
  void deliver(const ReportItem& item);
  void deliver(const FeedItem& item);
  void fire(const TimerItem& item);
  void control(Control control);

  // The market maker's ground truth.
  void market_maker_sent(const Command& command);
  void market_maker_arrived(const Command& command);
  void market_maker_filled(const Event& event);
  [[nodiscard]] Side side_of(ClientOrderId cl_id) const;
  void withdrawn(ClientOrderId cl_id);

  void check_engine() const;
  void check_strategy();
  void reconcile(const Participant& p) const;
  SimResult finish();
  MarketMakerResult market_maker_result();

  SimConfig config_;
  SimOptions options_;
  Book book_;
  FairValue fair_;
  Scheduler queue_;
  FeedPublisher publisher_;
  FeedBook exchange_view_;  // gate A9: rebuilt from the feed, compared with the engine
  std::vector<std::unique_ptr<Participant>> participants_{};
  std::vector<Participant*> subscribers_;
  StrategyAgent* strategy_ = nullptr;

  TimeNs now_ = 0;
  bool trading_ = true;
  Seq seq_ = 0;
  std::vector<Event> events_;  // the current command's events
  std::vector<Envelope> journal_;
  std::vector<Event> event_log_;
  std::uint64_t event_count_ = 0;
  std::uint64_t feed_messages_ = 0;
  std::uint64_t deliveries_ = 0;
  Fnv1a64 event_hash_;
  Fnv1a64 feed_hash_;
  std::array<std::uint64_t, 17> rejects_{};
  std::vector<MidPoint> mids_{};

  std::array<Qty, 2> in_flight_{};                      // market maker orders sent, not yet arrived
  std::map<ClientOrderId, Side> sides_;                 // every market maker order's side
  std::map<ClientOrderId, std::uint32_t> withdrawing_;  // cancels/replaces in flight, by target
  std::vector<MarketMakerFill> fills_{};
  MarketMakerResult mm_{};  // the counters gathered while running
};

template <OrderBook Book>
Simulation<Book>::Simulation(const SimConfig& config, SimOptions options)
    : config_(validated(config)),
      options_(std::move(options)),
      book_(config.engine),
      fair_(config.fair, fair_bounds(config), derive_seed(config.seed, Stream::Fair, 0)) {
  const LedgerConfig ledger{.tick_value = config.engine.instrument.tick_value,
                            .fee_per_fill = config.fee_per_fill,
                            .fee_per_lot = config.fee_per_lot};
  std::unique_ptr<Strategy> strategy =
      options_.strategy ? options_.strategy() : std::make_unique<MarketMaker>(config.market_maker);
  if (!strategy) throw std::invalid_argument("the strategy factory returned no strategy");
  auto host = std::make_unique<StrategyAgent>(std::move(strategy), kMarketMaker, config.risk,
                                              config.terminal);
  strategy_ = host.get();
  add(std::move(host), config.market_maker.latency, ledger);
  for (std::uint32_t i = 0; i < config.background.participants; ++i) {
    add(std::make_unique<BackgroundTrader>(config.background), config.background.latency, ledger);
  }
  for (std::uint32_t i = 0; i < config.informed.participants; ++i) {
    add(std::make_unique<InformedTrader>(config.informed), config.informed.latency, ledger);
  }
  if (config.invalid.interval_ns > 0) {
    add(std::make_unique<InvalidSender>(config), config.invalid.latency, ledger);
  }
  if (!options_.agents.empty()) {
    if (auto problem = validate(options_.agent_latency, "agent_latency")) {
      throw std::invalid_argument(*problem);
    }
  }
  for (std::unique_ptr<Agent>& agent : options_.agents) {
    if (!agent) throw std::invalid_argument("SimOptions::agents holds an empty agent");
    add(std::move(agent), options_.agent_latency, ledger);
  }
  options_.agents.clear();
  if (participants_.size() > config.engine.capacity.max_participants) {
    throw std::invalid_argument(std::to_string(participants_.size()) +
                                " participants exceed engine.max_participants");
  }
}

template <OrderBook Book>
void Simulation<Book>::add(std::unique_ptr<Agent> agent, const Latency& latency,
                           const LedgerConfig& ledger) {
  const auto id = static_cast<ParticipantId>(participants_.size() + 1);
  participants_.push_back(
      std::make_unique<Participant>(*this, id, std::move(agent), latency, ledger, config_.seed));
  if (participants_.back()->agent->wants_feed()) subscribers_.push_back(participants_.back().get());
}

template <OrderBook Book>
auto Simulation<Book>::at(ParticipantId id) -> Participant& {
  if (id == 0 || id > participants_.size()) fail("no participant " + std::to_string(id));
  return *participants_[id - 1];
}

template <OrderBook Book>
void Simulation<Book>::fail(const std::string& what) const {
  throw SimulationError("t=" + std::to_string(now_) + " ns, seq " + std::to_string(seq_) + ": " +
                        what);
}

template <OrderBook Book>
SimResult Simulation<Book>::run() {
  for (const auto& p : participants_) p->agent->on_start(p->context);
  if (config_.emergency_stop_ns > 0) {
    queue_.push(config_.emergency_stop_ns, ControlItem{Control::EmergencyStop});
  }
  queue_.push(config_.duration_ns, ControlItem{Control::EndOfTrading});
  const TimeNs cutoff = config_.duration_ns + config_.drain_ns;
  while (!queue_.empty() && queue_.next_time() <= cutoff) {
    Scheduled item = queue_.pop();
    if (item.time < now_) fail("the clock went backwards");
    now_ = item.time;
    std::visit(detail::Overloaded{
                   [this](const ArrivalItem& a) { arrive(a); },
                   [this](const ReportItem& r) { deliver(r); },
                   [this](const FeedItem& f) { deliver(f); },
                   [this](const TimerItem& t) { fire(t); },
                   [this](const ControlItem& c) { control(c.control); },
               },
               item.payload);
  }
  return finish();
}

// ---- agents -> exchange ------------------------------------------------------------------------

template <OrderBook Book>
void Simulation<Book>::send(Participant& p, const Command& command) {
  const ParticipantId owner = std::visit([](const auto& c) { return c.participant; }, command);
  if (owner != p.id) {
    throw std::logic_error("participant " + std::to_string(p.id) +
                           " sent a command for participant " + std::to_string(owner));
  }
  if (p.id == kMarketMaker) market_maker_sent(command);
  queue_.push(p.orders.schedule(now_, p.latency_rng), ArrivalItem{p.id, command});
}

template <OrderBook Book>
void Simulation<Book>::set_timer(Participant& p, TimeNs at, std::uint64_t token) {
  if (at <= now_) {
    throw std::logic_error("participant " + std::to_string(p.id) + " set a timer for " +
                           std::to_string(at) + ", not after now (" + std::to_string(now_) + ")");
  }
  queue_.push(at, TimerItem{p.id, token});
}

// ---- exchange ----------------------------------------------------------------------------------

template <OrderBook Book>
void Simulation<Book>::arrive(const ArrivalItem& arrival) {
  Participant& p = at(arrival.participant);
  ++p.commands;
  const Envelope envelope{.seq = ++seq_, .exchange_time = now_, .command = arrival.command};
  events_.clear();
  CollectingSink sink{&events_};
  if (book_.apply(envelope, sink).status == ApplyStatus::SequenceError) {
    fail("the engine refused the sequence number");
  }
  journal_.push_back(envelope);
  if (p.id == kMarketMaker) market_maker_arrived(arrival.command);
  for (const Event& e : events_) record(e);
  publish();
  record_mid();

  const Qty position = at(kMarketMaker).truth.position();
  const Qty magnitude = position < 0 ? -position : position;
  mm_.max_abs_position = std::max(mm_.max_abs_position, magnitude);
  if (mm_.stopped) {
    mm_.max_abs_position_after_stop = std::max(mm_.max_abs_position_after_stop, magnitude);
  }
  if (config_.check_invariants) {
    check_engine();
    check_strategy();
  }
}

template <OrderBook Book>
void Simulation<Book>::record(const Event& e) {
  lob::encode(event_hash_, e);
  ++event_count_;
  if (options_.keep_events) event_log_.push_back(e);
  Participant& owner = at(e.participant);
  switch (e.type) {
    case EventType::Trade: {
      Participant& maker = at(e.other_participant);
      const std::optional<Fill> taker_fill = our_fill(e, owner.id);
      const std::optional<Fill> maker_fill = our_fill(e, maker.id);
      if (!taker_fill || !maker_fill) fail("a trade that is not both parties' fill");
      owner.truth.apply(*taker_fill);
      maker.truth.apply(*maker_fill);
      maker.resting[side_index(opposite(e.side))] -= e.qty;
      if (owner.id == kMarketMaker || maker.id == kMarketMaker) market_maker_filled(e);
      route(owner, e);
      route(maker, e);
      return;
    }
    case EventType::Rested:
      owner.resting[side_index(e.side)] += e.qty;
      break;
    case EventType::Cancelled:
    case EventType::Reduced:
    case EventType::Replaced:
      owner.resting[side_index(e.side)] -= e.qty;
      break;
    case EventType::Reject:
      if (static_cast<std::size_t>(e.reject) < rejects_.size()) {
        ++rejects_[static_cast<std::size_t>(e.reject)];
      }
      ++owner.rejects;
      if (owner.id == kMarketMaker && e.reject == RejectCode::UnknownOrder &&
          (e.cmd == CommandKind::Cancel || e.cmd == CommandKind::Replace)) {
        ++mm_.too_late_rejects;
      }
      break;
    case EventType::Ack:
    case EventType::Expired:  // an aggressor's remainder: it never rested
      break;
  }
  route(owner, e);
}

template <OrderBook Book>
void Simulation<Book>::route(Participant& p, const Event& e) {
  queue_.push(p.reports.schedule(now_, p.latency_rng), ReportItem{p.id, e});
}

template <OrderBook Book>
void Simulation<Book>::publish() {
  FeedBatch batch = publisher_.publish(seq_, now_, events_);
  for (const FeedMessage& m : batch.messages) encode(feed_hash_, m);
  feed_messages_ += batch.messages.size();
  if (config_.check_feed) {
    if (!batch.messages.empty()) {
      if (auto problem = exchange_view_.apply(batch)) fail("gate A9: " + *problem);
    }
    if (auto problem = exchange_view_.compare(book_.snapshot())) {
      fail("gate A9: the book rebuilt from the feed differs from the engine: " + *problem);
    }
  }
  if (batch.messages.empty() || subscribers_.empty()) return;
  const auto shared = std::make_shared<const FeedBatch>(std::move(batch));
  for (Participant* p : subscribers_) {
    queue_.push(p->feed.schedule(now_, p->latency_rng), FeedItem{p->id, shared});
  }
}

template <OrderBook Book>
void Simulation<Book>::record_mid() {
  const std::optional<std::int64_t> mid = mid_x2(book_.top());
  if (mid && (mids_.empty() || mids_.back().mid_x2 != *mid)) {
    mids_.push_back(MidPoint{.time = now_, .mid_x2 = *mid});
  }
}

template <OrderBook Book>
std::optional<std::int64_t> Simulation<Book>::mid_at(TimeNs t) const {
  const auto after = std::upper_bound(mids_.begin(), mids_.end(), t,
                                      [](TimeNs time, const MidPoint& m) { return time < m.time; });
  if (after == mids_.begin()) return std::nullopt;
  return std::prev(after)->mid_x2;
}

// ---- exchange -> agents ------------------------------------------------------------------------

template <OrderBook Book>
void Simulation<Book>::deliver(const ReportItem& item) {
  Participant& p = at(item.participant);
  if (const std::optional<Fill> fill = our_fill(item.event, p.id)) p.delivered.apply(*fill);
  ++deliveries_;
  if (options_.on_delivery) {
    options_.on_delivery(
        Delivery{.time = now_,
                 .participant = p.id,
                 .feed = false,
                 .cmd_seq = item.event.cmd_seq,
                 .exchange_time = journal_.at(item.event.cmd_seq - 1).exchange_time,
                 .event_seq = item.event.event_seq});
  }
  p.agent->on_report(p.context, item.event);
  if (p.id == kMarketMaker && config_.check_invariants) check_strategy();
}

template <OrderBook Book>
void Simulation<Book>::deliver(const FeedItem& item) {
  Participant& p = at(item.participant);
  if (auto problem = p.book.apply(*item.batch)) {
    fail("participant " + std::to_string(p.id) + " client book: " + *problem);
  }
  ++deliveries_;
  if (options_.on_delivery) {
    options_.on_delivery(Delivery{.time = now_,
                                  .participant = p.id,
                                  .feed = true,
                                  .cmd_seq = item.batch->cmd_seq,
                                  .exchange_time = item.batch->time,
                                  .event_seq = 0});
  }
  p.agent->on_feed(p.context, *item.batch);
  if (p.id == kMarketMaker && config_.check_invariants) check_strategy();
}

template <OrderBook Book>
void Simulation<Book>::fire(const TimerItem& item) {
  Participant& p = at(item.participant);
  p.agent->on_timer(p.context, item.token);
  if (p.id == kMarketMaker && config_.check_invariants) check_strategy();
}

template <OrderBook Book>
void Simulation<Book>::control(Control c) {
  if (c == Control::EmergencyStop) {
    mm_.stopped = true;
    mm_.stop_time = now_;
    mm_.position_at_stop = at(kMarketMaker).truth.position();
    Participant& mm = at(kMarketMaker);
    mm.agent->on_control(mm.context, c);
  } else {
    trading_ = false;
    for (const auto& p : participants_) p->agent->on_control(p->context, c);
  }
  if (config_.check_invariants) check_strategy();
}

// ---- market maker ground truth -----------------------------------------------------------------

template <OrderBook Book>
Side Simulation<Book>::side_of(ClientOrderId cl_id) const {
  const auto it = sides_.find(cl_id);
  if (it == sides_.end()) fail("the market maker referred to an order it never sent");
  return it->second;
}

template <OrderBook Book>
void Simulation<Book>::withdrawn(ClientOrderId cl_id) {
  const auto it = withdrawing_.find(cl_id);
  if (it != withdrawing_.end() && --it->second == 0) withdrawing_.erase(it);
}

template <OrderBook Book>
void Simulation<Book>::market_maker_sent(const Command& command) {
  std::visit(detail::Overloaded{
                 [this](const NewOrder& c) {
                   sides_[c.cl_id] = c.side;
                   in_flight_[side_index(c.side)] += c.qty;
                   ++mm_.new_orders;
                 },
                 [this](const Replace& c) {
                   const Side side = side_of(c.orig_cl_id);
                   sides_[c.new_cl_id] = side;
                   in_flight_[side_index(side)] += c.qty;
                   ++withdrawing_[c.orig_cl_id];
                   ++mm_.replaces;
                 },
                 [this](const Cancel& c) {
                   ++withdrawing_[c.cl_id];
                   ++mm_.cancels;
                 },
                 [](const Reduce&) {},
             },
             command);
}

template <OrderBook Book>
void Simulation<Book>::market_maker_arrived(const Command& command) {
  std::visit(detail::Overloaded{
                 [this](const NewOrder& c) { in_flight_[side_index(c.side)] -= c.qty; },
                 [this](const Replace& c) {
                   in_flight_[side_index(side_of(c.orig_cl_id))] -= c.qty;
                   withdrawn(c.orig_cl_id);
                 },
                 [this](const Cancel& c) { withdrawn(c.cl_id); },
                 [](const Reduce&) {},
             },
             command);
}

template <OrderBook Book>
void Simulation<Book>::market_maker_filled(const Event& e) {
  const std::optional<Fill> ours = our_fill(e, kMarketMaker);
  if (!ours) fail("a market maker fill that is not its own");
  const Fill fill = *ours;
  fills_.push_back(MarketMakerFill{
      .time = now_,
      .side = fill.side,
      .price = fill.price,
      .qty = fill.qty,
      .maker = fill.maker,
      .mid_before_x2 = mids_.empty() ? std::nullopt : std::optional(mids_.back().mid_x2)});
  const Participant& mm = at(kMarketMaker);
  if (mid_x2(mm.book.top()) != fills_.back().mid_before_x2) ++mm_.stale_view_fills;
  mm_.max_view_lag = std::max(mm_.max_view_lag, seq_ - 1 - mm.book.last_cmd_seq());
  if (fill.maker && withdrawing_.contains(fill.cl_id)) ++mm_.cancel_fill_races;
  if (mm_.stopped) ++mm_.fills_after_stop;
}

// ---- checks ------------------------------------------------------------------------------------

template <OrderBook Book>
void Simulation<Book>::check_engine() const {
  if constexpr (requires(const Book& b) { b.check_invariants(); }) {
    if (auto problem = book_.check_invariants()) fail("engine invariant: " + *problem);
  }
}

template <OrderBook Book>
void Simulation<Book>::check_strategy() {
  const Participant& mm = at(kMarketMaker);
  const Exposure truth{
      .position = mm.truth.position(), .resting = mm.resting, .in_flight = in_flight_};
  if (auto problem = check_exposure(truth, mm.delivered.position(), strategy_->gateway())) {
    fail("market maker risk: " + *problem);
  }
}

template <OrderBook Book>
void Simulation<Book>::reconcile(const Participant& p) const {
  const Ledger& d = p.delivered;
  const Ledger& t = p.truth;
  if (d.position() != t.position() || d.cash() != t.cash() || d.fees() != t.fees() ||
      d.realized() != t.realized() || d.volume() != t.volume() || d.fills() != t.fills()) {
    fail("participant " + std::to_string(p.id) + ": delivered ledger (position " +
         std::to_string(d.position()) + ", cash " + std::to_string(d.cash()) +
         ") differs from the exchange (position " + std::to_string(t.position()) + ", cash " +
         std::to_string(t.cash()) + ")");
  }
  if (p.id == kMarketMaker) {
    const RiskGateway& gateway = strategy_->gateway();
    if (gateway.reserved(Side::Buy) != p.resting[0] ||
        gateway.reserved(Side::Sell) != p.resting[1]) {
      fail("after the drain the gateway reserves buy " +
           std::to_string(gateway.reserved(Side::Buy)) + ", sell " +
           std::to_string(gateway.reserved(Side::Sell)) + " but the book holds buy " +
           std::to_string(p.resting[0]) + ", sell " + std::to_string(p.resting[1]));
    }
  }
}

// ---- results -----------------------------------------------------------------------------------

template <OrderBook Book>
MarketMakerResult Simulation<Book>::market_maker_result() {
  MarketMakerResult m = mm_;
  const Ledger& ledger = at(kMarketMaker).delivered;
  const StrategyAgent::Stats& stats = strategy_->stats();
  m.position = ledger.position();
  m.cash = ledger.cash();
  m.fees = ledger.fees();
  m.realized = ledger.realized();
  m.volume = ledger.volume();
  m.fills = ledger.fills();
  m.mark_mid_x2 = stats.mark_mid_x2;
  m.mark_stale = stats.mark_stale;
  if (m.mark_mid_x2) m.equity = ledger.equity(*m.mark_mid_x2);
  m.max_drawdown = stats.max_drawdown;
  m.commands = stats.commands;
  m.risk_rejects = stats.refused;
  if (const auto* quoter = dynamic_cast<const MarketMaker*>(&strategy_->strategy())) {
    m.quoter = quoter->stats();
  }
  m.terminal = config_.terminal;
  m.flattened = stats.flatten_done;
  m.flatten_orders = stats.flatten_orders;
  m.residual = ledger.position();

  const std::int64_t tick_value = config_.engine.instrument.tick_value;
  for (const MarketMakerFill& f : fills_) {
    ++(f.maker ? m.maker_fills : m.taker_fills);
    if (f.mid_before_x2) {
      m.spread_capture =
          m.spread_capture + edge(f.side, *f.mid_before_x2, f.price, f.qty, tick_value);
    }
    for (std::size_t i = 0; i < kMarkoutHorizons.size(); ++i) {
      const TimeNs t = f.time + kMarkoutHorizons[i];
      if (t > now_) continue;
      const std::optional<std::int64_t> mid = mid_at(t);
      if (!mid) continue;
      m.markout_mid[i] = m.markout_mid[i] + edge(f.side, *mid, f.price, f.qty, tick_value);
      m.markout_fair[i] =
          m.markout_fair[i] + edge(f.side, 2 * fair_.at(t), f.price, f.qty, tick_value);
      ++m.markout_fills[i];
    }
  }
  return m;
}

template <OrderBook Book>
SimResult Simulation<Book>::finish() {
  SimResult r;
  r.engine = std::string(Book::kName);
  r.commands = seq_;
  r.events = event_count_;
  r.feed_messages = feed_messages_;
  r.deliveries = deliveries_;
  r.rejects = rejects_;
  r.end_time = now_;
  r.drained = queue_.empty();
  r.undrained = queue_.size();
  r.final_snapshot = book_.snapshot();
  r.command_hash = hash_commands(journal_);
  r.event_hash = event_hash_.value();
  r.state_hash = hash_state(r.final_snapshot);
  r.feed_hash = feed_hash_.value();
  r.final_fair = fair_.at(now_);
  r.final_mid_x2 = mid_x2(book_.top());

  Fnv1a64 ledgers;
  for (const auto& p : participants_) {
    if (r.drained) reconcile(*p);
    const Ledger& t = p->truth;
    r.participants.push_back(ParticipantResult{.id = p->id,
                                               .role = std::string(p->agent->role()),
                                               .commands = p->commands,
                                               .rejects = p->rejects,
                                               .position = t.position(),
                                               .cash = t.cash(),
                                               .fees = t.fees(),
                                               .volume = t.volume(),
                                               .fills = t.fills()});
    ledgers.u32(p->id);
    ledgers.i64(t.position());
    ledgers.i64(t.cash());
    ledgers.i64(t.fees());
    ledgers.i64(t.realized());
    ledgers.i64(t.volume());
    ledgers.u64(t.fills());
    ledgers.u64(p->commands);
    ledgers.u64(p->rejects);
  }
  r.ledger_hash = ledgers.value();
  r.market_maker = market_maker_result();

  const MarketMakerResult& m = r.market_maker;
  Fnv1a64 h;
  h.text("lob.sim.v1");
  for (const std::uint64_t part :
       {r.command_hash, r.event_hash, r.state_hash, r.feed_hash, r.ledger_hash}) {
    h.u64(part);
  }
  h.i64(r.end_time);
  h.boolean(r.drained);
  h.i64(r.final_fair);
  h.i64(m.equity ? m.equity->halves : 0);
  h.i64(m.max_drawdown.halves);
  h.i64(m.spread_capture.halves);
  for (std::size_t i = 0; i < kMarkoutHorizons.size(); ++i) {
    h.i64(m.markout_mid[i].halves);
    h.i64(m.markout_fair[i].halves);
    h.u64(m.markout_fills[i]);
  }
  for (const std::uint64_t count : m.risk_rejects) h.u64(count);
  h.u64(m.cancel_fill_races);
  h.u64(m.stale_view_fills);
  h.u64(m.max_view_lag);
  h.u64(m.too_late_rejects);
  h.u64(m.fills_after_stop);
  h.i64(m.residual);
  r.sim_hash = h.value();

  r.journal = std::move(journal_);
  r.event_log = std::move(event_log_);
  return r;
}

}  // namespace

template <OrderBook Book>
SimResult simulate(const SimConfig& config, SimOptions options) {
  auto simulation = std::make_unique<Simulation<Book>>(config, std::move(options));
  return simulation->run();
}

template SimResult simulate<ReferenceBook>(const SimConfig&, SimOptions);
template SimResult simulate<PooledBook>(const SimConfig&, SimOptions);
template SimResult simulate<LadderBook>(const SimConfig&, SimOptions);

SimResult simulate(std::string_view engine, const SimConfig& config, SimOptions options) {
  if (engine == ReferenceBook::kName) return simulate<ReferenceBook>(config, std::move(options));
  if (engine == PooledBook::kName) return simulate<PooledBook>(config, std::move(options));
  if (engine == LadderBook::kName) return simulate<LadderBook>(config, std::move(options));
  throw std::invalid_argument("unknown engine '" + std::string(engine) +
                              "' (expected reference, pooled or ladder)");
}

}  // namespace lob::sim
