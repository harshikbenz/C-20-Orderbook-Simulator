// The simulator: clock and channels, the fair value, the market maker's quoting and state machine,
// scripted cancel/fill races, the emergency stop, the end of the run, causality (gate A7), the
// journal, and determinism across seeds, engines and platforms (gate A10).
//
// Every simulate() call also runs the checks built into the simulator: gate A9 (the book rebuilt
// from the feed equals the engine after every command), the engine's invariants, the market
// maker's risk guarantee after every command and callback, and, after the drain, every
// participant's delivered ledger against the exchange's ground truth. Any failure throws.

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "lob/canonical.hpp"
#include "lob/journal.hpp"
#include "lob/replay.hpp"
#include "lob/sim/generator.hpp"
#include "lob/sim/scheduler.hpp"
#include "lob/sim/simulator.hpp"
#include "lob/sim/strategy.hpp"

namespace lob::sim {
namespace {

// ---- clock and channels ------------------------------------------------------------------------

TEST(Scheduler, PopsByTimeThenPhaseThenInsertion) {
  Scheduler queue;
  queue.push(20, TimerItem{.participant = 1, .token = 1});
  queue.push(10, TimerItem{.participant = 1, .token = 2});
  queue.push(10, ReportItem{.participant = 1, .event = Event{}});
  queue.push(10, ArrivalItem{.participant = 1, .command = Cancel{1, 1}});
  queue.push(10, TimerItem{.participant = 1, .token = 3});
  queue.push(10, ArrivalItem{.participant = 2, .command = Cancel{2, 1}});
  std::vector<std::pair<TimeNs, Phase>> order;
  std::vector<std::uint64_t> tokens;
  while (!queue.empty()) {
    const Scheduled item = queue.pop();
    order.emplace_back(item.time, item.phase);
    if (const auto* timer = std::get_if<TimerItem>(&item.payload)) tokens.push_back(timer->token);
    if (const auto* arrival = std::get_if<ArrivalItem>(&item.payload); arrival != nullptr) {
      tokens.push_back(100 + arrival->participant);
    }
  }
  const std::vector<std::pair<TimeNs, Phase>> expected{
      {10, Phase::Arrival},  {10, Phase::Arrival},  {10, Phase::Delivery},
      {10, Phase::Callback}, {10, Phase::Callback}, {20, Phase::Callback}};
  EXPECT_EQ(order, expected);
  EXPECT_EQ(tokens, (std::vector<std::uint64_t>{101, 102, 2, 3, 1}));
}

TEST(Channel, AnOrderSessionNeverReordersEvenWithJitter) {
  Xoshiro256ss rng(5);
  Channel orders(1'000, 5'000, /*strict=*/true);
  Channel reports(1'000, 5'000, /*strict=*/false);
  TimeNs previous_order = -1;
  TimeNs previous_report = -1;
  for (TimeNs now = 0; now < 50'000; now += 100) {  // sends far closer together than the jitter
    const TimeNs order = orders.schedule(now, rng);
    EXPECT_GE(order, now + 1'000);
    EXPECT_GT(order, previous_order) << "arrival_i > arrival_{i-1}";
    previous_order = order;
    const TimeNs report = reports.schedule(now, rng);
    EXPECT_GE(report, now + 1'000);
    EXPECT_GE(report, previous_report);
    previous_report = report;
  }
  Channel fixed(7, 0, true);
  EXPECT_EQ(fixed.schedule(0, rng), 7);
  EXPECT_EQ(fixed.schedule(0, rng), 8) << "two sends in the same instant arrive 1 ns apart";
}

TEST(FairValue, ThePathDoesNotDependOnHowItIsRead) {
  const FairValueConfig config{.initial = 1'000,
                               .step_ns = 1'000,
                               .move_per_mille = 400,
                               .jump_per_mille = 50,
                               .jump_ticks = 6};
  const FairBounds bounds{.floor = 900, .ceiling = 1'100};
  FairValue often(config, bounds, 42);
  FairValue once(config, bounds, 42);
  std::vector<Price> path;
  for (TimeNs t = 0; t <= 2'000'000; t += 999) path.push_back(often.at(t));
  EXPECT_EQ(once.at(2'000'000), path.back());
  for (TimeNs t = 0, i = 0; t <= 2'000'000; t += 999, ++i) {
    ASSERT_EQ(once.at(t), path[static_cast<std::size_t>(i)]) << "t=" << t;
  }
  EXPECT_GT(often.history().size(), 100U) << "the walk moves";
  for (const auto& [time, value] : often.history()) {
    EXPECT_GE(value, bounds.floor);
    EXPECT_LE(value, bounds.ceiling);
  }
}

// ---- market maker ------------------------------------------------------------------------------

TEST(MarketMakerQuote, FloorAndCeilingWithInventorySkew) {
  MarketMakerConfig config;  // h = 2, k = 0.01 tick/lot, size 10, cap 100
  using Q = MarketMaker::Quote;
  const auto bid = [&](std::int64_t mid_x2, Qty q) {
    return MarketMaker::quote(config, Side::Buy, mid_x2, q);
  };
  const auto ask = [&](std::int64_t mid_x2, Qty q) {
    return MarketMaker::quote(config, Side::Sell, mid_x2, q);
  };
  EXPECT_EQ(bid(200, 0), (Q{98, 10}));  // mid 100
  EXPECT_EQ(ask(200, 0), (Q{102, 10}));
  EXPECT_EQ(bid(201, 0), (Q{98, 10}));  // mid 100.5: floor(98.5), ceil(102.5)
  EXPECT_EQ(ask(201, 0), (Q{103, 10}));
  EXPECT_EQ(bid(200, 50), (Q{97, 10}));  // long 50 shifts both quotes down half a tick
  EXPECT_EQ(ask(200, 50), (Q{102, 10}));
  EXPECT_EQ(bid(200, -50), (Q{98, 10}));  // short 50 shifts them up
  EXPECT_EQ(ask(200, -50), (Q{103, 10}));
  EXPECT_EQ(bid(200, 95), (Q{97, 5})) << "only up to the inventory cap";
  EXPECT_EQ(bid(200, 100), std::nullopt);
  EXPECT_EQ(ask(200, -100), std::nullopt);
  EXPECT_EQ(ask(200, 100), (Q{101, 10}));  // skew 1 tick: ceil(100 + 2 - 1)
  EXPECT_EQ(bid(4, 0), std::nullopt) << "no price below 1";
}

// A StrategyContext the test drives by hand: a real gateway, ledger and client book.
class FakeContext final : public StrategyContext {
 public:
  FakeContext()
      : risk_(kMarketMaker, RiskLimits{.max_order_qty = 50,
                                       .max_open_orders = 4,
                                       .collar_ticks = 50,
                                       .max_position = 100}) {}

  [[nodiscard]] TimeNs now() const override { return now_; }
  [[nodiscard]] ParticipantId participant() const override { return kMarketMaker; }
  [[nodiscard]] bool trading() const override { return true; }
  [[nodiscard]] const FeedBook& book() const override { return book_; }
  [[nodiscard]] const Ledger& ledger() const override { return ledger_; }
  [[nodiscard]] const RiskGateway& risk() const override { return risk_; }
  [[nodiscard]] ClientOrderId next_cl_id() override { return ++last_cl_id_; }
  RiskReject send(const Command& command) override {
    const RiskReject refused = risk_.admit(command, ledger_.position(), mid_x2(book_.top()));
    if (refused == RiskReject::None) sent.push_back(command);
    return refused;
  }
  void set_timer(TimeNs at, std::uint64_t /*token*/) override { timers.push_back(at); }

  void add(OrderId id, Side side, Price price, Qty qty) {
    apply(FeedType::Add, id, side, price, qty, qty);
  }
  void remove(OrderId id, Side side, Price price, Qty qty) {
    apply(FeedType::Delete, id, side, price, qty, 0);
  }
  void report(Strategy& strategy, const Event& e) {
    risk_.on_report(e);
    if (const std::optional<Fill> fill = our_fill(e, kMarketMaker)) ledger_.apply(*fill);
    strategy.on_report(*this, e);
  }

  TimeNs now_ = 0;
  std::vector<Command> sent;
  std::vector<TimeNs> timers;

 private:
  void apply(FeedType type, OrderId id, Side side, Price price, Qty qty, Qty leaves) {
    const FeedMessage m{.feed_seq = ++feed_seq_,
                        .cmd_seq = feed_seq_,
                        .time = now_,
                        .type = type,
                        .order_id = id,
                        .side = side,
                        .price = price,
                        .qty = qty,
                        .leaves = leaves};
    ASSERT_EQ(book_.apply(m), std::nullopt);
  }

  FeedBook book_;
  Ledger ledger_{LedgerConfig{}};
  RiskGateway risk_;
  ClientOrderId last_cl_id_ = 0;
  FeedSeq feed_seq_ = 0;
};

Event report(EventType type, CommandKind cmd, ClientOrderId cl_id, OrderId order_id, Side side,
             Price price, Qty qty, Qty leaves) {
  Event e;
  e.type = type;
  e.cmd = cmd;
  e.participant = kMarketMaker;
  e.cl_id = cl_id;
  e.order_id = order_id;
  e.side = side;
  e.price = price;
  e.qty = qty;
  e.leaves = leaves;
  return e;
}

TEST(MarketMaker, QuotesRequotesThrottlesAndIgnoresStaleReports) {
  FakeContext ctx;
  MarketMaker mm{MarketMakerConfig{}};
  ctx.add(1001, Side::Buy, 99, 5);  // the market: 99 / 101
  ctx.add(1002, Side::Sell, 101, 5);
  mm.on_market_data(ctx, FeedBatch{});
  ASSERT_EQ(ctx.sent.size(), 2U);
  const auto* bid = std::get_if<NewOrder>(ctx.sent.data());
  const auto* ask = std::get_if<NewOrder>(&ctx.sent[1]);
  ASSERT_TRUE(bid != nullptr && ask != nullptr);
  EXPECT_EQ(bid->price, 98);
  EXPECT_EQ(ask->price, 102);
  EXPECT_TRUE(bid->post_only);
  EXPECT_EQ(bid->cl_id, 1U);
  EXPECT_EQ(ask->cl_id, 2U);

  // Both rest; our own orders in the feed do not move the market mid.
  ctx.report(mm, report(EventType::Ack, CommandKind::New, 1, 5001, Side::Buy, 98, 10, 10));
  ctx.report(mm, report(EventType::Rested, CommandKind::New, 1, 5001, Side::Buy, 98, 10, 10));
  ctx.report(mm, report(EventType::Ack, CommandKind::New, 2, 5002, Side::Sell, 102, 10, 10));
  ctx.report(mm, report(EventType::Rested, CommandKind::New, 2, 5002, Side::Sell, 102, 10, 10));
  ctx.add(5001, Side::Buy, 98, 10);
  ctx.add(5002, Side::Sell, 102, 10);
  mm.on_market_data(ctx, FeedBatch{});
  EXPECT_EQ(ctx.sent.size(), 2U) << "nothing changed, nothing sent";

  // The ask moves up a tick within the throttle interval: wait for the timer.
  ctx.now_ = 500'000;
  ctx.remove(1002, Side::Sell, 101, 5);
  ctx.add(1003, Side::Sell, 103, 5);
  mm.on_market_data(ctx, FeedBatch{});
  EXPECT_EQ(ctx.sent.size(), 2U);
  EXPECT_EQ(ctx.timers, (std::vector<TimeNs>{1'000'000}));
  EXPECT_EQ(mm.stats().throttled, 1U);
  ctx.now_ = 1'000'000;
  mm.on_timer(ctx, 1);
  ASSERT_EQ(ctx.sent.size(), 4U) << "mid 101: replace both quotes";
  const auto* move_bid = std::get_if<Replace>(&ctx.sent[2]);
  const auto* move_ask = std::get_if<Replace>(&ctx.sent[3]);
  ASSERT_TRUE(move_bid != nullptr && move_ask != nullptr);
  EXPECT_EQ(move_bid->orig_cl_id, 1U);
  EXPECT_EQ(move_bid->new_cl_id, 3U);
  EXPECT_EQ(move_bid->price, 99);
  EXPECT_EQ(move_ask->price, 103);
  EXPECT_EQ(ctx.risk().reserved(Side::Buy), 20) << "old and new both reserved while pending";

  ctx.report(mm, report(EventType::Replaced, CommandKind::Replace, 1, 5001, Side::Buy, 98, 10, 0));
  ctx.report(mm, report(EventType::Ack, CommandKind::Replace, 3, 5003, Side::Buy, 99, 10, 10));
  ctx.report(mm, report(EventType::Rested, CommandKind::Replace, 3, 5003, Side::Buy, 99, 10, 10));
  ctx.report(mm,
             report(EventType::Replaced, CommandKind::Replace, 2, 5002, Side::Sell, 102, 10, 0));
  ctx.report(mm, report(EventType::Ack, CommandKind::Replace, 4, 5004, Side::Sell, 103, 10, 10));
  ctx.report(mm, report(EventType::Rested, CommandKind::Replace, 4, 5004, Side::Sell, 103, 10, 10));
  EXPECT_EQ(ctx.risk().reserved(Side::Buy), 10);
  ctx.remove(5001, Side::Buy, 98, 10);
  ctx.add(5003, Side::Buy, 99, 10);
  ctx.remove(5002, Side::Sell, 102, 10);
  ctx.add(5004, Side::Sell, 103, 10);

  // A late report about the first quote version changes nothing.
  const std::uint64_t stale_before = mm.stats().stale;
  ctx.report(mm, report(EventType::Reject, CommandKind::Cancel, 1, 0, Side::Buy, 0, 0, 0));
  EXPECT_EQ(mm.stats().stale, stale_before + 1);
  EXPECT_EQ(ctx.sent.size(), 4U);

  // A fill: long 4 skews the bid down to 98 (floor(101 - 2 - 0.04)) at full size.
  ctx.now_ = 2'000'000;
  Event fill;
  fill.type = EventType::Trade;
  fill.cmd = CommandKind::New;
  fill.participant = 9;
  fill.side = Side::Sell;
  fill.price = 99;
  fill.qty = 4;
  fill.other_participant = kMarketMaker;
  fill.other_cl_id = 3;
  fill.other_order_id = 5003;
  fill.other_leaves = 6;
  ctx.report(mm, fill);
  ASSERT_EQ(ctx.sent.size(), 5U) << "a fill triggers a requote";
  const auto* after_fill = std::get_if<Replace>(&ctx.sent[4]);
  ASSERT_NE(after_fill, nullptr);
  EXPECT_EQ(after_fill->orig_cl_id, 3U) << "it targets the current quote version";
  EXPECT_EQ(after_fill->price, 98);
  EXPECT_EQ(after_fill->qty, 10);
  EXPECT_EQ(ctx.ledger().position(), 4);
}

// ---- scripted races ----------------------------------------------------------------------------

using Steps = std::vector<std::pair<TimeNs, Command>>;

struct ScriptLog {
  std::vector<RiskReject> results;  // the gateway's answer to each step
  std::vector<Qty> reserved_buy;    // the buy reservation right after each step
  std::vector<std::pair<TimeNs, Event>> reports;
};

// A strategy that sends fixed commands at fixed times.
class Script final : public Strategy {
 public:
  Script(Steps steps, std::shared_ptr<ScriptLog> log)
      : steps_(std::move(steps)), log_(std::move(log)) {}
  [[nodiscard]] std::string_view name() const override { return "script"; }
  void on_start(StrategyContext& c) override {
    for (std::size_t i = 0; i < steps_.size(); ++i) c.set_timer(steps_[i].first, i);
  }
  void on_timer(StrategyContext& c, std::uint64_t token) override {
    log_->results.push_back(c.send(steps_[token].second));
    log_->reserved_buy.push_back(c.risk().reserved(Side::Buy));
  }
  void on_report(StrategyContext& c, const Event& e) override {
    log_->reports.emplace_back(c.now(), e);
  }

 private:
  Steps steps_;
  std::shared_ptr<ScriptLog> log_;
};

// A counterparty that sends fixed commands at fixed times.
class Counterparty final : public Agent {
 public:
  explicit Counterparty(Steps steps) : steps_(std::move(steps)) {}
  [[nodiscard]] std::string_view role() const override { return "counterparty"; }
  void on_start(Context& c) override {
    for (std::size_t i = 0; i < steps_.size(); ++i) c.set_timer(steps_[i].first, i);
  }
  void on_timer(Context& c, std::uint64_t token) override { c.send(steps_[token].second); }

 private:
  Steps steps_;
};

constexpr ParticipantId kUs = kMarketMaker;
constexpr ParticipantId kThem = 2;  // the first participant after the market maker
constexpr TimeNs kUs1 = 1'000;      // one microsecond

Command limit(ParticipantId p, ClientOrderId id, Side side, Price price, Qty qty) {
  return NewOrder{.participant = p,
                  .cl_id = id,
                  .side = side,
                  .type = OrderType::Limit,
                  .tif = Tif::Gtc,
                  .post_only = p == kUs,
                  .price = price,
                  .qty = qty};
}
Command market(ParticipantId p, ClientOrderId id, Side side, Qty qty) {
  return NewOrder{.participant = p,
                  .cl_id = id,
                  .side = side,
                  .type = OrderType::Market,
                  .tif = Tif::Ioc,
                  .post_only = false,
                  .price = 0,
                  .qty = qty};
}

// Only the market maker (50 us each way) and a scripted counterparty (20 us each way): the
// counterparty's market order, sent 10 us after our cancel, arrives 20 us before it.
SimConfig quiet() {
  SimConfig c;
  c.duration_ns = 10'000 * kUs1;
  c.drain_ns = 10'000 * kUs1;
  c.background.participants = 0;
  c.informed.participants = 0;
  c.invalid.interval_ns = 0;
  return c;
}

struct Race {
  SimResult result;
  std::shared_ptr<ScriptLog> log;
};

Race run_script(const SimConfig& config, Steps ours, Steps theirs) {
  auto log = std::make_shared<ScriptLog>();
  SimOptions options;
  options.strategy = [steps = std::move(ours), log] {
    return std::make_unique<Script>(steps, log);
  };
  options.agents.push_back(std::make_unique<Counterparty>(std::move(theirs)));
  options.agent_latency = Latency{
      .order_ns = 20 * kUs1, .market_data_ns = 20 * kUs1, .report_ns = 20 * kUs1, .jitter_ns = 0};
  return Race{.result = simulate<ReferenceBook>(config, std::move(options)), .log = log};
}

Steps market_around_100() {  // a two-sided market, so the gateway's collar has a reference
  return {{100 * kUs1, limit(kThem, 1, Side::Sell, 105, 5)},
          {100 * kUs1, limit(kThem, 2, Side::Buy, 95, 5)}};
}

std::vector<EventType> types(const ScriptLog& log) {
  std::vector<EventType> out;
  for (const auto& [time, e] : log.reports) out.push_back(e.type);
  return out;
}

TEST(CancelFillRace, PartFillsBeforeTheCancelArrivesAndStaysFilled) {
  Steps theirs = market_around_100();
  theirs.emplace_back(2'000 * kUs1, market(kThem, 3, Side::Sell, 4));  // arrives at 2,020 us
  const Race race = run_script(quiet(),
                               {{1'000 * kUs1, limit(kUs, 1, Side::Buy, 100, 10)},
                                {1'990 * kUs1, Cancel{kUs, 1}}},  // arrives at 2,040 us
                               theirs);
  EXPECT_EQ(race.log->results, (std::vector<RiskReject>{RiskReject::None, RiskReject::None}));
  EXPECT_EQ(race.log->reserved_buy, (std::vector<Qty>{10, 10}))
      << "sending the cancel releases nothing";
  EXPECT_EQ(types(*race.log), (std::vector<EventType>{EventType::Ack, EventType::Rested,
                                                      EventType::Trade, EventType::Cancelled}));
  EXPECT_EQ(race.log->reports[2].first, 2'070 * kUs1) << "we hear of the fill after cancelling";
  EXPECT_EQ(race.log->reports[3].second.qty, 6);
  const MarketMakerResult& mm = race.result.market_maker;
  EXPECT_EQ(mm.position, 4);
  EXPECT_EQ(mm.cash, -400);
  EXPECT_EQ(mm.cancel_fill_races, 1U);
  EXPECT_EQ(mm.too_late_rejects, 0U);
  EXPECT_TRUE(race.result.drained);
}

TEST(CancelFillRace, AFullFillBeatsTheCancelWhichIsRejected) {
  Steps theirs = market_around_100();
  theirs.emplace_back(2'000 * kUs1, market(kThem, 3, Side::Sell, 10));
  const Race race = run_script(
      quiet(), {{1'000 * kUs1, limit(kUs, 1, Side::Buy, 100, 10)}, {1'990 * kUs1, Cancel{kUs, 1}}},
      theirs);
  EXPECT_EQ(types(*race.log), (std::vector<EventType>{EventType::Ack, EventType::Rested,
                                                      EventType::Trade, EventType::Reject}));
  EXPECT_EQ(race.log->reports[3].second.reject, RejectCode::UnknownOrder);
  EXPECT_EQ(race.result.market_maker.position, 10);
  EXPECT_EQ(race.result.market_maker.cancel_fill_races, 1U);
  EXPECT_EQ(race.result.market_maker.too_late_rejects, 1U);
}

TEST(CancelFillRace, AReplaceKeepsBothOrdersReservedUntilItsReport) {
  Steps theirs = market_around_100();
  theirs.emplace_back(2'000 * kUs1, market(kThem, 3, Side::Sell, 4));
  const Race race = run_script(quiet(),
                               {{1'000 * kUs1, limit(kUs, 1, Side::Buy, 100, 10)},
                                {1'990 * kUs1, Replace{.participant = kUs,
                                                       .orig_cl_id = 1,
                                                       .new_cl_id = 2,
                                                       .post_only = true,
                                                       .price = 99,
                                                       .qty = 10}}},
                               theirs);
  EXPECT_EQ(race.log->reserved_buy, (std::vector<Qty>{10, 20}));
  EXPECT_EQ(types(*race.log),
            (std::vector<EventType>{EventType::Ack, EventType::Rested, EventType::Trade,
                                    EventType::Replaced, EventType::Ack, EventType::Rested,
                                    // the end of trading cancels the replacement
                                    EventType::Cancelled}));
  EXPECT_EQ(race.log->reports[3].second.qty, 6) << "the replace removed what was left";
  EXPECT_EQ(race.result.market_maker.position, 4);
  EXPECT_EQ(race.result.market_maker.cancel_fill_races, 1U);
}

TEST(EmergencyStop, CannotEraseAFillAlreadyInFlight) {
  SimConfig config = quiet();
  config.emergency_stop_ns = 2'010 * kUs1;  // between their send and its arrival
  Steps theirs = market_around_100();
  theirs.emplace_back(2'000 * kUs1, market(kThem, 3, Side::Sell, 4));
  const Race race = run_script(config,
                               {{1'000 * kUs1, limit(kUs, 1, Side::Buy, 100, 10)},
                                {3'000 * kUs1, limit(kUs, 2, Side::Buy, 99, 10)}},
                               theirs);
  EXPECT_EQ(race.log->results, (std::vector<RiskReject>{RiskReject::None, RiskReject::Stopped}));
  const MarketMakerResult& mm = race.result.market_maker;
  EXPECT_TRUE(mm.stopped);
  EXPECT_EQ(mm.position_at_stop, 0);
  EXPECT_EQ(mm.fills_after_stop, 1U) << "the stop's cancel arrives after the market order";
  EXPECT_EQ(mm.position, 4);
  EXPECT_EQ(mm.risk_rejects[static_cast<std::size_t>(RiskReject::Stopped)], 1U);
  EXPECT_EQ(types(*race.log), (std::vector<EventType>{EventType::Ack, EventType::Rested,
                                                      EventType::Trade, EventType::Cancelled}));
}

TEST(EndOfRun, FlatteningSendsAMarketOrderAndReportsTheResidual) {
  SimConfig config = quiet();
  config.terminal = Terminal::Flatten;
  Steps theirs = market_around_100();  // 5 bid at 95 remain to sell into
  theirs.emplace_back(2'000 * kUs1, market(kThem, 3, Side::Sell, 8));
  const Race race = run_script(config, {{1'000 * kUs1, limit(kUs, 1, Side::Buy, 100, 10)}}, theirs);
  const MarketMakerResult& mm = race.result.market_maker;
  EXPECT_TRUE(mm.flattened);
  EXPECT_EQ(mm.flatten_orders, 1U);
  EXPECT_EQ(mm.residual, 3) << "long 8, and only 5 lots bid";
  EXPECT_EQ(mm.cash, -800 + 5 * 95);

  config.terminal = Terminal::MarkToMarket;
  const Race kept = run_script(config, {{1'000 * kUs1, limit(kUs, 1, Side::Buy, 100, 10)}}, theirs);
  EXPECT_FALSE(kept.result.market_maker.flattened);
  EXPECT_EQ(kept.result.market_maker.residual, 8);
  ASSERT_TRUE(kept.result.market_maker.equity.has_value());
  // Marked at the last mid it saw, (95 + 105) / 2: -800 + 8 * 100.
  EXPECT_EQ(kept.result.market_maker.equity->to_string(), "0");
}

// ---- whole runs --------------------------------------------------------------------------------

SimConfig busy(std::uint64_t seed) {
  SimConfig c;
  c.seed = seed;
  c.duration_ns = 100'000'000;
  c.drain_ns = 50'000'000;
  c.background.participants = 4;
  c.background.mean_interval_ns = 200'000;
  c.background.burst_every_ns = 20'000'000;
  c.background.burst_length_ns = 2'000'000;
  c.invalid.interval_ns = 2'000'000;
  c.fair.jump_per_mille = 20;
  c.fee_per_fill = 1;
  return c;
}

TEST(Simulation, ABusyRunIsCleanAndReconciled) {
  const SimResult r = simulate<ReferenceBook>(busy(1));
  EXPECT_TRUE(r.drained);
  EXPECT_GT(r.commands, 1'000U);
  EXPECT_EQ(r.command_hash, hash_commands(r.journal));
  EXPECT_EQ(r.event_hash, hash_events(r.event_log));
  EXPECT_EQ(r.state_hash, hash_state(r.final_snapshot));
  const MarketMakerResult& mm = r.market_maker;
  EXPECT_GT(mm.fills, 0U);
  EXPECT_EQ(mm.fees, static_cast<std::int64_t>(mm.fills)) << "fee 1 per fill";
  EXPECT_EQ(mm.position, r.participants[0].position) << "the strategy's ledger is the truth";
  EXPECT_EQ(mm.cash, r.participants[0].cash);
  EXPECT_EQ(r.participants[0].role, "market_maker");
  // The invalid-command participant is last; every one of its commands is rejected.
  const ParticipantResult& invalid = r.participants.back();
  EXPECT_EQ(invalid.role, "invalid");
  EXPECT_GT(invalid.commands, 10U);
  EXPECT_EQ(invalid.rejects, invalid.commands);
  // The end of trading cancels every quote.
  for (const auto& level : r.final_snapshot.bids) {
    for (const auto& order : level.orders) EXPECT_NE(order.participant, kMarketMaker);
  }
}

// Gate A7: a participant learns of an event only after the event's channel delay, and every
// channel delivers in order.
TEST(Simulation, NoParticipantSeesAnEventBeforeItsDelay) {
  SimConfig config = busy(3);
  config.market_maker.latency.jitter_ns = 30'000;
  config.background.latency.jitter_ns = 10'000;
  config.informed.latency.jitter_ns = 5'000;
  std::map<ParticipantId, Latency> latency;
  latency[kMarketMaker] = config.market_maker.latency;
  for (ParticipantId p = 2; p <= 1 + config.background.participants; ++p) {
    latency[p] = config.background.latency;
  }
  latency[2 + config.background.participants] = config.informed.latency;
  latency[3 + config.background.participants] = config.invalid.latency;

  struct Last {
    Seq feed = 0;
    Seq report_cmd = 0;
    EventSeq report_event = 0;
  };
  std::map<ParticipantId, Last> last;
  std::uint64_t feeds = 0;
  std::uint64_t reports = 0;
  SimOptions options;
  options.on_delivery = [&](const Delivery& d) {
    const Latency& l = latency.at(d.participant);
    Last& seen = last[d.participant];
    if (d.feed) {
      ++feeds;
      EXPECT_GE(d.time, d.exchange_time + l.market_data_ns);
      EXPECT_GT(d.cmd_seq, seen.feed) << "market data in order, no batch twice";
      seen.feed = d.cmd_seq;
    } else {
      ++reports;
      EXPECT_GE(d.time, d.exchange_time + l.report_ns);
      EXPECT_GE(d.cmd_seq, seen.report_cmd);
      EXPECT_GT(d.event_seq, seen.report_event) << "reports in order";
      seen.report_cmd = d.cmd_seq;
      seen.report_event = d.event_seq;
    }
  };
  const SimResult r = simulate<PooledBook>(config, std::move(options));
  EXPECT_GT(feeds, 1'000U);
  EXPECT_GT(reports, 1'000U);
  EXPECT_EQ(feeds + reports, r.deliveries);
}

// A strategy that runs the market maker and checks, in every callback, that its client book holds
// nothing the exchange published less than its market-data delay ago.
class Spy final : public Strategy {
 public:
  Spy(const MarketMakerConfig& config, std::shared_ptr<std::vector<std::pair<TimeNs, Seq>>> seen)
      : inner_(config), seen_(std::move(seen)) {}
  [[nodiscard]] std::string_view name() const override { return "spy"; }
  void on_market_data(StrategyContext& c, const FeedBatch& b) override {
    look(c);
    inner_.on_market_data(c, b);
  }
  void on_report(StrategyContext& c, const Event& e) override {
    look(c);
    inner_.on_report(c, e);
  }
  void on_timer(StrategyContext& c, std::uint64_t t) override {
    look(c);
    inner_.on_timer(c, t);
  }
  void on_end(StrategyContext& c) override { inner_.on_end(c); }

 private:
  void look(const StrategyContext& c) { seen_->emplace_back(c.now(), c.book().last_cmd_seq()); }
  MarketMaker inner_;
  std::shared_ptr<std::vector<std::pair<TimeNs, Seq>>> seen_;
};

TEST(Simulation, TheStrategyBookLagsTheExchangeByItsDelay) {
  SimConfig config = busy(4);
  config.market_maker.latency = Latency{
      .order_ns = 40'000, .market_data_ns = 70'000, .report_ns = 30'000, .jitter_ns = 25'000};
  auto seen = std::make_shared<std::vector<std::pair<TimeNs, Seq>>>();
  SimOptions options;
  options.strategy = [&config, seen] { return std::make_unique<Spy>(config.market_maker, seen); };
  const SimResult r = simulate<LadderBook>(config, std::move(options));
  ASSERT_GT(seen->size(), 1'000U);
  // The commands that changed the book, so published a feed batch.
  std::vector<bool> published(r.commands + 1, false);
  for (const Event& e : r.event_log) {
    if (e.type != EventType::Ack && e.type != EventType::Reject && e.type != EventType::Expired) {
      published[e.cmd_seq] = true;
    }
  }
  Seq due = 0;  // the newest published command that must have reached the client book by now
  std::size_t next = 0;
  for (const auto& [now, last_seq] : *seen) {  // in time order
    if (last_seq != 0) {
      EXPECT_LE(r.journal.at(last_seq - 1).exchange_time + 70'000, now)
          << "the client book holds command " << last_seq << " too early";
    }
    // Nor is it staler than the delay plus the jitter allow.
    while (next < r.journal.size() && r.journal[next].exchange_time + 70'000 + 25'000 < now) {
      if (published[r.journal[next].seq]) due = r.journal[next].seq;
      ++next;
    }
    EXPECT_GE(last_seq, due) << "at t=" << now;
  }
}

TEST(Simulation, TheJournalRecoversToTheSameHashesOnAnotherEngine) {
  const SimConfig config = busy(5);
  const SimResult r = simulate<PooledBook>(config);
  std::stringstream journal;
  JournalWriter writer(journal, JournalHeader{.config = config.engine, .seed = config.seed});
  for (const Envelope& envelope : r.journal) ASSERT_TRUE(writer.append(envelope));
  RecoverOptions options;
  options.engine = "ladder";
  options.check_invariants = true;
  const ReplaySummary replayed = recover(journal, options);
  ASSERT_EQ(replayed.status, ReplayStatus::Ok) << replayed.message;
  EXPECT_EQ(replayed.commands, r.commands);
  EXPECT_EQ(replayed.events_hash, r.event_hash);
  EXPECT_EQ(replayed.state_hash, r.state_hash);
}

// Gate A10: the run is a function of the configuration alone.
TEST(Simulation, SameSeedSameRunOnEveryEngine) {
  const SimResult reference = simulate<ReferenceBook>(busy(6));
  const SimResult pooled = simulate<PooledBook>(busy(6));
  const SimResult ladder = simulate<LadderBook>(busy(6));
  EXPECT_EQ(reference.sim_hash, pooled.sim_hash);
  EXPECT_EQ(reference.sim_hash, ladder.sim_hash);
  EXPECT_EQ(reference.journal, ladder.journal);
  const SimResult again = simulate("reference", busy(6));
  EXPECT_EQ(again.sim_hash, reference.sim_hash);
  EXPECT_NE(simulate<ReferenceBook>(busy(7)).sim_hash, reference.sim_hash);
}

TEST(Simulation, RejectsBadConfigurationsAndAgents) {
  SimConfig config = quiet();
  config.market_maker.latency.order_ns = 0;
  EXPECT_THROW((void)simulate<ReferenceBook>(config), std::invalid_argument);
  config = quiet();
  config.engine.capacity.max_participants = 1;
  SimOptions options;
  options.agents.push_back(std::make_unique<Counterparty>(Steps{}));
  EXPECT_THROW((void)simulate<ReferenceBook>(config, std::move(options)), std::invalid_argument);
  EXPECT_THROW((void)simulate("fast", quiet()), std::invalid_argument);
  // An agent may only send for itself.
  SimOptions impostor;
  impostor.agents.push_back(std::make_unique<Counterparty>(Steps{{kUs1, Cancel{kUs, 1}}}));
  EXPECT_THROW((void)simulate<ReferenceBook>(quiet(), std::move(impostor)), std::logic_error);
}

TEST(CheckExposure, CatchesAReservationReleasedTooEarly) {
  RiskGateway gateway(kUs, RiskLimits{});
  ASSERT_EQ(gateway.admit(limit(kUs, 1, Side::Buy, 100, 10), 0, 200), RiskReject::None);
  // Truth: the order is resting with 10.
  const Exposure resting{.position = 0, .resting = {10, 0}, .in_flight = {0, 0}};
  EXPECT_EQ(check_exposure(resting, 0, gateway), std::nullopt);
  // A gateway that had already released it (as if on sending the cancel) would be caught.
  RiskGateway early(kUs, RiskLimits{});
  EXPECT_NE(check_exposure(resting, 0, early), std::nullopt);
  // An undelivered fill is still inside the reservation.
  const Exposure filled{.position = 4, .resting = {6, 0}, .in_flight = {0, 0}};
  EXPECT_EQ(check_exposure(filled, 0, gateway), std::nullopt);
  const Exposure sell_side{.position = 0, .resting = {10, 5}, .in_flight = {0, 0}};
  EXPECT_NE(check_exposure(sell_side, 0, gateway), std::nullopt) << "an untracked sell";
}

}  // namespace
}  // namespace lob::sim
