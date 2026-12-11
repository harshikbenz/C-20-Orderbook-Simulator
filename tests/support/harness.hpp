#pragma once

// Test helpers shared by every engine test. Engine tests are GoogleTest typed tests over
// `Engines`, so the pooled and ladder engines (Phases 3 and 3b) inherit every test by being added
// to that list.

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "lob/book.hpp"
#include "lob/commands.hpp"
#include "lob/config.hpp"
#include "lob/events.hpp"
#include "lob/ladder_book.hpp"
#include "lob/pooled_book.hpp"
#include "lob/reference_book.hpp"
#include "lob/snapshot.hpp"

namespace lob::test {

using Engines = ::testing::Types<ReferenceBook, PooledBook, LadderBook>;

struct VectorSink {
  std::vector<Event> events;
  void on_event(const Event& event) { events.push_back(event); }
};
static_assert(EventSink<VectorSink>);

struct Result {
  ApplyResult status;
  std::vector<Event> events;

  [[nodiscard]] std::vector<EventType> types() const {
    std::vector<EventType> out;
    out.reserve(events.size());
    for (const Event& e : events) out.push_back(e.type);
    return out;
  }
  [[nodiscard]] bool applied() const { return status.status == ApplyStatus::Applied; }
  [[nodiscard]] bool rejected_with(RejectCode code) const {
    return status.status == ApplyStatus::Rejected && status.reject == code && events.size() == 1 &&
           events[0].type == EventType::Reject && events[0].reject == code;
  }
};

// Instrument used by most engine tests: band 1..1000, max order 1000 lots.
inline EngineConfig test_config(Capacity capacity = {}) {
  InstrumentConfig instrument;
  instrument.symbol = "TEST";
  instrument.min_price = 1;
  instrument.max_price = 1000;
  instrument.max_order_qty = 1000;
  return EngineConfig{instrument, capacity};
}

// Runs the engine's own structural self-check when it has one.
template <class Book>
void expect_invariants(const Book& book) {
  if constexpr (requires { book.check_invariants(); }) {
    const auto problem = book.check_invariants();
    EXPECT_FALSE(problem.has_value()) << *problem;
  }
}

// One command's events against the report-order table (docs/semantics.md section 6):
//   rejected          REJECT
//   NewOrder          ACK TRADE* [RESTED | EXPIRED]
//   Replace           REPLACED ACK TRADE* [RESTED | EXPIRED]
//   Reduce            REDUCED | CANCELLED
//   Cancel            CANCELLED
inline ::testing::AssertionResult follows_report_order(const Envelope& envelope,
                                                       const ApplyResult& status,
                                                       const std::vector<Event>& events) {
  using enum EventType;
  const auto fail = [&](const std::string& why) {
    return ::testing::AssertionFailure() << "seq " << envelope.seq << ": " << why;
  };
  if (status.events != events.size()) return fail("ApplyResult.events differs from events sent");
  if (status.status == ApplyStatus::SequenceError) {
    return events.empty() ? ::testing::AssertionSuccess() : fail("events on a sequence error");
  }
  const CommandKind kind = kind_of(envelope.command);
  for (const Event& e : events) {
    if (e.cmd_seq != envelope.seq || e.cmd != kind) return fail("event names the wrong command");
  }
  if (status.status == ApplyStatus::Rejected) {
    return events.size() == 1 && events[0].type == Reject ? ::testing::AssertionSuccess()
                                                          : fail("a reject must be one REJECT");
  }
  if (kind == CommandKind::Cancel || kind == CommandKind::Reduce) {
    const bool ok =
        events.size() == 1 &&
        (events[0].type == Cancelled || (kind == CommandKind::Reduce && events[0].type == Reduced));
    return ok ? ::testing::AssertionSuccess() : fail("cancel/reduce must emit one event");
  }
  std::size_t i = 0;
  if (kind == CommandKind::Replace) {
    if (events.empty() || events[0].type != Replaced) return fail("replace must start REPLACED");
    ++i;
  }
  if (i >= events.size() || events[i].type != Ack) return fail("missing ACK");
  ++i;
  while (i < events.size() && events[i].type == Trade) ++i;
  if (i < events.size() && (events[i].type == Rested || events[i].type == Expired)) ++i;
  return i == events.size() ? ::testing::AssertionSuccess() : fail("unexpected event after ACK");
}

// Owns an engine and numbers commands automatically. After every command it checks the report
// order and, when the engine has one, its structural self-check.
template <OrderBook Book>
class Harness {
 public:
  explicit Harness(const EngineConfig& config = test_config()) : book_(config) {}

