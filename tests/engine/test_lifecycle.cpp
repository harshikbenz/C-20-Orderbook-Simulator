// Gate LOB-A2: order lifecycle and edge cases. Each test checks one rule of docs/semantics.md
// (section numbers in the comments). The harness also checks, after every command, the report
// order (section 6) and the engine's structural invariants (section 9).

#include <gtest/gtest.h>

#include <cstddef>
#include <stdexcept>
#include <string>
#include <vector>

#include "support/harness.hpp"

namespace lob::test {
namespace {

using enum EventType;
using EventTypes = std::vector<EventType>;

// Each test builds its own Harness (default instrument unless it needs another).
template <class Book>
class Lifecycle : public ::testing::Test {};
TYPED_TEST_SUITE(Lifecycle, Engines);

// ---- section 5: validation order -------------------------------------------------------------

TYPED_TEST(Lifecycle, NewOrderChecksRunInTheDocumentedOrder) {
  Harness<TypeParam> h;
  struct Case {
    const char* what;
    NewOrder order;  // cl_id is filled in below
    RejectCode expected;
  };
  using enum RejectCode;
  constexpr auto L = OrderType::Limit;
  constexpr auto M = OrderType::Market;
  constexpr auto B = Side::Buy;
  // Every case is also wrong in later fields, so only the first failing check may decide it.
  const std::vector<Case> cases{
      {"participant 0", {0, 0, Side{0}, L, Tif::Gtc, false, 100, 0}, InvalidParticipant},
      {"participant above max", {1025, 0, Side{0}, L, Tif::Gtc, false, 100, 0}, InvalidParticipant},
      {"side 0", {1, 0, Side{0}, OrderType{0}, Tif::Gtc, false, 100, 10}, InvalidSide},
      {"side 3", {1, 0, Side{3}, L, Tif{0}, false, 100, 10}, InvalidSide},
      {"type 0", {1, 0, B, OrderType{0}, Tif{0}, false, 100, 10}, InvalidOrderType},
      {"type 3", {1, 0, B, OrderType{3}, Tif::Gtc, false, 100, 10}, InvalidOrderType},
      {"tif 0", {1, 0, B, L, Tif{0}, false, -1, 10}, UnsupportedTif},
      {"tif 3", {1, 0, B, L, Tif{3}, false, 100, 10}, UnsupportedTif},
      {"market GTC", {1, 0, B, M, Tif::Gtc, false, 5, 0}, MarketNotIoc},
      {"market with a price", {1, 0, B, M, Tif::Ioc, false, 5, 0}, InvalidPrice},
      {"limit price 0", {1, 0, B, L, Tif::Gtc, false, 0, 0}, InvalidPrice},
      {"limit price negative", {1, 0, B, L, Tif::Gtc, false, -5, 0}, InvalidPrice},
      {"above the band", {1, 0, B, L, Tif::Gtc, false, 1001, 0}, PriceOutOfBand},
      {"qty 0", {1, 0, B, L, Tif::Ioc, true, 100, 0}, InvalidQty},
      {"qty negative", {1, 0, B, L, Tif::Ioc, true, 100, -1}, InvalidQty},
      {"qty above max", {1, 0, B, L, Tif::Ioc, true, 100, 1001}, QtyTooLarge},
      {"post-only IOC", {1, 0, B, L, Tif::Ioc, true, 100, 10}, PostOnlyNotAllowed},
      {"post-only market", {1, 0, B, M, Tif::Ioc, true, 0, 10}, PostOnlyNotAllowed},
  };
  ClientOrderId next_id = 1;
  for (const Case& c : cases) {
    SCOPED_TRACE(c.what);
    NewOrder order = c.order;
    order.cl_id = next_id++;
    EXPECT_TRUE(h.send(order).rejected_with(c.expected));
  }
  // A duplicate ID is reported before any field error.
  NewOrder dup = cases[2].order;
  dup.cl_id = 3;
  EXPECT_TRUE(h.send(dup).rejected_with(DuplicateClientOrderId));

  const Snapshot s = h.snapshot();
  EXPECT_TRUE(s.bids.empty() && s.asks.empty());
  EXPECT_EQ(s.last_order_id, 0U);  // rejects take no exchange order ID
  EXPECT_EQ(s.client_id_marks, (std::vector<ClientIdMark>{{1, next_id - 1}}));
}

TYPED_TEST(Lifecycle, PriceBandAndMaxQtyAreInclusive) {
  InstrumentConfig instrument;
  instrument.min_price = 10;
  instrument.max_price = 20;
  instrument.max_order_qty = 50;
  Harness<TypeParam> h(EngineConfig{instrument, Capacity{}});
  EXPECT_TRUE(h.send(buy(1, 1, 9, 1)).rejected_with(RejectCode::PriceOutOfBand));
  EXPECT_TRUE(h.send(buy(1, 2, 10, 50)).applied());
  EXPECT_TRUE(h.send(sell(1, 3, 20, 1)).applied());
  EXPECT_TRUE(h.send(sell(1, 4, 21, 1)).rejected_with(RejectCode::PriceOutOfBand));
  EXPECT_TRUE(h.send(sell(1, 5, 20, 51)).rejected_with(RejectCode::QtyTooLarge));
  EXPECT_EQ(bids(h), "10{1/2x50}");
  EXPECT_EQ(asks(h), "20{1/3x1}");
}

TYPED_TEST(Lifecycle, RejectEventCarriesTheCommandIdentity) {
  Harness<TypeParam> h;
  using enum RejectCode;
  EXPECT_EQ(h.send(buy(3, 9, 100, 0)).events, (std::vector<Event>{{.event_seq = 1,
                                                                   .cmd_seq = 1,
                                                                   .type = Reject,
                                                                   .cmd = CommandKind::New,
                                                                   .participant = 3,
                                                                   .cl_id = 9,
                                                                   .reject = InvalidQty}}));
  EXPECT_EQ(h.send(replace(3, 4, 12, 100, 5)).events,
            (std::vector<Event>{{.event_seq = 2,
                                 .cmd_seq = 2,
                                 .type = Reject,
                                 .cmd = CommandKind::Replace,
                                 .participant = 3,
                                 .cl_id = 12,
                                 .other_cl_id = 4,
                                 .reject = UnknownOrder}}));
  EXPECT_EQ(h.send(cancel(3, 4)).events, (std::vector<Event>{{.event_seq = 3,
                                                              .cmd_seq = 3,
                                                              .type = Reject,
                                                              .cmd = CommandKind::Cancel,
                                                              .participant = 3,
                                                              .cl_id = 4,
                                                              .reject = UnknownOrder}}));
  EXPECT_EQ(h.send(reduce(3, 4, 1)).events, (std::vector<Event>{{.event_seq = 4,
                                                                 .cmd_seq = 4,
                                                                 .type = Reject,
                                                                 .cmd = CommandKind::Reduce,
                                                                 .participant = 3,
                                                                 .cl_id = 4,
                                                                 .reject = UnknownOrder}}));
}

TYPED_TEST(Lifecycle, RejectsNeverChangeLiquidity) {
  Harness<TypeParam> h;
  using enum RejectCode;
  h.send(buy(1, 1, 100, 5));
  h.send(sell(2, 1, 105, 5));
  const Snapshot before = h.snapshot();

  EXPECT_TRUE(h.send(sell(3, 1, 0, 5)).rejected_with(InvalidPrice));
  EXPECT_TRUE(
      h.send(limit(3, 2, Side::Buy, 105, 5, Tif::Gtc, true)).rejected_with(PostOnlyWouldCross));
  EXPECT_TRUE(h.send(cancel(3, 9)).rejected_with(UnknownOrder));
  EXPECT_TRUE(h.send(reduce(1, 1, 5)).rejected_with(ReduceNotSmaller));
  EXPECT_TRUE(h.send(replace(1, 1, 2, 2000, 5)).rejected_with(PriceOutOfBand));

  const Snapshot after = h.snapshot();
  EXPECT_EQ(after.bids, before.bids);
  EXPECT_EQ(after.asks, before.asks);
  EXPECT_EQ(after.last_order_id, before.last_order_id);
}

// ---- section 2: client order IDs ---------------------------------------------------------------

TYPED_TEST(Lifecycle, ClientIdIsConsumedEvenWhenTheCommandIsRejectedLater) {
  Harness<TypeParam> h;
  EXPECT_TRUE(h.send(buy(1, 5, 100, 0)).rejected_with(RejectCode::InvalidQty));
  EXPECT_TRUE(h.send(buy(1, 5, 100, 1)).rejected_with(RejectCode::DuplicateClientOrderId));
  EXPECT_TRUE(h.send(buy(1, 4, 100, 1)).rejected_with(RejectCode::DuplicateClientOrderId));
  EXPECT_EQ(h.send(buy(1, 6, 100, 1)).types(), (EventTypes{Ack, Rested}));
  EXPECT_EQ(h.snapshot().client_id_marks, (std::vector<ClientIdMark>{{1, 6}}));
}

TYPED_TEST(Lifecycle, InvalidParticipantAndDuplicateDoNotMoveTheMark) {
  Harness<TypeParam> h;
  using enum RejectCode;
  EXPECT_TRUE(h.send(buy(1, 10, 100, 1)).applied());
  EXPECT_TRUE(h.send(buy(1, 10, 100, 1)).rejected_with(DuplicateClientOrderId));
  EXPECT_TRUE(h.send(buy(1, 3, 100, 1)).rejected_with(DuplicateClientOrderId));
  EXPECT_TRUE(h.send(buy(0, 50, 100, 1)).rejected_with(InvalidParticipant));
  EXPECT_TRUE(h.send(buy(1025, 50, 100, 1)).rejected_with(InvalidParticipant));
  EXPECT_TRUE(h.send(replace(1, 10, 10, 100, 1)).rejected_with(DuplicateClientOrderId));
  EXPECT_EQ(h.snapshot().client_id_marks, (std::vector<ClientIdMark>{{1, 10}}));
  EXPECT_EQ(bids(h), "100{1/10x1}");
  EXPECT_TRUE(h.send(buy(1, 11, 100, 1)).applied());
}

TYPED_TEST(Lifecycle, ClientIdZeroIsAlwaysADuplicate) {
  Harness<TypeParam> h;
  EXPECT_TRUE(h.send(buy(1, 0, 100, 1)).rejected_with(RejectCode::DuplicateClientOrderId));
  EXPECT_TRUE(h.send(buy(1, 1, 100, 1)).applied());
  EXPECT_TRUE(h.send(replace(1, 1, 0, 100, 1)).rejected_with(RejectCode::DuplicateClientOrderId));
  EXPECT_TRUE(h.snapshot().client_id_marks == (std::vector<ClientIdMark>{{1, 1}}));
}

TYPED_TEST(Lifecycle, ClientIdsArePerParticipant) {
  Harness<TypeParam> h;
  EXPECT_TRUE(h.send(buy(1, 1, 100, 1)).applied());
  EXPECT_TRUE(h.send(buy(2, 1, 100, 2)).applied());
  EXPECT_EQ(bids(h), "100{1/1x1,2/1x2}");
  // A participant can only address its own orders.
  EXPECT_TRUE(h.send(cancel(3, 1)).rejected_with(RejectCode::UnknownOrder));
  EXPECT_EQ(h.send(cancel(2, 1)).types(), (EventTypes{Cancelled}));
  EXPECT_EQ(bids(h), "100{1/1x1}");
}

// ---- section 6: matching and report order ----------------------------------------------------

TYPED_TEST(Lifecycle, TradesAtTheMakerPriceAndReportsEveryField) {
  Harness<TypeParam> h;
  EXPECT_EQ(h.send(sell(1, 1, 101, 5)).events, (std::vector<Event>{
                                                   {.event_seq = 1,
                                                    .cmd_seq = 1,
                                                    .type = Ack,
                                                    .cmd = CommandKind::New,
                                                    .participant = 1,
                                                    .cl_id = 1,
                                                    .order_id = 1,
                                                    .side = Side::Sell,
                                                    .price = 101,
                                                    .qty = 5,
                                                    .leaves = 5},
                                                   {.event_seq = 2,
                                                    .cmd_seq = 1,
                                                    .type = Rested,
                                                    .cmd = CommandKind::New,
                                                    .participant = 1,
                                                    .cl_id = 1,
                                                    .order_id = 1,
                                                    .side = Side::Sell,
                                                    .price = 101,
                                                    .qty = 5,
                                                    .leaves = 5},
                                               }));
  // A buy limited at 105 trades at the resting 101: the improvement goes to the taker.
  EXPECT_EQ(h.send(buy(2, 1, 105, 3)).events, (std::vector<Event>{
                                                  {.event_seq = 3,
                                                   .cmd_seq = 2,
                                                   .type = Ack,
                                                   .cmd = CommandKind::New,
                                                   .participant = 2,
                                                   .cl_id = 1,
                                                   .order_id = 2,
                                                   .side = Side::Buy,
                                                   .price = 105,
                                                   .qty = 3,
                                                   .leaves = 3},
                                                  {.event_seq = 4,
                                                   .cmd_seq = 2,
                                                   .type = Trade,
                                                   .cmd = CommandKind::New,
                                                   .participant = 2,
                                                   .cl_id = 1,
                                                   .order_id = 2,
                                                   .side = Side::Buy,
                                                   .price = 101,
                                                   .qty = 3,
                                                   .leaves = 0,
                                                   .other_participant = 1,
                                                   .other_cl_id = 1,
                                                   .other_order_id = 1,
                                                   .other_leaves = 2},
                                              }));
  EXPECT_EQ(asks(h), "101{1/1x2}");
  EXPECT_EQ(bids(h), "");
}

TYPED_TEST(Lifecycle, SweepsLevelsBestFirstAndFifoWithinALevel) {
  Harness<TypeParam> h;
  h.send(sell(1, 1, 101, 2));  // order 1
  h.send(sell(2, 1, 101, 3));  // order 2
  h.send(sell(3, 1, 102, 4));  // order 3
  h.send(sell(1, 2, 103, 5));  // order 4
  const Result r = h.send(buy(4, 1, 102, 8));
  ASSERT_EQ(r.types(), (EventTypes{Ack, Trade, Trade, Trade}));
  struct Fill {
    OrderId maker;
    Price price;
    Qty qty, taker_leaves, maker_leaves;
    bool operator==(const Fill&) const = default;
  };
  std::vector<Fill> fills;
  for (std::size_t i = 1; i < r.events.size(); ++i) {
    const Event& e = r.events[i];
    fills.push_back({e.other_order_id, e.price, e.qty, e.leaves, e.other_leaves});
  }
  EXPECT_EQ(fills, (std::vector<Fill>{{1, 101, 2, 6, 0}, {2, 101, 3, 3, 0}, {3, 102, 3, 0, 1}}));
  EXPECT_EQ(asks(h), "102{3/1x1} 103{1/2x5}");
  EXPECT_EQ(bids(h), "");
}

TYPED_TEST(Lifecycle, SellSideIsSymmetricAndRemainderRestsAtTheTail) {
  Harness<TypeParam> h;
  h.send(buy(1, 1, 99, 2));   // order 1
  h.send(buy(2, 1, 100, 3));  // order 2
  const Result r = h.send(sell(3, 1, 99, 10));
  ASSERT_EQ(r.types(), (EventTypes{Ack, Trade, Trade, Rested}));
  EXPECT_EQ(r.events[1].price, 100);  // the highest bid first
  EXPECT_EQ(r.events[1].other_order_id, 2U);
  EXPECT_EQ(r.events[2].price, 99);
  EXPECT_EQ(r.events[2].other_order_id, 1U);
  EXPECT_EQ(r.events[3].price, 99);
  EXPECT_EQ(r.events[3].qty, 5);
  EXPECT_EQ(r.events[3].side, Side::Sell);
  EXPECT_EQ(h.send(sell(4, 1, 99, 1)).types(), (EventTypes{Ack, Rested}));
  EXPECT_EQ(asks(h), "99{3/1x5,4/1x1}");
  EXPECT_EQ(bids(h), "");
  EXPECT_EQ(h.book().top(), (TopOfBook{0, 0, 99, 6}));
}

TYPED_TEST(Lifecycle, FullyFilledOrdersEmitNeitherRestedNorExpired) {
  Harness<TypeParam> h;
  h.send(sell(1, 1, 101, 10));
  EXPECT_EQ(h.send(buy(2, 1, 101, 4)).types(), (EventTypes{Ack, Trade}));
  EXPECT_EQ(h.send(buy(2, 2, 101, 3, Tif::Ioc)).types(), (EventTypes{Ack, Trade}));
  EXPECT_EQ(h.send(market(2, 3, Side::Buy, 3)).types(), (EventTypes{Ack, Trade}));
  EXPECT_EQ(asks(h), "");
  EXPECT_EQ(h.book().top(), TopOfBook{});
}

TYPED_TEST(Lifecycle, MarketOrderOnAnEmptyBookExpiresInFull) {
  Harness<TypeParam> h;
  EXPECT_EQ(h.send(market(1, 1, Side::Sell, 7)).events, (std::vector<Event>{
                                                            {.event_seq = 1,
                                                             .cmd_seq = 1,
                                                             .type = Ack,
                                                             .cmd = CommandKind::New,
                                                             .participant = 1,
                                                             .cl_id = 1,
                                                             .order_id = 1,
                                                             .side = Side::Sell,
                                                             .price = 0,
                                                             .qty = 7,
                                                             .leaves = 7},
                                                            {.event_seq = 2,
                                                             .cmd_seq = 1,
                                                             .type = Expired,
                                                             .cmd = CommandKind::New,
                                                             .participant = 1,
                                                             .cl_id = 1,
                                                             .order_id = 1,
                                                             .side = Side::Sell,
                                                             .price = 0,
                                                             .qty = 7,
                                                             .leaves = 0,
                                                             .reason = Reason::IocRemainder},
                                                        }));
}

TYPED_TEST(Lifecycle, MarketOrderSweepsRegardlessOfPrice) {
  Harness<TypeParam> h;
  h.send(sell(1, 1, 101, 1));
  h.send(sell(2, 1, 900, 1));
  const Result r = h.send(market(3, 1, Side::Buy, 5));
  ASSERT_EQ(r.types(), (EventTypes{Ack, Trade, Trade, Expired}));
  EXPECT_EQ(r.events[1].price, 101);
  EXPECT_EQ(r.events[2].price, 900);
  EXPECT_EQ(r.events[3].qty, 3);
  EXPECT_EQ(r.events[3].reason, Reason::IocRemainder);
}

TYPED_TEST(Lifecycle, IocRemainderExpires) {
  Harness<TypeParam> h;
  h.send(sell(1, 1, 101, 2));
  const Result miss = h.send(buy(2, 1, 100, 4, Tif::Ioc));
  ASSERT_EQ(miss.types(), (EventTypes{Ack, Expired}));
  EXPECT_EQ(miss.events[1].qty, 4);
  EXPECT_EQ(miss.events[1].price, 100);
  EXPECT_EQ(miss.events[1].reason, Reason::IocRemainder);

  const Result partial = h.send(buy(2, 2, 101, 5, Tif::Ioc));
  ASSERT_EQ(partial.types(), (EventTypes{Ack, Trade, Expired}));
  EXPECT_EQ(partial.events[2].qty, 3);
  EXPECT_EQ(asks(h), "");
  EXPECT_EQ(bids(h), "");  // IOC never rests
}

// ---- section 6: self-trade prevention ----------------------------------------------------------

TYPED_TEST(Lifecycle, SelfTradeAgainstTheFirstMakerExpiresTheWholeOrder) {
  Harness<TypeParam> h;
  h.send(sell(1, 1, 101, 5));
  const Result r = h.send(buy(1, 2, 101, 3));  // GTC, but a self-trade remainder never rests
  ASSERT_EQ(r.types(), (EventTypes{Ack, Expired}));
  EXPECT_EQ(r.events[1], (Event{.event_seq = 4,
                                .cmd_seq = 2,
                                .type = Expired,
                                .cmd = CommandKind::New,
                                .participant = 1,
                                .cl_id = 2,
                                .order_id = 2,
                                .side = Side::Buy,
                                .price = 101,
                                .qty = 3,
                                .leaves = 0,
                                .reason = Reason::SelfTradePrevention}));
  EXPECT_EQ(asks(h), "101{1/1x5}");
  EXPECT_EQ(bids(h), "");
}

TYPED_TEST(Lifecycle, SelfTradeStopsAfterEarlierFillsWhichStand) {
  Harness<TypeParam> h;
  h.send(sell(2, 1, 101, 2));
  h.send(sell(1, 1, 101, 5));
  const Result r = h.send(buy(1, 2, 101, 4));
  ASSERT_EQ(r.types(), (EventTypes{Ack, Trade, Expired}));
  EXPECT_EQ(r.events[1].other_participant, 2U);
  EXPECT_EQ(r.events[1].qty, 2);
  EXPECT_EQ(r.events[2].qty, 2);
  EXPECT_EQ(r.events[2].reason, Reason::SelfTradePrevention);
  EXPECT_EQ(asks(h), "101{1/1x5}");
  EXPECT_EQ(bids(h), "");
}

TYPED_TEST(Lifecycle, SelfTradeNeverTradesThroughToAWorsePrice) {
  Harness<TypeParam> h;
  h.send(sell(1, 1, 101, 5));
  h.send(sell(2, 1, 102, 5));
  EXPECT_EQ(h.send(buy(1, 2, 102, 3)).types(), (EventTypes{Ack, Expired}));
  EXPECT_EQ(asks(h), "101{1/1x5} 102{2/1x5}");
}

TYPED_TEST(Lifecycle, PostOnlyRestsOrRejectsOnPriceAlone) {
  Harness<TypeParam> h;
  using enum RejectCode;
  h.send(sell(1, 1, 101, 5));
  EXPECT_EQ(h.send(limit(2, 1, Side::Buy, 100, 5, Tif::Gtc, true)).types(),
            (EventTypes{Ack, Rested}));
  EXPECT_TRUE(
      h.send(limit(2, 2, Side::Buy, 101, 5, Tif::Gtc, true)).rejected_with(PostOnlyWouldCross));
  // Crossing only one's own order still counts: the check is on price, not owner.
  EXPECT_TRUE(
      h.send(limit(1, 2, Side::Buy, 101, 5, Tif::Gtc, true)).rejected_with(PostOnlyWouldCross));
  EXPECT_TRUE(
      h.send(limit(3, 1, Side::Sell, 100, 1, Tif::Gtc, true)).rejected_with(PostOnlyWouldCross));
  EXPECT_EQ(h.send(limit(3, 2, Side::Sell, 102, 1, Tif::Gtc, true)).types(),
            (EventTypes{Ack, Rested}));
  EXPECT_EQ(bids(h), "100{2/1x5}");
  EXPECT_EQ(asks(h), "101{1/1x5} 102{3/2x1}");
}

// ---- sections 5 and 8: cancel and reduce -------------------------------------------------------

TYPED_TEST(Lifecycle, CancelRemovesTheOrderAndItsEmptyLevel) {
  Harness<TypeParam> h;
  h.send(buy(1, 1, 100, 5));
  EXPECT_EQ(h.send(cancel(1, 1)).events, (std::vector<Event>{{.event_seq = 3,
                                                              .cmd_seq = 2,
                                                              .type = Cancelled,
                                                              .cmd = CommandKind::Cancel,
                                                              .participant = 1,
                                                              .cl_id = 1,
                                                              .order_id = 1,
                                                              .side = Side::Buy,
                                                              .price = 100,
                                                              .qty = 5,
                                                              .leaves = 0,
                                                              .reason = Reason::UserCancel}}));
  EXPECT_EQ(bids(h), "");
  EXPECT_EQ(h.book().top(), TopOfBook{});
}

TYPED_TEST(Lifecycle, CommandsOnDeadOrForeignOrdersAreUnknown) {
  Harness<TypeParam> h;
  using enum RejectCode;
  h.send(buy(1, 1, 100, 5));
  h.send(sell(2, 1, 100, 5));  // fills order 1 completely
  EXPECT_TRUE(h.send(cancel(1, 1)).rejected_with(UnknownOrder));

  h.send(buy(1, 2, 100, 5));
  EXPECT_EQ(h.send(cancel(1, 2)).types(), (EventTypes{Cancelled}));
  EXPECT_TRUE(h.send(cancel(1, 2)).rejected_with(UnknownOrder));

  h.send(buy(1, 3, 100, 5));
  EXPECT_TRUE(h.send(replace(1, 3, 4, 100, 5)).applied());
  EXPECT_TRUE(h.send(cancel(1, 3)).rejected_with(UnknownOrder));
  EXPECT_TRUE(h.send(reduce(1, 3, 1)).rejected_with(UnknownOrder));
  EXPECT_TRUE(h.send(replace(1, 3, 5, 100, 5)).rejected_with(UnknownOrder));

  EXPECT_TRUE(h.send(cancel(2, 4)).rejected_with(UnknownOrder));  // participant 1's ID
  EXPECT_TRUE(h.send(cancel(0, 4)).rejected_with(InvalidParticipant));
  EXPECT_EQ(h.send(cancel(1, 4)).types(), (EventTypes{Cancelled}));
  EXPECT_EQ(bids(h), "");
  EXPECT_EQ(asks(h), "");
}

TYPED_TEST(Lifecycle, ReduceKeepsTimePriority) {
  Harness<TypeParam> h;
  h.send(sell(1, 1, 101, 5));  // order 1
  h.send(sell(2, 1, 101, 5));  // order 2
  EXPECT_EQ(h.send(reduce(1, 1, 2)).events, (std::vector<Event>{{.event_seq = 5,
                                                                 .cmd_seq = 3,
                                                                 .type = Reduced,
                                                                 .cmd = CommandKind::Reduce,
                                                                 .participant = 1,
                                                                 .cl_id = 1,
                                                                 .order_id = 1,
                                                                 .side = Side::Sell,
                                                                 .price = 101,
                                                                 .qty = 3,
                                                                 .leaves = 2}}));
  EXPECT_EQ(asks(h), "101{1/1x2,2/1x5}");
  const Result r = h.send(buy(3, 1, 101, 3));
  ASSERT_EQ(r.types(), (EventTypes{Ack, Trade, Trade}));
  EXPECT_EQ(r.events[1].other_order_id, 1U);
  EXPECT_EQ(r.events[1].qty, 2);
  EXPECT_EQ(r.events[2].other_order_id, 2U);
  EXPECT_EQ(asks(h), "101{2/1x4}");
}

TYPED_TEST(Lifecycle, ReduceToZeroIsACancel) {
  Harness<TypeParam> h;
  h.send(sell(1, 1, 101, 5));
  EXPECT_EQ(h.send(reduce(1, 1, 0)).events,
            (std::vector<Event>{{.event_seq = 3,
                                 .cmd_seq = 2,
                                 .type = Cancelled,
                                 .cmd = CommandKind::Reduce,
                                 .participant = 1,
                                 .cl_id = 1,
                                 .order_id = 1,
                                 .side = Side::Sell,
                                 .price = 101,
                                 .qty = 5,
                                 .leaves = 0,
                                 .reason = Reason::ReducedToZero}}));
  EXPECT_EQ(asks(h), "");
}

TYPED_TEST(Lifecycle, ReduceRejects) {
  Harness<TypeParam> h;
  using enum RejectCode;
  h.send(sell(1, 1, 101, 5));
  EXPECT_TRUE(h.send(reduce(1, 1, 5)).rejected_with(ReduceNotSmaller));
  EXPECT_TRUE(h.send(reduce(1, 1, 6)).rejected_with(ReduceNotSmaller));
  EXPECT_TRUE(h.send(reduce(1, 1, -1)).rejected_with(InvalidQty));
  EXPECT_TRUE(h.send(reduce(1, 9, -1)).rejected_with(UnknownOrder));  // order checked first
  EXPECT_TRUE(h.send(reduce(0, 1, 1)).rejected_with(InvalidParticipant));
  EXPECT_EQ(asks(h), "101{1/1x5}");
}

// ---- sections 5 and 8: replace -----------------------------------------------------------------

TYPED_TEST(Lifecycle, ReplaceLosesPriorityAndTakesANewOrderId) {
  Harness<TypeParam> h;
  h.send(sell(1, 1, 101, 5));  // order 1
  h.send(sell(2, 1, 101, 5));  // order 2
  EXPECT_EQ(h.send(replace(1, 1, 2, 101, 5)).events, (std::vector<Event>{
                                                         {.event_seq = 5,
                                                          .cmd_seq = 3,
                                                          .type = Replaced,
                                                          .cmd = CommandKind::Replace,
                                                          .participant = 1,
                                                          .cl_id = 1,
                                                          .order_id = 1,
                                                          .side = Side::Sell,
                                                          .price = 101,
                                                          .qty = 5,
                                                          .leaves = 0,
                                                          .other_participant = 1,
                                                          .other_cl_id = 2,
                                                          .other_order_id = 3,
                                                          .other_leaves = 0},
                                                         {.event_seq = 6,
                                                          .cmd_seq = 3,
                                                          .type = Ack,
                                                          .cmd = CommandKind::Replace,
                                                          .participant = 1,
                                                          .cl_id = 2,
                                                          .order_id = 3,
                                                          .side = Side::Sell,
                                                          .price = 101,
                                                          .qty = 5,
                                                          .leaves = 5},
                                                         {.event_seq = 7,
                                                          .cmd_seq = 3,
                                                          .type = Rested,
                                                          .cmd = CommandKind::Replace,
                                                          .participant = 1,
                                                          .cl_id = 2,
                                                          .order_id = 3,
                                                          .side = Side::Sell,
                                                          .price = 101,
                                                          .qty = 5,
                                                          .leaves = 5},
                                                     }));
  EXPECT_EQ(asks(h), "101{2/1x5,1/2x5}");
}

TYPED_TEST(Lifecycle, ReplaceToACrossingPriceTrades) {
  Harness<TypeParam> h;
  h.send(buy(1, 1, 100, 5));
  h.send(sell(2, 1, 102, 3));
  const Result r = h.send(replace(1, 1, 2, 102, 5));
  ASSERT_EQ(r.types(), (EventTypes{Replaced, Ack, Trade, Rested}));
  EXPECT_EQ(r.events[2].price, 102);
  EXPECT_EQ(r.events[2].qty, 3);
  EXPECT_EQ(r.events[3].qty, 2);
  EXPECT_EQ(bids(h), "102{1/2x2}");
  EXPECT_EQ(asks(h), "");
}

TYPED_TEST(Lifecycle, ReplaceCanSelfTradeExpireAfterTheOldOrderIsGone) {
  Harness<TypeParam> h;
  h.send(buy(1, 1, 100, 5));
  h.send(sell(1, 2, 102, 4));
  const Result r = h.send(replace(1, 1, 3, 102, 5));
  ASSERT_EQ(r.types(), (EventTypes{Replaced, Ack, Expired}));
  EXPECT_EQ(r.events[2].qty, 5);
  EXPECT_EQ(r.events[2].reason, Reason::SelfTradePrevention);
  EXPECT_EQ(bids(h), "");
  EXPECT_EQ(asks(h), "102{1/2x4}");
}

TYPED_TEST(Lifecycle, RejectedReplaceLeavesTheOldOrderUntouched) {
  Harness<TypeParam> h;
  using enum RejectCode;
  h.send(sell(1, 1, 101, 5));
  h.send(buy(2, 1, 99, 5));
  const Snapshot before = h.snapshot();
  struct Case {
    const char* what;
    Command command;
    RejectCode expected;
  };
  const std::vector<Case> cases{
      {"price 0", replace(1, 1, 2, 0, 5), InvalidPrice},
      {"price negative", replace(1, 1, 3, -3, 5), InvalidPrice},
      {"above the band", replace(1, 1, 4, 1001, 5), PriceOutOfBand},
      {"qty 0", replace(1, 1, 5, 101, 0), InvalidQty},
      {"qty above max", replace(1, 1, 6, 101, 1001), QtyTooLarge},
      {"post-only would cross", replace(1, 1, 7, 99, 5, true), PostOnlyWouldCross},
      {"unknown before fields", replace(1, 99, 8, 0, 0), UnknownOrder},
      {"duplicate before unknown", replace(1, 99, 8, 101, 5), DuplicateClientOrderId},
      {"rejected IDs were consumed", replace(1, 1, 3, 101, 5), DuplicateClientOrderId},
      {"invalid participant", replace(0, 1, 50, 101, 5), InvalidParticipant},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.what);
    EXPECT_TRUE(h.send(c.command).rejected_with(c.expected));
    const Snapshot now = h.snapshot();
    EXPECT_EQ(now.asks, before.asks);
    EXPECT_EQ(now.bids, before.bids);
    EXPECT_EQ(now.last_order_id, before.last_order_id);
  }
  EXPECT_EQ(h.snapshot().client_id_marks, (std::vector<ClientIdMark>{{1, 8}, {2, 1}}));
  EXPECT_TRUE(h.send(replace(1, 1, 9, 102, 5)).applied());
  EXPECT_EQ(asks(h), "102{1/9x5}");
}

// ---- section 5: capacity -----------------------------------------------------------------------

TYPED_TEST(Lifecycle, OrderCapacityIsAConservativePreflight) {
  using enum RejectCode;
  Harness<TypeParam> h(test_config(Capacity{.max_live_orders = 2}));
  h.send(sell(1, 1, 101, 5));
  h.send(sell(2, 1, 102, 5));
  // Would fill completely, but a GTC order needs guaranteed room before its first fill.
  EXPECT_TRUE(h.send(buy(3, 1, 101, 1)).rejected_with(OrderCapacityExhausted));
  EXPECT_TRUE(h.send(buy(3, 1, 101, 1)).rejected_with(DuplicateClientOrderId));  // consumed
  EXPECT_EQ(h.send(buy(3, 2, 101, 1, Tif::Ioc)).types(), (EventTypes{Ack, Trade}));
  EXPECT_EQ(h.send(market(3, 3, Side::Buy, 1)).types(), (EventTypes{Ack, Trade}));
  // A replace frees the old order's slot first, so it works on a full book.
  EXPECT_EQ(h.send(replace(2, 1, 2, 103, 5)).types(), (EventTypes{Replaced, Ack, Rested}));
  EXPECT_EQ(asks(h), "101{1/1x3} 103{2/2x5}");
  h.send(cancel(1, 1));
  EXPECT_EQ(h.send(buy(3, 4, 101, 1)).types(), (EventTypes{Ack, Rested}));
  EXPECT_EQ(bids(h), "101{3/4x1}");
}

TYPED_TEST(Lifecycle, LevelCapacityCountsLevelsOnBothSides) {
  using enum RejectCode;
  Harness<TypeParam> h(test_config(Capacity{.max_price_levels = 2}));
  h.send(buy(1, 1, 99, 1));
  h.send(sell(2, 1, 101, 1));
  EXPECT_TRUE(h.send(buy(3, 1, 98, 1)).rejected_with(LevelCapacityExhausted));
  EXPECT_TRUE(h.send(buy(3, 2, 99, 1)).applied());  // existing level
  // No bid level at 101 yet: rejected even though it would fill completely.
  EXPECT_TRUE(h.send(buy(3, 3, 101, 1)).rejected_with(LevelCapacityExhausted));
  EXPECT_EQ(h.send(buy(3, 4, 101, 1, Tif::Ioc)).types(), (EventTypes{Ack, Trade}));
  EXPECT_EQ(h.send(buy(3, 5, 98, 1)).types(), (EventTypes{Ack, Rested}));  // a level is free now
  EXPECT_EQ(bids(h), "99{1/1x1,3/2x1} 98{3/5x1}");
}

TYPED_TEST(Lifecycle, ReplaceCountsLevelsAsIfTheOldOrderWereGone) {
  Harness<TypeParam> h(test_config(Capacity{.max_price_levels = 2}));
  h.send(buy(1, 1, 99, 1));
  h.send(sell(2, 1, 101, 1));
  EXPECT_TRUE(h.send(replace(1, 1, 2, 98, 1)).applied());  // 99 empties, 98 takes its place
  EXPECT_TRUE(h.send(replace(1, 2, 3, 98, 1)).applied());  // same price, sole order
  h.send(buy(1, 4, 98, 1));
  EXPECT_EQ(bids(h), "98{1/3x1,1/4x1}");
  EXPECT_TRUE(h.send(replace(1, 3, 5, 97, 1)).rejected_with(RejectCode::LevelCapacityExhausted));
  EXPECT_EQ(bids(h), "98{1/3x1,1/4x1}");
  EXPECT_TRUE(h.send(replace(1, 3, 6, 98, 2)).applied());
  EXPECT_EQ(bids(h), "98{1/4x1,1/6x2}");
}

// ---- sections 2 and 5: sequencing and identity -------------------------------------------------

TYPED_TEST(Lifecycle, SequenceErrorsEmitNothingAndChangeNothing) {
  Harness<TypeParam> h;
  const Command order = buy(1, 1, 100, 1);
  EXPECT_EQ(h.send_envelope(Envelope{2, 0, order}).status.status, ApplyStatus::SequenceError);
  EXPECT_EQ(h.send_envelope(Envelope{0, 0, order}).status.status, ApplyStatus::SequenceError);
  EXPECT_TRUE(h.all_events().empty());
  EXPECT_TRUE(h.send(order).applied());  // seq 1

  const Snapshot before = h.snapshot();
  const Result repeat = h.send_envelope(Envelope{1, 0, buy(1, 2, 100, 1)});
  EXPECT_EQ(repeat.status.status, ApplyStatus::SequenceError);
  EXPECT_TRUE(repeat.events.empty());
  EXPECT_EQ(h.snapshot(), before);  // cl_id 2 was not consumed either

  const Result next = h.send(buy(1, 2, 100, 1));  // seq 2
  ASSERT_TRUE(next.applied());
  EXPECT_EQ(next.events.front().event_seq, 3U);
  EXPECT_EQ(next.events.front().cmd_seq, 2U);
}

TYPED_TEST(Lifecycle, OrderIdsAndEventSeqsAreContiguous) {
  Harness<TypeParam> h;
  h.send(buy(1, 1, 100, 1));            // ACK order 1
  h.send(buy(1, 2, 100, 0));            // rejected: no order ID
  h.send(buy(1, 3, 100, 1));            // ACK order 2
  h.send(replace(1, 3, 4, 100, 1));     // ACK order 3
  h.send(market(2, 1, Side::Sell, 5));  // ACK order 4
  std::vector<OrderId> acked;
  for (std::size_t i = 0; i < h.all_events().size(); ++i) {
    const Event& e = h.all_events()[i];
    EXPECT_EQ(e.event_seq, i + 1);
    if (e.type == Ack) acked.push_back(e.order_id);
  }
  EXPECT_EQ(acked, (std::vector<OrderId>{1, 2, 3, 4}));
  EXPECT_EQ(h.snapshot().last_order_id, 4U);
}

TYPED_TEST(Lifecycle, TopOfBookReportsBestPricesAndTheirDepth) {
  Harness<TypeParam> h;
  EXPECT_EQ(h.book().top(), TopOfBook{});
  h.send(buy(1, 1, 99, 2));
  h.send(buy(2, 1, 99, 3));
  h.send(buy(1, 2, 98, 7));
  h.send(sell(3, 1, 101, 4));
  EXPECT_EQ(h.book().top(), (TopOfBook{99, 5, 101, 4}));
}

TYPED_TEST(Lifecycle, ConstructorRejectsAnInvalidConfig) {
  EngineConfig bad = test_config();
  bad.instrument.min_price = 10;
  bad.instrument.max_price = 5;
  EXPECT_THROW({ const TypeParam book(bad); }, std::invalid_argument);
}

}  // namespace
}  // namespace lob::test
