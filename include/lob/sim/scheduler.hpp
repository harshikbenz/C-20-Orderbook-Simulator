#pragma once

// The simulator's clock and event queue.
//
// Time is an integer count of virtual nanoseconds. Everything that happens is a scheduled item,
// popped in (time, phase, insertion order). At equal times the exchange first applies arriving
// commands, then deliveries (market data and execution reports) reach the participants, then
// timers and control events fire. A participant can only act inside a delivery or a timer, and
// whatever it sends arrives at least 1 ns later, so nothing can react to an event in the same
// instant it happens.
//
// A Channel is one direction of one participant's connection. Orders use a strict channel:
//
//   arrival_i = max(send_i + delay + jitter_i, arrival_{i-1} + 1)
//
// so a session never reorders orders, even with jitter. Deliveries use a non-strict channel (equal
// times allowed), and keep their order through the insertion tie-break; the reports of one command
// therefore reach a participant together, in the order the engine emitted them.

#include <cstdint>
#include <memory>
#include <variant>
#include <vector>

#include "lob/commands.hpp"
#include "lob/events.hpp"
#include "lob/rng.hpp"
#include "lob/sim/feed.hpp"
#include "lob/types.hpp"

namespace lob::sim {

enum class Phase : std::uint8_t { Arrival = 0, Delivery = 1, Callback = 2 };

enum class Control : std::uint8_t {
  EmergencyStop = 1,  // the market maker's gateway stops and cancels everything it has out
  EndOfTrading = 2,   // agents stop; in-flight messages drain
};

struct ArrivalItem {  // a command reaching the exchange
  ParticipantId participant{};
  Command command;
};
struct ReportItem {  // an execution report reaching its participant
  ParticipantId participant{};
  Event event{};
};
struct FeedItem {  // a market-data batch reaching a subscriber
  ParticipantId participant{};
  std::shared_ptr<const FeedBatch> batch;
};
struct TimerItem {
  ParticipantId participant{};
  std::uint64_t token{};
};
struct ControlItem {
  Control control{};
};

using Payload = std::variant<ArrivalItem, ReportItem, FeedItem, TimerItem, ControlItem>;

[[nodiscard]] Phase phase_of(const Payload& payload);

struct Scheduled {
  TimeNs time{};
  Phase phase{};
  std::uint64_t order{};  // insertion order: the final tie-break
  Payload payload;
};

class Scheduler {
 public:
  void push(TimeNs time, Payload payload);
  [[nodiscard]] Scheduled pop();  // precondition: !empty()
  [[nodiscard]] bool empty() const noexcept { return heap_.empty(); }
  [[nodiscard]] std::size_t size() const noexcept { return heap_.size(); }
  [[nodiscard]] TimeNs next_time() const noexcept { return heap_.front().time; }
  [[nodiscard]] std::uint64_t pushed() const noexcept { return next_order_; }

 private:
  std::vector<Scheduled> heap_;
  std::uint64_t next_order_ = 0;
};

class Channel {
 public:
  Channel(TimeNs delay, TimeNs jitter, bool strict) noexcept
      : delay_(delay), jitter_(jitter), strict_(strict) {}

  // When something sent at `now` comes out of the channel. Draws jitter from `rng` only if the
  // channel has jitter, so fixed-delay runs consume no random numbers here.
  [[nodiscard]] TimeNs schedule(TimeNs now, Xoshiro256ss& rng) noexcept;
  [[nodiscard]] TimeNs last() const noexcept { return last_; }

 private:
  TimeNs delay_;
  TimeNs jitter_;
  bool strict_;
  TimeNs last_ = -1;
};

}  // namespace lob::sim
