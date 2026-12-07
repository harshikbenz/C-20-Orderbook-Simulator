// Gate A4, extreme arithmetic: every field at its type's limit is either rejected with the
// documented code or handled exactly, and nothing overflows. Run under UBSan (the asan preset),
// any signed overflow aborts the test.

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

#include "lob/config.hpp"
#include "lob/reference_book.hpp"
#include "support/harness.hpp"

namespace lob::test {
namespace {

constexpr auto kI64Max = std::numeric_limits<std::int64_t>::max();
constexpr auto kI64Min = std::numeric_limits<std::int64_t>::min();
constexpr auto kU64Max = std::numeric_limits<std::uint64_t>::max();
constexpr auto kU32Max = std::numeric_limits<std::uint32_t>::max();

template <class Book>
class Extremes : public ::testing::Test {};
TYPED_TEST_SUITE(Extremes, Engines);

TYPED_TEST(Extremes, FieldsAtTheirLimitsAreRejectedAndChangeNoLiquidity) {
  Harness<TypeParam> h;
  ASSERT_TRUE(h.send(sell(2, 1, 105, 10)).applied());
  ASSERT_TRUE(h.send(buy(3, 1, 95, 10)).applied());
  const Snapshot book = h.snapshot();

  const auto bad_enum = [](NewOrder order, int which) {
    if (which == 0) order.side = static_cast<Side>(0xFF);
    if (which == 1) order.type = static_cast<OrderType>(0xFF);
    if (which == 2) order.tif = static_cast<Tif>(0xFF);
    return order;
  };
  const NewOrder base = std::get<NewOrder>(buy(1, 0, 100, 5));
  ClientOrderId id = 10;
  const auto with = [&base, &id](Price price, Qty qty) {
    NewOrder order = base;
    order.cl_id = ++id;
    order.price = price;
    order.qty = qty;
    return Command{order};
  };
  const struct {
    Command command;
    RejectCode code;
  } cases[] = {
      {with(kI64Max, 5), RejectCode::PriceOutOfBand},
      {with(kI64Min, 5), RejectCode::InvalidPrice},
      {with(100, kI64Max), RejectCode::QtyTooLarge},
      {with(100, kI64Min), RejectCode::InvalidQty},
      {market(1, 20, Side::Buy, kI64Max), RejectCode::QtyTooLarge},
      {limit(kU32Max, 1, Side::Buy, 100, 5), RejectCode::InvalidParticipant},
      {[&] {
         NewOrder order = std::get<NewOrder>(market(1, 21, Side::Sell, 5));
         order.price = kI64Min;
         return Command{order};
       }(),
       RejectCode::InvalidPrice},
      {[&] {
         NewOrder o = bad_enum(base, 0);
         o.cl_id = 22;
         return Command{o};
       }(),
       RejectCode::InvalidSide},
      {[&] {
         NewOrder o = bad_enum(base, 1);
         o.cl_id = 23;
         return Command{o};
       }(),
       RejectCode::InvalidOrderType},
      {[&] {
         NewOrder o = bad_enum(base, 2);
         o.cl_id = 24;
         return Command{o};
       }(),
       RejectCode::UnsupportedTif},
      {reduce(2, 1, kI64Min), RejectCode::InvalidQty},
      {reduce(2, 1, kI64Max), RejectCode::ReduceNotSmaller},
      {replace(2, 1, 30, kI64Max, 5), RejectCode::PriceOutOfBand},
      {replace(2, 1, 31, kI64Min, 5), RejectCode::InvalidPrice},
      {replace(2, 1, 32, 105, kI64Max), RejectCode::QtyTooLarge},
      {replace(2, 1, 33, 105, kI64Min), RejectCode::InvalidQty},
      {cancel(2, kU64Max), RejectCode::UnknownOrder},
      {cancel(kU32Max, 1), RejectCode::InvalidParticipant},
  };
  for (const auto& c : cases) {
    const Result r = h.send(c.command);
    EXPECT_TRUE(r.rejected_with(c.code))
        << "want reject " << static_cast<int>(c.code) << ", got status "
        << static_cast<int>(r.status.status) << " reject " << static_cast<int>(r.status.reject);
    EXPECT_EQ(h.snapshot().bids, book.bids);
    EXPECT_EQ(h.snapshot().asks, book.asks);
  }
}

// The largest client ID is valid. It uses up the participant's ID space, by design.
TYPED_TEST(Extremes, LargestClientIdWorksOnceAndOtherParticipantsAreUnaffected) {
  Harness<TypeParam> h;
  EXPECT_TRUE(h.send(buy(1, kU64Max, 100, 5)).applied());
  EXPECT_TRUE(h.send(buy(1, kU64Max, 100, 5)).rejected_with(RejectCode::DuplicateClientOrderId));
  EXPECT_TRUE(h.send(buy(1, 7, 100, 5)).rejected_with(RejectCode::DuplicateClientOrderId));
  EXPECT_TRUE(h.send(buy(2, 7, 100, 5)).applied());
  EXPECT_TRUE(h.send(reduce(1, kU64Max, 1)).applied());
  EXPECT_TRUE(h.send(cancel(1, kU64Max)).applied());
}

TYPED_TEST(Extremes, TimestampsAtTheirLimitsAreCarriedNotInterpreted) {
  Harness<TypeParam> h;
  EXPECT_TRUE(h.send_envelope(Envelope{1, kI64Max, sell(1, 1, 100, 5)}).applied());
  EXPECT_TRUE(h.send_envelope(Envelope{2, kI64Min, buy(2, 1, 100, 5)}).applied());
  EXPECT_TRUE(h.snapshot().asks.empty());
}

// The largest legal configuration for quantities: validate() allows max_live_orders *
// max_order_qty to reach INT64_MAX - 1, so a full level total sits one below the int64 limit.
TYPED_TEST(Extremes, LevelTotalsAtTheInt64EdgeDoNotOverflow) {
  constexpr Qty kHalf = kI64Max / 2;  // 2 * kHalf = INT64_MAX - 1
  EngineConfig config = test_config(Capacity{.max_live_orders = 2});
  config.instrument.min_price = 1;
  config.instrument.max_price = 1;  // price * qty * tick_value must fit too
  config.instrument.max_order_qty = kHalf;
  ASSERT_EQ(validate(config), std::nullopt);
  Harness<TypeParam> h(config);

  ASSERT_TRUE(h.send(sell(1, 1, 1, kHalf)).applied());
  ASSERT_TRUE(h.send(sell(2, 1, 1, kHalf)).applied());
  EXPECT_EQ(h.book().top().ask_qty, kI64Max - 1);
  EXPECT_TRUE(h.send(sell(3, 1, 1, 1)).rejected_with(RejectCode::OrderCapacityExhausted));
  EXPECT_EQ(h.book().top().ask_qty, kI64Max - 1) << "capacity reject changed liquidity";

  const Result sweep = h.send(market(3, 2, Side::Buy, kHalf));
  ASSERT_TRUE(sweep.applied());
  ASSERT_EQ(sweep.types(), (std::vector<EventType>{EventType::Ack, EventType::Trade}));
  EXPECT_EQ(sweep.events[1].qty, kHalf);
  EXPECT_EQ(sweep.events[1].other_leaves, 0);
  EXPECT_EQ(h.book().top().ask_qty, kHalf);

  const Result reduced = h.send(reduce(2, 1, 1));
  ASSERT_TRUE(reduced.applied());
  EXPECT_EQ(reduced.events[0].qty, kHalf - 1);
  EXPECT_TRUE(h.send(limit(3, 3, Side::Buy, 1, kHalf, Tif::Ioc)).applied());
  EXPECT_TRUE(h.snapshot().asks.empty());
}

// validate() refuses every configuration that could overflow, so the engine never sees one.
TEST(ExtremeConfigs, OverflowingConfigurationsNeverReachAnEngine) {
  EngineConfig config = test_config(Capacity{.max_live_orders = 2});
  config.instrument.max_price = 1;
  config.instrument.max_order_qty = kI64Max / 2 + 1;  // two of them overflow a level total
  EXPECT_NE(validate(config), std::nullopt);
  EXPECT_THROW((void)ReferenceBook(config), std::invalid_argument);

  config = test_config();
  config.instrument.max_price = kI64Max;
  config.instrument.max_order_qty = 2;  // max_price * qty overflows
  EXPECT_NE(validate(config), std::nullopt);
}

}  // namespace
}  // namespace lob::test
