// Gate LOB-A9: the public L3 feed. A client book rebuilt from the feed alone equals the engine's
// book (levels, FIFO order, order IDs, leaves) after every command of every generated stream, on
// every engine. Plus the event-to-message mapping on a hand-made scenario, and the client book's
// refusal of messages that do not fit (a sequence gap, an unknown order, inconsistent leaves).

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "lob/sim/feed.hpp"
#include "lob/stream_generator.hpp"
#include "support/harness.hpp"

namespace lob::sim {
namespace {

using test::buy;
using test::cancel;
using test::Harness;
using test::market;
using test::reduce;
using test::replace;
using test::sell;

template <class Book>
class Feed : public ::testing::Test {};
TYPED_TEST_SUITE(Feed, test::Engines);

TYPED_TEST(Feed, RebuiltBookEqualsTheEngineAfterEveryCommand) {
  std::set<FeedType> seen;
  for (const Workload& workload : standard_workloads()) {
    for (std::uint64_t seed = 1; seed <= 3; ++seed) {
      SCOPED_TRACE(std::string(workload.name) + " seed " + std::to_string(seed));
      TypeParam book(stream_config(workload.shape, workload.capacity));
      StreamGenerator generator(seed, workload.shape);
      FeedPublisher publisher;
      FeedBook client;
      test::VectorSink sink;
      for (Seq seq = 1; seq <= 3'000; ++seq) {
        sink.events.clear();
        const Envelope envelope{seq, static_cast<TimeNs>(seq) * 1000, generator.next()};
        (void)book.apply(envelope, sink);
        for (const Event& e : sink.events) generator.observe(e);
        const FeedBatch batch = publisher.publish(seq, envelope.exchange_time, sink.events);
        for (const FeedMessage& m : batch.messages) seen.insert(m.type);
        ASSERT_EQ(client.apply(batch), std::nullopt) << "seq " << seq;
        ASSERT_EQ(client.compare(book.snapshot()), std::nullopt) << "seq " << seq;
        ASSERT_EQ(client.top(), book.top()) << "seq " << seq;
        ASSERT_EQ(client.last_cmd_seq(), batch.messages.empty() ? client.last_cmd_seq() : seq);
      }
      EXPECT_EQ(client.last_feed_seq(), publisher.last_seq());
    }
  }
  EXPECT_EQ(seen.size(), 4U) << "the streams must produce every kind of feed message";
}

// Each engine event that changes the visible book becomes one message; the rest become none.
TEST(FeedPublisher, MapsEventsToMessages) {
  Harness<ReferenceBook> h(test::test_config());
  FeedPublisher publisher;
  std::vector<FeedMessage> all;
  const auto run = [&](const Command& command) {
    const test::Result r = h.send(command);
    const FeedBatch batch =
        publisher.publish(r.events.empty() ? 0 : r.events[0].cmd_seq, 5'000, r.events);
    all.insert(all.end(), batch.messages.begin(), batch.messages.end());
    return batch.messages.size();
  };
  EXPECT_EQ(run(sell(1, 1, 101, 5)), 1U);           // ACK RESTED -> ADD 1
  EXPECT_EQ(run(sell(2, 1, 102, 5)), 1U);           // ACK RESTED -> ADD 2
  EXPECT_EQ(run(market(3, 1, Side::Buy, 10)), 2U);  // ACK TRADE TRADE -> EXECUTE x2
  EXPECT_EQ(run(reduce(2, 1, 0)), 0U) << "order 2 was filled; the reduce is rejected";
  EXPECT_EQ(run(buy(1, 2, 99, 6)), 1U);         // ADD 4
  EXPECT_EQ(run(reduce(1, 2, 4)), 1U);          // REDUCE 4 by 2
  EXPECT_EQ(run(replace(1, 2, 3, 98, 7)), 2U);  // REPLACED ACK RESTED -> DELETE 4, ADD 5
  EXPECT_EQ(run(cancel(1, 3)), 1U);             // CANCELLED -> DELETE 5
  EXPECT_EQ(run(cancel(1, 3)), 0U);             // REJECT

  using enum FeedType;
  const auto msg = [](FeedSeq fs, Seq cs, FeedType t, OrderId id, Side side, Price p, Qty q,
                      Qty leaves) {
    return FeedMessage{.feed_seq = fs,
                       .cmd_seq = cs,
                       .time = 5'000,
                       .type = t,
                       .order_id = id,
                       .side = side,
                       .price = p,
                       .qty = q,
                       .leaves = leaves};
  };
  const std::vector<FeedMessage> expected{
      msg(1, 1, Add, 1, Side::Sell, 101, 5, 5),     msg(2, 2, Add, 2, Side::Sell, 102, 5, 5),
      msg(3, 3, Execute, 1, Side::Sell, 101, 5, 0),  // the maker's side, not the taker's
      msg(4, 3, Execute, 2, Side::Sell, 102, 5, 0), msg(5, 5, Add, 4, Side::Buy, 99, 6, 6),
      msg(6, 6, Reduce, 4, Side::Buy, 99, 2, 4),    msg(7, 7, Delete, 4, Side::Buy, 99, 4, 0),
      msg(8, 7, Add, 5, Side::Buy, 98, 7, 7),       msg(9, 8, Delete, 5, Side::Buy, 98, 7, 0),
  };
  EXPECT_EQ(all, expected);
}

FeedMessage add(FeedSeq fs, OrderId id, Side side, Price price, Qty qty) {
  return FeedMessage{.feed_seq = fs,
                     .cmd_seq = fs,
                     .time = 0,
                     .type = FeedType::Add,
                     .order_id = id,
                     .side = side,
                     .price = price,
                     .qty = qty,
                     .leaves = qty};
}

TEST(FeedBook, KeepsTimePriorityAndTotals) {
  FeedBook book;
  ASSERT_EQ(book.apply(add(1, 10, Side::Buy, 100, 5)), std::nullopt);
  ASSERT_EQ(book.apply(add(2, 11, Side::Buy, 100, 3)), std::nullopt);
  ASSERT_EQ(book.apply(add(3, 12, Side::Buy, 101, 1)), std::nullopt);
  ASSERT_EQ(book.apply(add(4, 13, Side::Sell, 103, 2)), std::nullopt);
  const std::vector<FeedLevel> bids = book.levels(Side::Buy);
  ASSERT_EQ(bids.size(), 2U);
  EXPECT_EQ(bids[0].price, 101);
  EXPECT_EQ(bids[1].price, 100);
  EXPECT_EQ(bids[1].orders, (std::vector<OrderId>{10, 11}));
  EXPECT_EQ(bids[1].total, 8);
  EXPECT_EQ(book.top(),
            (TopOfBook{.bid_price = 101, .bid_qty = 1, .ask_price = 103, .ask_qty = 2}));
  FeedMessage del = add(5, 10, Side::Buy, 100, 5);
  del.type = FeedType::Delete;
  del.leaves = 0;
  ASSERT_EQ(book.apply(del), std::nullopt);
  EXPECT_EQ(book.levels(Side::Buy)[1].orders, (std::vector<OrderId>{11}));
  EXPECT_EQ(book.levels(Side::Buy)[1].total, 3);
  EXPECT_EQ(book.orders(), 3U);
}

// A message that does not fit is refused and leaves the book as it was.
TEST(FeedBook, RefusesMessagesThatDoNotFit) {
  FeedBook book;
  ASSERT_EQ(book.apply(add(1, 10, Side::Buy, 100, 5)), std::nullopt);
  const std::vector<FeedLevel> before = book.levels(Side::Buy);
  const auto refused = [&](const FeedMessage& m, const std::string& what) {
    const std::optional<std::string> problem = book.apply(m);
    ASSERT_TRUE(problem.has_value()) << what;
    EXPECT_NE(problem->find(what), std::string::npos) << *problem;
    EXPECT_EQ(book.last_feed_seq(), 1U);
    ASSERT_EQ(book.levels(Side::Buy).size(), before.size());
    EXPECT_EQ(book.levels(Side::Buy)[0].orders, before[0].orders);
    EXPECT_EQ(book.levels(Side::Buy)[0].total, before[0].total);
  };
  refused(add(3, 11, Side::Buy, 100, 1), "gap: expected 2, got 3");
  refused(add(2, 10, Side::Buy, 100, 1), "added twice");
  FeedMessage exec = add(2, 99, Side::Buy, 100, 1);
  exec.type = FeedType::Execute;
  exec.leaves = 0;
  refused(exec, "not on the book");
  exec.order_id = 10;
  exec.leaves = 3;  // 5 - 1 is 4, not 3
  refused(exec, "is not 3");
  exec.leaves = 4;
  exec.price = 101;
  refused(exec, "side or price differs");
  FeedMessage del = add(2, 10, Side::Buy, 100, 4);  // removes 4 of 5: not a whole-order delete
  del.type = FeedType::Delete;
  del.leaves = 0;
  refused(del, "is not 0");
}

}  // namespace
}  // namespace lob::sim
