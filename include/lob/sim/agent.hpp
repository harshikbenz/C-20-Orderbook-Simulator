#pragma once

// A participant in the simulation. An agent only learns about the market through deliveries:
// market-data batches (if it subscribes), its own execution reports, and its timers. Each arrives
// after its channel's delay, so the book an agent sees is its own client book, rebuilt from the
// delayed feed, never the exchange's live book (gate A7: no agent sees an undelivered event).
//
// Everything an agent may do goes through its Context: read the clock, its delayed book and the
// ledger of its delivered fills, send commands over its ordered session, and set timers. Agents
// draw randomness only from their own generator, seeded from the run seed and the participant ID,
// so one agent's choices never shift another's.

#include <cstdint>
#include <optional>
#include <string_view>

#include "lob/commands.hpp"
#include "lob/events.hpp"
#include "lob/rng.hpp"
#include "lob/sim/feed.hpp"
#include "lob/sim/ledger.hpp"
#include "lob/sim/scheduler.hpp"
#include "lob/types.hpp"

namespace lob::sim {

class Context {
 public:
  Context(const Context&) = delete;
  Context& operator=(const Context&) = delete;
  Context(Context&&) = delete;
  Context& operator=(Context&&) = delete;
  virtual ~Context() = default;

  [[nodiscard]] virtual TimeNs now() const = 0;
  [[nodiscard]] virtual ParticipantId participant() const = 0;
  // False from the end of trading on: agents stop starting new activity.
  [[nodiscard]] virtual bool trading() const = 0;
  // This participant's client book, as of the market data delivered so far.
  [[nodiscard]] virtual const FeedBook& book() const = 0;
  // This participant's fills, as of the reports delivered so far.
  [[nodiscard]] virtual const Ledger& ledger() const = 0;
  // The hidden fair value now. Background and informed flow use it; a strategy never sees it.
  [[nodiscard]] virtual Price fair_value() = 0;
  [[nodiscard]] virtual Xoshiro256ss& rng() = 0;
  // Sends over this participant's session; it reaches the exchange at least 1 ns later.
  virtual void send(const Command& command) = 0;
  // Fires on_timer(token) at `at`, which must be later than now().
  virtual void set_timer(TimeNs at, std::uint64_t token) = 0;

 protected:
  Context() = default;
};

class Agent {
 public:
  Agent(const Agent&) = delete;
  Agent& operator=(const Agent&) = delete;
  Agent(Agent&&) = delete;
  Agent& operator=(Agent&&) = delete;
  virtual ~Agent() = default;

  [[nodiscard]] virtual std::string_view role() const = 0;
  [[nodiscard]] virtual bool wants_feed() const { return false; }

  virtual void on_start(Context& /*context*/) {}
  // The client book has already applied `batch` when this is called.
  virtual void on_feed(Context& /*context*/, const FeedBatch& /*batch*/) {}
  // The ledger has already booked any fill in `event` when this is called.
  virtual void on_report(Context& /*context*/, const Event& /*event*/) {}
  virtual void on_timer(Context& /*context*/, std::uint64_t /*token*/) {}
  virtual void on_control(Context& /*context*/, Control /*control*/) {}

 protected:
  Agent() = default;
};

// Twice the mid price (bid + ask) of a book with both sides, so a half-tick mid stays exact.
[[nodiscard]] std::optional<std::int64_t> mid_x2(const TopOfBook& top) noexcept;

}  // namespace lob::sim
