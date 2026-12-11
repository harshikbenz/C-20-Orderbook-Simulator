// The participant-side ledger and risk gateway on their own.
//
// Ledger: the spec's financial fixtures (a round trip gains 30; with a fee of 1 per fill, 28), a
// partial close with signed remaining inventory, a position flipping through zero, exact marks at
// a half-tick mid, and overflow refusal.
//
// Risk gateway: every check, and the rule that reservations shrink only on definitive reports:
// sending a cancel releases nothing, a fill moves quantity out of the reservation, and a pending
// replace keeps both the old and the new order reserved.

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>

#include "lob/sim/ledger.hpp"
#include "lob/sim/risk.hpp"

namespace lob::sim {
namespace {

Fill fill(Side side, Price price, Qty qty) {
  return Fill{.event_seq = 1,
              .cl_id = 1,
              .order_id = 1,
              .side = side,
              .price = price,
              .qty = qty,
              .leaves = 0,
              .maker = false};
}

TEST(Ledger, RoundTripGainsThirty) {
  Ledger ledger(LedgerConfig{.tick_value = 1, .fee_per_fill = 0, .fee_per_lot = 0});
  ledger.apply(fill(Side::Buy, 100, 10));
  ledger.apply(fill(Side::Sell, 103, 10));
  EXPECT_EQ(ledger.cash(), 30);
  EXPECT_EQ(ledger.realized(), 30);
  EXPECT_EQ(ledger.position(), 0);
  EXPECT_EQ(ledger.fees(), 0);
  EXPECT_EQ(ledger.volume(), 20);
  EXPECT_EQ(ledger.fills(), 2U);
  EXPECT_EQ(ledger.equity(205).to_string(), "30") << "a flat position is worth its cash";
}

TEST(Ledger, AFeeOfOnePerFillLeavesTwentyEight) {
  Ledger ledger(LedgerConfig{.tick_value = 1, .fee_per_fill = 1, .fee_per_lot = 0});
  ledger.apply(fill(Side::Buy, 100, 10));
  ledger.apply(fill(Side::Sell, 103, 10));
  EXPECT_EQ(ledger.cash(), 28);
  EXPECT_EQ(ledger.fees(), 2);
  EXPECT_EQ(ledger.realized(), 30) << "realized P&L is before fees";
}

TEST(Ledger, PartialCloseKeepsSignedInventory) {
  Ledger ledger(LedgerConfig{.tick_value = 1, .fee_per_fill = 0, .fee_per_lot = 0});
  ledger.apply(fill(Side::Buy, 100, 10));
  ledger.apply(fill(Side::Sell, 103, 4));
  EXPECT_EQ(ledger.position(), 6);
  EXPECT_EQ(ledger.realized(), 12) << "4 lots closed at +3";
  EXPECT_EQ(ledger.cash(), -588);
  EXPECT_EQ(ledger.equity(2 * 103).to_string(), "30");  // -588 + 6 * 103
  EXPECT_EQ(ledger.equity(203).to_string(), "21");      // -588 + 6 * 101.5
  EXPECT_EQ(ledger.equity(201).to_string(), "15");      // -588 + 6 * 100.5
}

TEST(Ledger, ShortSideAndFlipThroughZero) {
  Ledger ledger(LedgerConfig{.tick_value = 1, .fee_per_fill = 0, .fee_per_lot = 1});
  ledger.apply(fill(Side::Buy, 100, 10));
  ledger.apply(fill(Side::Sell, 103, 15));  // closes 10 (+30), opens 5 short at 103
  EXPECT_EQ(ledger.position(), -5);
  EXPECT_EQ(ledger.realized(), 30);
  ledger.apply(fill(Side::Buy, 101, 5));  // closes the short: +2 per lot
  EXPECT_EQ(ledger.position(), 0);
  EXPECT_EQ(ledger.realized(), 40);
  EXPECT_EQ(ledger.fees(), 30) << "one per lot";
  EXPECT_EQ(ledger.cash(), 40 - 30);
  // An odd position at a half-tick mid lands on half a subunit, exactly.
  ledger.apply(fill(Side::Sell, 100, 3));
  EXPECT_EQ(ledger.equity(201).to_string(), "5.5");  // 10 + 300 - 3 (fee) - 3 * 100.5
}

TEST(Ledger, TickValueScalesEverything) {
  Ledger ledger(LedgerConfig{.tick_value = 5, .fee_per_fill = 0, .fee_per_lot = 0});
  ledger.apply(fill(Side::Buy, 10, 2));
  ledger.apply(fill(Side::Sell, 11, 2));
  EXPECT_EQ(ledger.cash(), 10);
  EXPECT_EQ(ledger.realized(), 10);
}

TEST(Ledger, RefusesToOverflow) {
  Ledger ledger(LedgerConfig{.tick_value = 1, .fee_per_fill = 0, .fee_per_lot = 0});
  EXPECT_THROW(ledger.apply(fill(Side::Buy, std::numeric_limits<Price>::max() / 2, 3)),
               std::overflow_error);
  EXPECT_EQ(ledger.position(), 0) << "a refused fill changes nothing";
  EXPECT_EQ(ledger.cash(), 0);
}

TEST(Money, PrintsHalvesExactly) {
  EXPECT_EQ(Money{0}.to_string(), "0");
  EXPECT_EQ(Money{3}.to_string(), "1.5");
  EXPECT_EQ(Money{-25}.to_string(), "-12.5");
  EXPECT_EQ(Money{-2}.to_string(), "-1");
  EXPECT_EQ(Money{std::numeric_limits<std::int64_t>::min()}.to_string(), "-4611686018427387904");
  EXPECT_EQ((Money::units(3) + Money{1}).to_string(), "3.5");
}

TEST(OurFill, BooksATradeOnOurOwnSide) {
  Event trade;
  trade.type = EventType::Trade;
  trade.event_seq = 9;
  trade.participant = 2;  // taker, buying
  trade.cl_id = 20;
  trade.side = Side::Buy;
  trade.price = 101;
  trade.qty = 4;
  trade.leaves = 1;
  trade.other_participant = 1;  // maker, selling
  trade.other_cl_id = 10;
  trade.other_leaves = 6;
  const std::optional<Fill> maker = our_fill(trade, 1);
  ASSERT_TRUE(maker.has_value());
  EXPECT_EQ(maker->side, Side::Sell);
  EXPECT_EQ(maker->cl_id, 10U);
  EXPECT_EQ(maker->leaves, 6);
  EXPECT_TRUE(maker->maker);
  const std::optional<Fill> taker = our_fill(trade, 2);
  ASSERT_TRUE(taker.has_value());
  EXPECT_EQ(taker->side, Side::Buy);
  EXPECT_EQ(taker->leaves, 1);
  EXPECT_FALSE(our_fill(trade, 3).has_value());
}

// ---- risk gateway ------------------------------------------------------------------------------

constexpr ParticipantId kUs = 1;
constexpr std::int64_t kMid = 200;  // twice the mid: 100

RiskLimits limits() {
  return RiskLimits{
      .max_order_qty = 50, .max_open_orders = 4, .collar_ticks = 5, .max_position = 100};
}

Command limit_order(ClientOrderId id, Side side, Price price, Qty qty) {
  return NewOrder{.participant = kUs,
                  .cl_id = id,
                  .side = side,
                  .type = OrderType::Limit,
                  .tif = Tif::Gtc,
                  .post_only = true,
                  .price = price,
                  .qty = qty};
}

Event report(EventType type, ClientOrderId id, Side side, Qty qty, CommandKind cmd) {
  Event e;
  e.type = type;
  e.cmd = cmd;
  e.participant = kUs;
  e.cl_id = id;
  e.side = side;
  e.qty = qty;
  return e;
}

Event maker_fill(ClientOrderId id, Side our_side, Qty qty, Qty leaves) {
  Event e;
  e.type = EventType::Trade;
  e.cmd = CommandKind::New;
  e.participant = 9;  // the taker
  e.side = opposite(our_side);
  e.qty = qty;
  e.other_participant = kUs;
  e.other_cl_id = id;
  e.other_leaves = leaves;
  return e;
}

TEST(RiskGateway, ChecksSizeCountCollarAndReferencePrice) {
  RiskGateway risk(kUs, limits());
  EXPECT_EQ(risk.admit(limit_order(1, Side::Buy, 100, 51), 0, kMid), RiskReject::OrderTooLarge);
  EXPECT_EQ(risk.admit(limit_order(1, Side::Buy, 94, 1), 0, kMid), RiskReject::OutsideCollar);
  EXPECT_EQ(risk.admit(limit_order(1, Side::Buy, 106, 1), 0, kMid), RiskReject::OutsideCollar);
  EXPECT_EQ(risk.admit(limit_order(1, Side::Buy, 95, 1), 0, std::nullopt),
            RiskReject::NoReferencePrice);
  for (ClientOrderId id = 1; id <= 4; ++id) {
    EXPECT_EQ(risk.admit(limit_order(id, Side::Buy, 95, 1), 0, kMid), RiskReject::None);
  }
  EXPECT_EQ(risk.admit(limit_order(5, Side::Sell, 105, 1), 0, kMid), RiskReject::TooManyOpenOrders);
  EXPECT_EQ(risk.open_orders(), 4U);
  EXPECT_EQ(risk.reserved(Side::Buy), 4);
  EXPECT_EQ(risk.check(), std::nullopt);
  // The collar is measured from a half-tick mid exactly: mid 100.5, collar 5 -> 95.5 .. 105.5.
  RiskGateway half(kUs, limits());
  EXPECT_EQ(half.admit(limit_order(1, Side::Buy, 95, 1), 0, 201), RiskReject::OutsideCollar);
  EXPECT_EQ(half.admit(limit_order(2, Side::Sell, 105, 1), 0, 201), RiskReject::None);
}

TEST(RiskGateway, PositionLimitCountsEveryOutstandingOrder) {
  RiskGateway risk(kUs, limits());
  ASSERT_EQ(risk.admit(limit_order(1, Side::Buy, 100, 50), 30, kMid), RiskReject::None);
  EXPECT_EQ(risk.admit(limit_order(2, Side::Buy, 100, 21), 30, kMid), RiskReject::PositionLimit)
      << "30 held + 50 reserved + 21 > 100";
  EXPECT_EQ(risk.admit(limit_order(2, Side::Buy, 100, 20), 30, kMid), RiskReject::None);
  // The sell side is measured separately: 30 - 0 - 50 >= -100.
  EXPECT_EQ(risk.admit(limit_order(3, Side::Sell, 100, 50), 30, kMid), RiskReject::None);
  EXPECT_EQ(risk.check(), std::nullopt);
}

// Spec review question: "Can delayed cancel acknowledgement release risk too early?" No.
TEST(RiskGateway, ACancelReleasesNothingUntilItsReport) {
  RiskGateway risk(kUs, limits());
  ASSERT_EQ(risk.admit(limit_order(1, Side::Buy, 100, 40), 0, kMid), RiskReject::None);
  risk.on_report(report(EventType::Ack, 1, Side::Buy, 40, CommandKind::New));
  ASSERT_EQ(risk.admit(Cancel{kUs, 1}, 0, kMid), RiskReject::None);
  EXPECT_EQ(risk.reserved(Side::Buy), 40) << "sent, not confirmed";
  EXPECT_EQ(risk.admit(Cancel{kUs, 1}, 0, kMid), RiskReject::AlreadyCancelling);
  EXPECT_EQ(risk.admit(limit_order(2, Side::Buy, 100, 50), 20, kMid), RiskReject::PositionLimit)
      << "the cancelled order may still fill";
  // The race: 15 fill before the cancel arrives, then the cancel removes the other 25.
  risk.on_report(maker_fill(1, Side::Buy, 15, 25));
  EXPECT_EQ(risk.reserved(Side::Buy), 25) << "15 moved into the position";
  risk.on_report(report(EventType::Cancelled, 1, Side::Buy, 25, CommandKind::Cancel));
  EXPECT_EQ(risk.reserved(Side::Buy), 0);
  EXPECT_EQ(risk.open_orders(), 0U);
  EXPECT_EQ(risk.check(), std::nullopt);
}

// The other way the race ends: the order fills completely, and the cancel is rejected.
TEST(RiskGateway, ACancelThatLosesTheRaceIsHarmless) {
  RiskGateway risk(kUs, limits());
  ASSERT_EQ(risk.admit(limit_order(1, Side::Sell, 100, 10), 0, kMid), RiskReject::None);
  ASSERT_EQ(risk.admit(Cancel{kUs, 1}, 0, kMid), RiskReject::None);
  risk.on_report(maker_fill(1, Side::Sell, 10, 0));
  EXPECT_EQ(risk.reserved(Side::Sell), 0);
  EXPECT_FALSE(risk.tracking(1));
  Event reject = report(EventType::Reject, 1, Side::Sell, 0, CommandKind::Cancel);
  reject.reject = RejectCode::UnknownOrder;
  risk.on_report(reject);
  EXPECT_EQ(risk.check(), std::nullopt);
}

// A reduce the exchange refuses (here, to the same size) leaves the order live and fully reserved.
TEST(RiskGateway, ARejectedReduceKeepsTheOrderReserved) {
  RiskGateway risk(kUs, limits());
  ASSERT_EQ(risk.admit(limit_order(1, Side::Buy, 100, 30), 0, kMid), RiskReject::None);
  risk.on_report(report(EventType::Ack, 1, Side::Buy, 30, CommandKind::New));
  ASSERT_EQ(risk.admit(Reduce{.participant = kUs, .cl_id = 1, .new_leaves = 30}, 0, kMid),
            RiskReject::None);
  Event reject = report(EventType::Reject, 1, Side::Buy, 0, CommandKind::Reduce);
  reject.reject = RejectCode::ReduceNotSmaller;
  risk.on_report(reject);
  EXPECT_TRUE(risk.tracking(1));
  EXPECT_EQ(risk.reserved(Side::Buy), 30);
  EXPECT_EQ(risk.admit(Cancel{kUs, 1}, 0, kMid), RiskReject::None) << "still cancellable";
  EXPECT_EQ(risk.check(), std::nullopt);
}

TEST(RiskGateway, APendingReplaceReservesTheOldAndTheNewOrder) {
  RiskGateway risk(kUs, limits());
  ASSERT_EQ(risk.admit(limit_order(1, Side::Buy, 100, 30), 0, kMid), RiskReject::None);
  const Replace move{.participant = kUs,
                     .orig_cl_id = 1,
                     .new_cl_id = 2,
                     .post_only = true,
                     .price = 99,
                     .qty = 30};
  ASSERT_EQ(risk.admit(move, 0, kMid), RiskReject::None);
  EXPECT_EQ(risk.reserved(Side::Buy), 60);
  EXPECT_EQ(risk.admit(Replace{kUs, 2, 3, true, 98, 50}, 0, kMid), RiskReject::PositionLimit);
  risk.on_report(report(EventType::Replaced, 1, Side::Buy, 30, CommandKind::Replace));
  EXPECT_EQ(risk.reserved(Side::Buy), 30) << "the old order is gone";
  // A replace that the exchange rejects releases the new order and keeps the old one.
  ASSERT_EQ(risk.admit(Replace{kUs, 2, 4, true, 97, 30}, 0, kMid), RiskReject::None);
  Event reject = report(EventType::Reject, 4, Side::Buy, 0, CommandKind::Replace);
  reject.other_cl_id = 2;
  risk.on_report(reject);
  EXPECT_EQ(risk.reserved(Side::Buy), 30);
  EXPECT_TRUE(risk.tracking(2));
  EXPECT_EQ(risk.check(), std::nullopt);
}

TEST(RiskGateway, AnEmergencyStopAllowsOnlyCancelsAndReducingIoc) {
  RiskGateway risk(kUs, limits());
  ASSERT_EQ(risk.admit(limit_order(1, Side::Buy, 100, 10), 0, kMid), RiskReject::None);
  ASSERT_EQ(risk.admit(limit_order(2, Side::Sell, 101, 10), 0, kMid), RiskReject::None);
  risk.stop();
  EXPECT_EQ(risk.admit(limit_order(3, Side::Buy, 100, 1), 0, kMid), RiskReject::Stopped);
  EXPECT_EQ(risk.admit(Replace{kUs, 1, 4, true, 99, 10}, 0, kMid), RiskReject::Stopped);
  EXPECT_EQ(risk.cancellable(), (std::vector<ClientOrderId>{1, 2}));
  EXPECT_EQ(risk.admit(Cancel{kUs, 1}, 0, kMid), RiskReject::None);
  EXPECT_EQ(risk.cancellable(), (std::vector<ClientOrderId>{2}));
  // Long 25 with 10 offered: a market sell of 15 flattens; 16 would go short.
  const auto market_sell = [](ClientOrderId id, Qty qty) {
    return Command{NewOrder{.participant = kUs,
                            .cl_id = id,
                            .side = Side::Sell,
                            .type = OrderType::Market,
                            .tif = Tif::Ioc,
                            .post_only = false,
                            .price = 0,
                            .qty = qty}};
  };
  EXPECT_EQ(risk.admit(market_sell(5, 16), 25, kMid), RiskReject::Stopped);
  EXPECT_EQ(risk.admit(market_sell(5, 15), 25, kMid), RiskReject::None);
  EXPECT_EQ(risk.check(), std::nullopt);
}

TEST(RiskGateway, UnknownOrdersAreRefusedLocally) {
  RiskGateway risk(kUs, limits());
  EXPECT_EQ(risk.admit(Cancel{kUs, 7}, 0, kMid), RiskReject::UnknownOrder);
  EXPECT_EQ(risk.admit(Reduce{kUs, 7, 1}, 0, kMid), RiskReject::UnknownOrder);
  EXPECT_EQ(risk.admit(Replace{kUs, 7, 8, true, 100, 1}, 0, kMid), RiskReject::UnknownOrder);
}

}  // namespace
}  // namespace lob::sim
