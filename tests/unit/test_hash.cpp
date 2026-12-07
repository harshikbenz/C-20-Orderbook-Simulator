#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

#include "lob/canonical.hpp"
#include "lob/hash.hpp"

namespace lob {
namespace {

// Published FNV-1a 64-bit test vectors; checked at compile time as well.
static_assert(fnv1a64("") == 0xcbf29ce484222325ULL);
static_assert(fnv1a64("a") == 0xaf63dc4c8601ec8cULL);
static_assert(fnv1a64("foobar") == 0x85944171f73967e8ULL);

TEST(Fnv1a64, PublishedTestVectors) {
  EXPECT_EQ(fnv1a64(""), 0xcbf29ce484222325ULL);
  EXPECT_EQ(fnv1a64("a"), 0xaf63dc4c8601ec8cULL);
  EXPECT_EQ(fnv1a64("foobar"), 0x85944171f73967e8ULL);
}

TEST(Fnv1a64, IntegersAreHashedLittleEndian) {
  Fnv1a64 h;
  h.u64(0x0102030405060708ULL);
  EXPECT_EQ(h.value(), fnv1a64(std::string_view("\x08\x07\x06\x05\x04\x03\x02\x01", 8)));
  EXPECT_EQ(h.value(), 0x0c6d4496e17859d5ULL);  // computed independently in Python
}

TEST(Fnv1a64, NegativeIntegersUseTwosComplement) {
  Fnv1a64 a;
  a.i64(-1);
  Fnv1a64 b;
  b.u64(~std::uint64_t{0});
  EXPECT_EQ(a.value(), b.value());
}

Event sample_trade() {
  Event e;
  e.event_seq = 6;
  e.cmd_seq = 3;
  e.type = EventType::Trade;
  e.cmd = CommandKind::New;
  e.participant = 3;
  e.cl_id = 3;
  e.order_id = 3;
  e.side = Side::Buy;
  e.price = 101;
  e.qty = 5;
  e.leaves = 2;
  e.other_participant = 1;
  e.other_cl_id = 1;
  e.other_order_id = 1;
  e.other_leaves = 0;
  return e;
}

TEST(Canonical, EveryEventFieldAffectsTheHash) {
  const Event base = sample_trade();
  const std::uint64_t base_hash = hash_events(std::array{base});
  const std::vector<std::function<void(Event&)>> mutations{
      [](Event& e) { ++e.event_seq; },
      [](Event& e) { ++e.cmd_seq; },
      [](Event& e) { e.type = EventType::Ack; },
      [](Event& e) { e.cmd = CommandKind::Replace; },
      [](Event& e) { ++e.participant; },
      [](Event& e) { ++e.cl_id; },
      [](Event& e) { ++e.order_id; },
      [](Event& e) { e.side = Side::Sell; },
      [](Event& e) { ++e.price; },
      [](Event& e) { ++e.qty; },
      [](Event& e) { ++e.leaves; },
      [](Event& e) { ++e.other_participant; },
      [](Event& e) { ++e.other_cl_id; },
      [](Event& e) { ++e.other_order_id; },
      [](Event& e) { ++e.other_leaves; },
      [](Event& e) { e.reason = Reason::SelfTradePrevention; },
      [](Event& e) { e.reject = RejectCode::UnknownOrder; },
  };
  for (std::size_t i = 0; i < mutations.size(); ++i) {
    Event changed = base;
    mutations[i](changed);
    EXPECT_NE(hash_events(std::array{changed}), base_hash) << "mutation " << i;
  }
}

TEST(Canonical, EventOrderAffectsTheHash) {
  Event a = sample_trade();
  Event b = a;
  b.event_seq = 7;
  EXPECT_NE(hash_events(std::array{a, b}), hash_events(std::array{b, a}));
}

TEST(Canonical, CommandKindsDoNotCollide) {
  // Same leading fields, different kinds: the kind byte keeps the encodings distinct.
  const Envelope cancel{1, 0, Cancel{1, 2}};
  const Envelope reduce{1, 0, Reduce{1, 2, 0}};
  EXPECT_NE(hash_commands(std::array{cancel}), hash_commands(std::array{reduce}));
}

TEST(Canonical, SnapshotSideAndFifoOrderAffectTheHash) {
  const LevelEntry level{101, {OrderEntry{1, 1, 1, 5}, OrderEntry{2, 2, 2, 4}}};
  Snapshot as_bid;
  as_bid.bids = {level};
  Snapshot as_ask;
  as_ask.asks = {level};
  EXPECT_NE(hash_state(as_bid), hash_state(as_ask));

  Snapshot reordered = as_bid;
  std::swap(reordered.bids[0].orders[0], reordered.bids[0].orders[1]);
  EXPECT_NE(hash_state(as_bid), hash_state(reordered));
}

}  // namespace
}  // namespace lob