  Result send(const Command& command) {
    const Seq next = seq_ + 1;
    return send_envelope(Envelope{next, static_cast<TimeNs>(next) * 1000, command});
  }

  // Sends exactly this envelope (for sequence-error tests).
  Result send_envelope(const Envelope& envelope) {
    VectorSink sink;
    const ApplyResult status = book_.apply(envelope, sink);
    if (status.status != ApplyStatus::SequenceError) seq_ = envelope.seq;
    EXPECT_TRUE(follows_report_order(envelope, status, sink.events));
    expect_invariants(book_);
    all_events_.insert(all_events_.end(), sink.events.begin(), sink.events.end());
    return Result{status, std::move(sink.events)};
  }

  [[nodiscard]] Book& book() noexcept { return book_; }
  [[nodiscard]] const Book& book() const noexcept { return book_; }
  [[nodiscard]] Snapshot snapshot() const { return book_.snapshot(); }
  [[nodiscard]] const std::vector<Event>& all_events() const noexcept { return all_events_; }

 private:
  Book book_;
  Seq seq_ = 0;
  std::vector<Event> all_events_;
};

// ---- command builders ------------------------------------------------------------------------

inline Command limit(ParticipantId p, ClientOrderId id, Side side, Price price, Qty qty,
                     Tif tif = Tif::Gtc, bool post_only = false) {
  return NewOrder{.participant = p,
                  .cl_id = id,
                  .side = side,
                  .type = OrderType::Limit,
                  .tif = tif,
                  .post_only = post_only,
                  .price = price,
                  .qty = qty};
}
inline Command buy(ParticipantId p, ClientOrderId id, Price price, Qty qty, Tif tif = Tif::Gtc) {
  return limit(p, id, Side::Buy, price, qty, tif);
}
inline Command sell(ParticipantId p, ClientOrderId id, Price price, Qty qty, Tif tif = Tif::Gtc) {
  return limit(p, id, Side::Sell, price, qty, tif);
}
inline Command market(ParticipantId p, ClientOrderId id, Side side, Qty qty) {
  return NewOrder{.participant = p,
                  .cl_id = id,
                  .side = side,
                  .type = OrderType::Market,
                  .tif = Tif::Ioc,
                  .post_only = false,
                  .price = 0,
                  .qty = qty};
}
inline Command cancel(ParticipantId p, ClientOrderId id) { return Cancel{p, id}; }
inline Command reduce(ParticipantId p, ClientOrderId id, Qty new_leaves) {
  return Reduce{p, id, new_leaves};
}
inline Command replace(ParticipantId p, ClientOrderId orig, ClientOrderId new_id, Price price,
                       Qty qty, bool post_only = false) {
  return Replace{.participant = p,
                 .orig_cl_id = orig,
                 .new_cl_id = new_id,
                 .post_only = post_only,
                 .price = price,
                 .qty = qty};
}

// ---- compact book rendering ------------------------------------------------------------------

// "101{1/1x5,2/2x4} 102{3/3x1}": price{participant/cl_id x leaves, ...} in FIFO order, best first.
inline std::string render(const std::vector<LevelEntry>& levels) {
  std::string out;
  for (const LevelEntry& level : levels) {
    if (!out.empty()) out += ' ';
    out += std::to_string(level.price) + '{';
    for (std::size_t i = 0; i < level.orders.size(); ++i) {
      const OrderEntry& o = level.orders[i];
      if (i > 0) out += ',';
      out += std::to_string(o.participant) + '/' + std::to_string(o.cl_id) + 'x' +
             std::to_string(o.leaves);
    }
    out += '}';
  }
  return out;
}

template <OrderBook Book>
std::string asks(const Harness<Book>& h) {
  return render(h.snapshot().asks);
}
template <OrderBook Book>
std::string bids(const Harness<Book>& h) {
  return render(h.snapshot().bids);
}

}  // namespace lob::test
