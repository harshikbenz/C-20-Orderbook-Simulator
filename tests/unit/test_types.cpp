#include <gtest/gtest.h>

#include <utility>

#include "lob/book.hpp"
#include "lob/commands.hpp"
#include "lob/config.hpp"
#include "lob/enum_tokens.hpp"
#include "lob/events.hpp"
#include "lob/snapshot.hpp"
#include "lob/types.hpp"

namespace lob {
namespace {

template <TokenEnum E>
void expect_tokens_round_trip() {
  for (const auto& [value, text] : EnumTokens<E>::entries) {
    EXPECT_TRUE(is_known(value));
    EXPECT_EQ(to_token(value), text);
    EXPECT_EQ(from_token<E>(text), value);
  }
  EXPECT_EQ(to_token(E{}), std::string_view{});
  EXPECT_EQ(from_token<E>(""), E{});
  EXPECT_FALSE(is_known(E{}));
  EXPECT_EQ(from_token<E>("NOT_A_TOKEN"), std::nullopt);
}

TEST(EnumTokens, EveryEnumRoundTrips) {
  expect_tokens_round_trip<Side>();
  expect_tokens_round_trip<OrderType>();
  expect_tokens_round_trip<Tif>();
  expect_tokens_round_trip<CommandKind>();
  expect_tokens_round_trip<EventType>();
  expect_tokens_round_trip<Reason>();
  expect_tokens_round_trip<RejectCode>();
}

TEST(EnumTokens, OutOfRangeValuesHaveNoToken) {
  // A binary codec or fuzzer can put any byte in an enum field; the engine must catch it.
  const auto bogus = static_cast<Side>(7);
  EXPECT_FALSE(is_known(bogus));
  EXPECT_FALSE(is_unset(bogus));
  EXPECT_EQ(to_token(bogus), std::nullopt);
}

TEST(EnumTokens, ZeroMeansUnset) {
  EXPECT_TRUE(is_unset(Side{}));
  EXPECT_TRUE(is_unset(Reason::None));
  EXPECT_TRUE(is_unset(RejectCode::None));
  // Default-constructed records therefore start fully "not applicable".
  const Event event{};
  EXPECT_TRUE(is_unset(event.type));
  EXPECT_TRUE(is_unset(event.side));
}

TEST(Commands, KindAndParticipantAreDerivedFromTheVariant) {
  static_assert(kind_of(Command{NewOrder{}}) == CommandKind::New);
  static_assert(kind_of(Command{Cancel{}}) == CommandKind::Cancel);
  static_assert(kind_of(Command{Reduce{}}) == CommandKind::Reduce);
  static_assert(kind_of(Command{Replace{}}) == CommandKind::Replace);
  static_assert(participant_of(Command{Replace{.participant = 9}}) == 9);
  EXPECT_EQ(participant_of(Command{Cancel{.participant = 4, .cl_id = 1}}), 4U);
}

TEST(Commands, OppositeSide) {
  static_assert(opposite(Side::Buy) == Side::Sell);
  static_assert(opposite(Side::Sell) == Side::Buy);
}

// The OrderBook concept accepts exactly the shape the engines will have.
struct ConformingBook {
  explicit ConformingBook(EngineConfig /*config*/) {}
  ConformingBook(EngineConfig /*config*/, const Snapshot& /*snapshot*/) {}
  template <EventSink S>
  ApplyResult apply(const Envelope& /*envelope*/, S& /*sink*/) {
    return {};
  }
  [[nodiscard]] TopOfBook top() const { return {}; }
  [[nodiscard]] Snapshot snapshot() const { return {}; }
};
struct MissingSnapshot {
  template <EventSink S>
  ApplyResult apply(const Envelope& /*envelope*/, S& /*sink*/) {
    return {};
  }
  [[nodiscard]] TopOfBook top() const { return {}; }
};
static_assert(OrderBook<ConformingBook>);
static_assert(!OrderBook<MissingSnapshot>);
// Recovery needs every engine to be constructible from a snapshot.
struct NotRestorable : ConformingBook {
  explicit NotRestorable(EngineConfig config) : ConformingBook(std::move(config)) {}
};
static_assert(!OrderBook<NotRestorable>);
static_assert(EventSink<CountingSink>);

TEST(Concepts, CountingSinkCounts) {
  CountingSink sink;
  sink.on_event(Event{});
  sink.on_event(Event{});
  EXPECT_EQ(sink.count, 2U);
}

}  // namespace
}  // namespace lob
