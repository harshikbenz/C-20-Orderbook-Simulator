#pragma once

// The simulated market around the strategy: a hidden fair value and three kinds of order flow.
//
// FairValue is an integer random walk with occasional jumps. It advances lazily, but every step
// draws the same random numbers whatever the query pattern, so the path is fixed by the seed.
// Agents can ask only for the value now (Context::fair_value), never a future one.
//
// BackgroundTrader is uninformed flow: it rests limit orders around the fair value, cancels and
// replaces its own resting orders, and sends market orders on a random side. It knows which of its
// orders are resting only from its own delivered reports (a generator-side live-order model), so
// its cancels and replaces target real orders, except when a fill it has not heard about yet wins
// the race and the exchange rejects them.
//
// InformedTrader sees the fair value immediately and the book after its feed delay. When the book
// offers liquidity at least threshold_ticks better than fair value, it takes it with a limit IOC
// order at fair value minus (or plus) the threshold. Slow quotes are what it hits.
//
// InvalidSender is the separate invalid-command workload: every command it sends must be rejected
// by the engine (unknown orders, bad quantities and prices, reused client IDs, ...).

#include <cstdint>
#include <map>
#include <string_view>
#include <utility>
#include <vector>

#include "lob/rng.hpp"
#include "lob/sim/agent.hpp"
#include "lob/sim/config.hpp"
#include "lob/types.hpp"

namespace lob::sim {

class FairValue {
 public:
  FairValue(FairValueConfig config, FairBounds bounds, std::uint64_t seed);

  // The value at time t (t >= 0). Advances the walk to t if needed.
  [[nodiscard]] Price at(TimeNs t);
  // Every change so far: (time, new value), starting with (0, initial).
  [[nodiscard]] const std::vector<std::pair<TimeNs, Price>>& history() const noexcept {
    return history_;
  }

 private:
  FairValueConfig config_;
  FairBounds bounds_;
  Xoshiro256ss rng_;
  TimeNs next_step_;
  Price value_;
  std::vector<std::pair<TimeNs, Price>> history_;
};

class BackgroundTrader final : public Agent {
 public:
  explicit BackgroundTrader(const BackgroundConfig& config) : config_(config) {}

  [[nodiscard]] std::string_view role() const override { return "background"; }
  void on_start(Context& context) override;
  void on_report(Context& context, const Event& event) override;
  void on_timer(Context& context, std::uint64_t token) override;

  [[nodiscard]] std::size_t tracked() const noexcept { return orders_.size(); }

 private:
  struct Order {
    Side side{};
    Price price{};
    Qty leaves{};
    bool resting = false;  // RESTED delivered and not since removed
    bool busy = false;     // a cancel or replace of it is in flight
  };

  void act(Context& context);
  void schedule_next(Context& context) const;
  void add(Context& context);
  void cancel(Context& context, ClientOrderId target);
  void replace(Context& context, ClientOrderId target);
  void take(Context& context);
  [[nodiscard]] Price passive_price(Context& context, Side side) const;
  // Resting orders with nothing in flight: the valid targets for a cancel or replace.
  [[nodiscard]] std::vector<ClientOrderId> targets() const;

  BackgroundConfig config_;
  ClientOrderId last_cl_id_ = 0;
  std::map<ClientOrderId, Order> orders_;             // our limit orders that may still be live
  std::map<ClientOrderId, ClientOrderId> replacing_;  // new cl_id -> original, while in flight
};

class InformedTrader final : public Agent {
 public:
  explicit InformedTrader(const InformedConfig& config) : config_(config) {}

  [[nodiscard]] std::string_view role() const override { return "informed"; }
  [[nodiscard]] bool wants_feed() const override { return true; }
  void on_start(Context& context) override;
  void on_feed(Context& context, const FeedBatch& batch) override;
  void on_timer(Context& context, std::uint64_t token) override;

 private:
  void consider(Context& context);

  InformedConfig config_;
  ClientOrderId last_cl_id_ = 0;
  TimeNs next_allowed_ = 0;
};

class InvalidSender final : public Agent {
 public:
  explicit InvalidSender(const SimConfig& config)
      : config_(config.invalid), instrument_(config.engine.instrument) {}

  [[nodiscard]] std::string_view role() const override { return "invalid"; }
  void on_start(Context& context) override;
  void on_timer(Context& context, std::uint64_t token) override;
  void on_report(Context& context, const Event& event) override;

  [[nodiscard]] std::uint64_t sent() const noexcept { return sent_; }
  [[nodiscard]] std::uint64_t accepted() const noexcept { return accepted_; }

 private:
  InvalidConfig config_;
  InstrumentConfig instrument_;
  ClientOrderId last_cl_id_ = 0;
  std::uint64_t sent_ = 0;
  std::uint64_t accepted_ = 0;  // anything but REJECT: must stay 0
};

}  // namespace lob::sim
