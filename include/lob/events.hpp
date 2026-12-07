#pragma once

// Execution reports (docs/semantics.md sections 6 and 7). One flat value record for every event
// type: fixed size, trivially copyable, cheap to compare and hash. Fields that do not apply to an
// event type are zero, and engines must leave them zero (differential tests compare every field).

#include <array>
#include <cstdint>
#include <iosfwd>
#include <string_view>
#include <type_traits>
#include <utility>

#include "lob/commands.hpp"
#include "lob/enum_tokens.hpp"
#include "lob/types.hpp"

namespace lob {

enum class EventType : std::uint8_t {
  Ack = 1,        // order accepted (new order, or the new order of a replace)
  Reject = 2,     // command refused; book liquidity unchanged
  Trade = 3,      // one fill against one resting maker
  Rested = 4,     // GTC remainder added to the book
  Cancelled = 5,  // resting order removed by Cancel, or by Reduce to 0
  Reduced = 6,    // resting quantity lowered, priority kept
  Replaced = 7,   // old order removed by Replace (followed by the new order's ACK)
  Expired = 8,    // aggressor remainder removed: IOC/market leftover or self-trade prevention
};

enum class Reason : std::uint8_t {
  None = 0,
  UserCancel = 1,           // Cancelled by a Cancel command
  ReducedToZero = 2,        // Cancelled by a Reduce to 0
  IocRemainder = 3,         // Expired: IOC or market order with nothing left to trade against
  SelfTradePrevention = 4,  // Expired: next maker belongs to the same participant
};

enum class RejectCode : std::uint8_t {
  None = 0,
  InvalidParticipant = 1,
  DuplicateClientOrderId = 2,
  InvalidSide = 3,
  InvalidOrderType = 4,
  UnsupportedTif = 5,
  MarketNotIoc = 6,
  InvalidPrice = 7,
  PriceOutOfBand = 8,
  InvalidQty = 9,
  QtyTooLarge = 10,
  PostOnlyNotAllowed = 11,
  PostOnlyWouldCross = 12,
  UnknownOrder = 13,
  ReduceNotSmaller = 14,
  OrderCapacityExhausted = 15,
  LevelCapacityExhausted = 16,
};

template <>
struct EnumTokens<EventType> {
  static constexpr std::array entries{
      std::pair{EventType::Ack, std::string_view{"ACK"}},
      std::pair{EventType::Reject, std::string_view{"REJECT"}},
      std::pair{EventType::Trade, std::string_view{"TRADE"}},
      std::pair{EventType::Rested, std::string_view{"RESTED"}},
      std::pair{EventType::Cancelled, std::string_view{"CANCELLED"}},
      std::pair{EventType::Reduced, std::string_view{"REDUCED"}},
      std::pair{EventType::Replaced, std::string_view{"REPLACED"}},
      std::pair{EventType::Expired, std::string_view{"EXPIRED"}},
  };
};

template <>
struct EnumTokens<Reason> {
  static constexpr std::array entries{
      std::pair{Reason::UserCancel, std::string_view{"USER_CANCEL"}},
      std::pair{Reason::ReducedToZero, std::string_view{"REDUCED_TO_ZERO"}},
      std::pair{Reason::IocRemainder, std::string_view{"IOC_REMAINDER"}},
      std::pair{Reason::SelfTradePrevention, std::string_view{"SELF_TRADE"}},
  };
};

template <>
struct EnumTokens<RejectCode> {
  static constexpr std::array entries{
      std::pair{RejectCode::InvalidParticipant, std::string_view{"INVALID_PARTICIPANT"}},
      std::pair{RejectCode::DuplicateClientOrderId, std::string_view{"DUPLICATE_CL_ID"}},
      std::pair{RejectCode::InvalidSide, std::string_view{"INVALID_SIDE"}},
      std::pair{RejectCode::InvalidOrderType, std::string_view{"INVALID_ORDER_TYPE"}},
      std::pair{RejectCode::UnsupportedTif, std::string_view{"UNSUPPORTED_TIF"}},
      std::pair{RejectCode::MarketNotIoc, std::string_view{"MARKET_NOT_IOC"}},
      std::pair{RejectCode::InvalidPrice, std::string_view{"INVALID_PRICE"}},
      std::pair{RejectCode::PriceOutOfBand, std::string_view{"PRICE_OUT_OF_BAND"}},
      std::pair{RejectCode::InvalidQty, std::string_view{"INVALID_QTY"}},
      std::pair{RejectCode::QtyTooLarge, std::string_view{"QTY_TOO_LARGE"}},
      std::pair{RejectCode::PostOnlyNotAllowed, std::string_view{"POST_ONLY_NOT_ALLOWED"}},
      std::pair{RejectCode::PostOnlyWouldCross, std::string_view{"POST_ONLY_WOULD_CROSS"}},
      std::pair{RejectCode::UnknownOrder, std::string_view{"UNKNOWN_ORDER"}},
      std::pair{RejectCode::ReduceNotSmaller, std::string_view{"REDUCE_NOT_SMALLER"}},
      std::pair{RejectCode::OrderCapacityExhausted, std::string_view{"ORDER_CAPACITY"}},
      std::pair{RejectCode::LevelCapacityExhausted, std::string_view{"LEVEL_CAPACITY"}},
  };
};

// Field meaning by event type (docs/semantics.md section 7):
//   participant/cl_id/order_id/side/price : the order the event is about (the taker for TRADE,
//                                           the old order for REPLACED)
//   qty    : ACK accepted qty | TRADE fill qty | RESTED resting qty |
//            CANCELLED/REDUCED/REPLACED/EXPIRED qty removed
//   leaves : that order's remaining qty after the event
//   other_*: TRADE -> the maker (other_leaves = maker leaves after the fill);
//            REPLACED -> the new order; REJECT of a replace -> other_cl_id = orig_cl_id
//   cmd    : kind of the command that produced the event (always set)
struct Event {
  EventSeq event_seq{};
  Seq cmd_seq{};
  EventType type{};
  CommandKind cmd{};
  ParticipantId participant{};
  ClientOrderId cl_id{};
  OrderId order_id{};
  Side side{};
  Price price{};
  Qty qty{};
  Qty leaves{};
  ParticipantId other_participant{};
  ClientOrderId other_cl_id{};
  OrderId other_order_id{};
  Qty other_leaves{};
  Reason reason{};
  RejectCode reject{};
  friend bool operator==(const Event&, const Event&) = default;
};
static_assert(std::is_trivially_copyable_v<Event>);

// GoogleTest pretty-printer (defined in codec.cpp).
void PrintTo(const Event& event, std::ostream* os);

}  // namespace lob
