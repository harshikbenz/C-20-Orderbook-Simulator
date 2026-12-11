#pragma once

// Trading strategies and the gateway they trade through.
//
// A Strategy sees only what a real one would: its delayed client book, its own execution reports,
// the ledger of its delivered fills, and its risk gateway. It never sees the fair value or the
// exchange's live book. Every command it sends goes through the RiskGateway first; a refusal is
// returned at once (local and synchronous) and nothing is sent.
//
// StrategyAgent is the participant that hosts a strategy. On each delivery it updates the gateway,
// then marks the ledger to the observed mid (equity, peak, drawdown), then calls the strategy, so
// the strategy always acts on a consistent view. It also runs the emergency stop (stop the gateway,
// cancel everything outstanding) and the end of the run (cancel everything, then either keep the
// inventory and mark it, or flatten it with market IOC orders and report what is left).
//
// MarketMaker is the spec's inventory-aware quoter. With m the market mid (excluding its own
// quotes), q its inventory, h the half-spread and k the skew:
//
//   bid = floor(m - h - k q)    ask = ceil(m + h - k q)
//
// computed in exact integers (k is in milliticks per lot). If the gateway refuses a quote, that
// side stays out of the market until the inventory changes, rather than asking again on every
// update. Each side holds at most one order, and
// moves through Idle -> PendingNew -> Live -> PendingReplace / PendingCancel. Client order IDs
// version the quotes, so a late report for an older quote is ignored. It requotes only when the
// target price or size changes or after a fill, at most once per throttle interval.

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string_view>

#include "lob/commands.hpp"
#include "lob/events.hpp"
#include "lob/sim/agent.hpp"
#include "lob/sim/config.hpp"
#include "lob/sim/feed.hpp"
#include "lob/sim/ledger.hpp"
#include "lob/sim/risk.hpp"
#include "lob/types.hpp"

namespace lob::sim {

class StrategyContext {
 public:
  StrategyContext(const StrategyContext&) = delete;
  StrategyContext& operator=(const StrategyContext&) = delete;
  StrategyContext(StrategyContext&&) = delete;
  StrategyContext& operator=(StrategyContext&&) = delete;
  virtual ~StrategyContext() = default;

  [[nodiscard]] virtual TimeNs now() const = 0;
  [[nodiscard]] virtual ParticipantId participant() const = 0;
  [[nodiscard]] virtual bool trading() const = 0;
  [[nodiscard]] virtual const FeedBook& book() const = 0;
  [[nodiscard]] virtual const Ledger& ledger() const = 0;
  [[nodiscard]] virtual const RiskGateway& risk() const = 0;
  [[nodiscard]] virtual ClientOrderId next_cl_id() = 0;
  // Checks the command with the gateway; sends it only if the result is RiskReject::None.
  virtual RiskReject send(const Command& command) = 0;
  virtual void set_timer(TimeNs at, std::uint64_t token) = 0;

 protected:
  StrategyContext() = default;
};

class Strategy {
 public:
  Strategy(const Strategy&) = delete;
  Strategy& operator=(const Strategy&) = delete;
  Strategy(Strategy&&) = delete;
  Strategy& operator=(Strategy&&) = delete;
  virtual ~Strategy() = default;

  [[nodiscard]] virtual std::string_view name() const = 0;
  virtual void on_start(StrategyContext& /*context*/) {}
  virtual void on_market_data(StrategyContext& /*context*/, const FeedBatch& /*batch*/) {}
  virtual void on_report(StrategyContext& /*context*/, const Event& /*event*/) {}
  virtual void on_timer(StrategyContext& /*context*/, std::uint64_t /*token*/) {}
  // The gateway has stopped; its outstanding orders are being cancelled.
  virtual void on_stop(StrategyContext& /*context*/) {}
  // Trading has ended; outstanding orders are being cancelled.
  virtual void on_end(StrategyContext& /*context*/) {}

 protected:
  Strategy() = default;
};

class MarketMaker final : public Strategy {
 public:
  struct Quote {
    Price price{};
    Qty qty{};
    friend bool operator==(const Quote&, const Quote&) = default;
  };
  struct Stats {
    std::uint64_t updates = 0;    // requotes that sent at least one command
    std::uint64_t throttled = 0;  // updates deferred by the throttle
    std::uint64_t refused = 0;    // commands the gateway refused
    std::uint64_t stale = 0;      // reports for quotes it no longer tracks
    std::uint64_t skewed = 0;     // updates where inventory moved a price off the flat quote
    std::uint64_t capped = 0;     // updates where the inventory cap shrank or withheld a side
  };

  explicit MarketMaker(const MarketMakerConfig& config) : config_(config) {}

  // The quote for one side, from twice the market mid and the inventory; nullopt for no quote
  // (the inventory cap is reached, or the price would be below 1).
  [[nodiscard]] static std::optional<Quote> quote(const MarketMakerConfig& config, Side side,
                                                  std::int64_t mid_x2, Qty position) noexcept;

