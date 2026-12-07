// Property tests over seeded random streams. On every command: report order and structural
// invariants (harness), rejects leave liquidity untouched, the book is never crossed, and top()
// agrees with the snapshot; every trade respects prices, leaves and self-trade prevention. At the
// end of each stream, quantity is conserved for every order (docs/semantics.md section 9,
// invariant 4). The streams also prove they reach every event type,
// reason and reject code, so a quiet generator cannot make these tests vacuous.

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>

#include "lob/canonical.hpp"
#include "support/harness.hpp"
#include "support/stream_generator.hpp"

namespace lob::test {
namespace {

using LineageKey = std::pair<ParticipantId, ClientOrderId>;

// Quantity accounting for one accepted order (one ACK).
struct Lineage {
  Side side{};
  Price limit = 0;  // 0 for a market order
  Qty acked = 0;
  Qty filled = 0;
  Qty reduced = 0;
  Qty removed = 0;  // cancelled, replaced away, or expired

  [[nodiscard]] Qty leaves() const { return acked - filled - reduced - removed; }
};

// A trade must respect the taker's limit, happen at the maker's resting price, never pair a
// participant with itself, and report both sides' remaining quantity correctly.
void check_trade(const Event& e, Lineage& taker, Lineage& maker) {
  EXPECT_NE(e.participant, e.other_participant) << "self-trade, event_seq " << e.event_seq;
  EXPECT_NE(taker.side, maker.side);
  EXPECT_EQ(e.price, maker.limit) << "not at the maker's price, event_seq " << e.event_seq;
  if (taker.limit != 0) {
    EXPECT_TRUE(taker.side == Side::Buy ? e.price <= taker.limit : e.price >= taker.limit)
        << "worse than the taker's limit, event_seq " << e.event_seq;
  }
  EXPECT_GT(e.qty, 0);
  taker.filled += e.qty;
  maker.filled += e.qty;
  EXPECT_EQ(e.leaves, taker.leaves()) << "taker leaves, event_seq " << e.event_seq;
  EXPECT_EQ(e.other_leaves, maker.leaves()) << "maker leaves, event_seq " << e.event_seq;
}

struct RunSummary {
  std::uint64_t events_hash = 0;
  std::uint64_t state_hash = 0;
  std::set<EventType> types;
  std::set<Reason> reasons;
  std::set<RejectCode> rejects;
};

void expect_top_matches(const TopOfBook& top, const Snapshot& s) {
  const auto depth = [](const LevelEntry& level) {
    Qty total = 0;
    for (const OrderEntry& o : level.orders) total += o.leaves;
    return total;
  };
  TopOfBook expected;
  if (!s.bids.empty()) {
    expected.bid_price = s.bids.front().price;
    expected.bid_qty = depth(s.bids.front());
  }
  if (!s.asks.empty()) {
    expected.ask_price = s.asks.front().price;
    expected.ask_qty = depth(s.asks.front());
  }
  EXPECT_EQ(top, expected);
  if (!s.bids.empty() && !s.asks.empty()) {
    EXPECT_LT(top.bid_price, top.ask_price) << "crossed";
  }
}

void account(const Event& e, std::map<LineageKey, Lineage>& ledger) {
  const LineageKey key{e.participant, e.cl_id};
  if (e.type == EventType::Ack) {
    EXPECT_FALSE(ledger.contains(key)) << "second ACK for one client order ID";
    ledger[key] = Lineage{.side = e.side, .limit = e.price, .acked = e.qty};
    return;
  }
  if (e.type == EventType::Reject) return;
  const auto it = ledger.find(key);
  if (it == ledger.end()) {
    ADD_FAILURE() << "event for an order that was never acknowledged, event_seq " << e.event_seq;
    return;
  }
  switch (e.type) {
    case EventType::Trade: {
      const auto maker = ledger.find(LineageKey{e.other_participant, e.other_cl_id});
      if (maker == ledger.end()) {
        ADD_FAILURE() << "trade against an unknown maker, event_seq " << e.event_seq;
      } else {
        check_trade(e, it->second, maker->second);
      }
      break;
    }
    case EventType::Reduced:
      it->second.reduced += e.qty;
      break;
    case EventType::Cancelled:
    case EventType::Replaced:
    case EventType::Expired:
      it->second.removed += e.qty;
      break;
    default:
      break;
  }
}

template <OrderBook Book>
RunSummary run_stream(std::uint64_t seed, int commands, const StreamShape& shape,
                      Capacity capacity) {
  SCOPED_TRACE("seed " + std::to_string(seed));
  Harness<Book> h(stream_config(shape, capacity));
  StreamGenerator generator(seed, shape);
  std::map<LineageKey, Lineage> ledger;
  RunSummary summary;

  for (int i = 0; i < commands && !::testing::Test::HasFailure(); ++i) {
    const Snapshot before = h.snapshot();
    const Result r = h.send(generator.next());
    EXPECT_NE(r.status.status, ApplyStatus::SequenceError);
    const Snapshot after = h.snapshot();
    if (r.status.status == ApplyStatus::Rejected) {
      EXPECT_EQ(after.bids, before.bids) << "a reject changed liquidity";
      EXPECT_EQ(after.asks, before.asks) << "a reject changed liquidity";
      EXPECT_EQ(after.last_order_id, before.last_order_id);
      summary.rejects.insert(r.status.reject);
    }
    expect_top_matches(h.book().top(), after);
    for (const Event& e : r.events) {
      generator.observe(e);
      account(e, ledger);
      summary.types.insert(e.type);
      if (e.reason != Reason::None) summary.reasons.insert(e.reason);
    }
  }

  // Conservation: ACK qty = filled + reduced + cancelled/replaced/expired + still resting.
  std::map<LineageKey, Qty> resting;
  const Snapshot final_state = h.snapshot();
  for (const auto* side : {&final_state.bids, &final_state.asks}) {
    for (const LevelEntry& level : *side) {
      for (const OrderEntry& o : level.orders) resting[{o.participant, o.cl_id}] = o.leaves;
    }
  }
  for (const auto& [key, line] : ledger) {
    const Qty rest = resting.contains(key) ? resting.at(key) : 0;
    EXPECT_EQ(line.leaves(), rest) << "participant " << key.first << " cl_id " << key.second;
    EXPECT_GE(line.leaves(), 0);
  }
  summary.events_hash = hash_events(h.all_events());
  summary.state_hash = hash_state(final_state);
  return summary;
}

// Tight limits so that capacity rejects happen often.
constexpr Capacity kTight{.max_live_orders = 20, .max_price_levels = 8};

template <class Book>
class RandomStreams : public ::testing::Test {};
TYPED_TEST_SUITE(RandomStreams, Engines);

TYPED_TEST(RandomStreams, InvariantsAndConservationHoldOnEveryCommand) {
  std::set<EventType> types;
  std::set<Reason> reasons;
  std::set<RejectCode> rejects;
  for (std::uint64_t seed = 1; seed <= 12 && !this->HasFailure(); ++seed) {
    const RunSummary s = run_stream<TypeParam>(seed, 3000, StreamShape{}, kTight);
    types.insert(s.types.begin(), s.types.end());
    reasons.insert(s.reasons.begin(), s.reasons.end());
    rejects.insert(s.rejects.begin(), s.rejects.end());
  }
  EXPECT_EQ(types.size(), 8U) << "every event type should occur";
  EXPECT_EQ(reasons.size(), 4U) << "every reason should occur";
  EXPECT_EQ(rejects.size(), 16U) << "every reject code should occur";
}

TYPED_TEST(RandomStreams, DeepBookWithRoomyLimits) {
  // Mostly resting orders over a wide band: hundreds of live orders across many levels.
  const StreamShape deep{.participants = 50,
                         .low = 400,
                         .high = 600,
                         .max_qty = 100,
                         .mix = {60, 4, 2, 6, 6, 6, 8, 4}};
  run_stream<TypeParam>(99, 4000, deep, Capacity{});
}

TYPED_TEST(RandomStreams, SameSeedSameOutput) {
  const RunSummary a = run_stream<TypeParam>(7, 2000, StreamShape{}, kTight);
  const RunSummary b = run_stream<TypeParam>(7, 2000, StreamShape{}, kTight);
  const RunSummary c = run_stream<TypeParam>(8, 2000, StreamShape{}, kTight);
  EXPECT_EQ(a.events_hash, b.events_hash);
  EXPECT_EQ(a.state_hash, b.state_hash);
  EXPECT_NE(a.events_hash, c.events_hash);
}

}  // namespace
}  // namespace lob::test