  [[nodiscard]] std::string_view name() const override { return "market_maker"; }
  void on_market_data(StrategyContext& context, const FeedBatch& batch) override;
  void on_report(StrategyContext& context, const Event& event) override;
  void on_timer(StrategyContext& context, std::uint64_t token) override;
  void on_stop(StrategyContext& /*context*/) override { active_ = false; }
  void on_end(StrategyContext& /*context*/) override { active_ = false; }

  [[nodiscard]] const Stats& stats() const noexcept { return stats_; }

 private:
  enum class State : std::uint8_t { Idle, PendingNew, Live, PendingReplace, PendingCancel };
  struct SideState {
    State state = State::Idle;
    ClientOrderId live{};  // our order in the book (Live, PendingReplace, PendingCancel)
    OrderId order_id{};    // its exchange ID, once a report has told us
    Price price{};
    Qty leaves{};
    ClientOrderId pending{};  // PendingNew: the new order; PendingReplace: the replacement
  };

  void requote(StrategyContext& context);
  [[nodiscard]] bool wants(Side side, const std::optional<Quote>& target) const;
  bool throttled(StrategyContext& context);
  void count_shape(std::int64_t mid_x2, const std::optional<Quote>& bid,
                   const std::optional<Quote>& ask);
  void on_fill(const Fill& fill);
  void on_rested(const Event& e);
  void on_reject(const Event& e);
  bool update(StrategyContext& context, Side side, const std::optional<Quote>& target,
              Qty position);
  void cancel(StrategyContext& context, SideState& s);
  [[nodiscard]] SideState* find(ClientOrderId cl_id);
  [[nodiscard]] std::optional<std::int64_t> market_mid(const StrategyContext& context) const;

  MarketMakerConfig config_;
  std::array<SideState, 2> sides_{};  // [0] bid, [1] ask
  // The inventory at which the gateway last refused a new quote on each side: that side waits
  // for the inventory to change before trying again.
  std::array<std::optional<Qty>, 2> blocked_{};
  bool active_ = true;
  TimeNs last_update_ = 0;
  bool updated_ = false;
  bool timer_pending_ = false;
  Stats stats_;
};

class StrategyAgent final : public Agent, private StrategyContext {
 public:
  struct Stats {
    std::uint64_t commands = 0;                              // admitted by the gateway and sent
    std::array<std::uint64_t, kRiskRejectCount> refused{};   // by RiskReject
    std::optional<std::int64_t> mark_mid_x2 = std::nullopt;  // last observed mid with both sides
    std::optional<Money> peak_equity = std::nullopt;
    Money max_drawdown{};
    TimeNs stop_time = 0;
    Qty position_at_stop = 0;  // as the strategy knew it
    std::uint64_t stop_cancels = 0;
    std::uint64_t end_cancels = 0;
    std::uint64_t flatten_orders = 0;
    Qty flatten_residual = 0;
    RiskReject flatten_refused = RiskReject::None;
    bool mark_stale = false;  // the book currently lacks a side
    bool stopped = false;
    bool ended = false;
    bool flatten_done = false;
  };

  StrategyAgent(std::unique_ptr<Strategy> strategy, ParticipantId participant, RiskLimits limits,
                Terminal terminal);

  [[nodiscard]] std::string_view role() const override { return strategy_->name(); }
  [[nodiscard]] bool wants_feed() const override { return true; }
  void on_start(Context& context) override;
  void on_feed(Context& context, const FeedBatch& batch) override;
  void on_report(Context& context, const Event& event) override;
  void on_timer(Context& context, std::uint64_t token) override;
  void on_control(Context& context, Control control) override;

  [[nodiscard]] const RiskGateway& gateway() const noexcept { return risk_; }
  [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
  [[nodiscard]] const Strategy& strategy() const noexcept { return *strategy_; }

 private:
  class Bind;

  // StrategyContext, valid only inside a callback.
  [[nodiscard]] TimeNs now() const override;
  [[nodiscard]] ParticipantId participant() const override;
  [[nodiscard]] bool trading() const override;
  [[nodiscard]] const FeedBook& book() const override;
  [[nodiscard]] const Ledger& ledger() const override;
  [[nodiscard]] const RiskGateway& risk() const override { return risk_; }
  [[nodiscard]] ClientOrderId next_cl_id() override { return ++last_cl_id_; }
  RiskReject send(const Command& command) override;
  void set_timer(TimeNs at, std::uint64_t token) override;

  void mark();
  std::uint64_t cancel_all();
  void flatten();

  std::unique_ptr<Strategy> strategy_;
  RiskGateway risk_;
  Terminal terminal_;
  Context* context_ = nullptr;
  ClientOrderId last_cl_id_ = 0;
  std::set<ClientOrderId> flatten_ids_;
  bool flatten_exhausted_ = false;  // a flattening order found the book empty
  Stats stats_;
};

}  // namespace lob::sim
