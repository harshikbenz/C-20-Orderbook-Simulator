#pragma once

// Scalar vocabulary shared by every component. See docs/semantics.md section 2 for the identity
// model (participant, client order ID, exchange order ID, sequences).

#include <array>
#include <cstdint>
#include <string_view>
#include <utility>

#include "lob/enum_tokens.hpp"

namespace lob {

using ParticipantId = std::uint32_t;  // valid range 1..Capacity::max_participants; 0 = none
using ClientOrderId = std::uint64_t;  // chosen by the participant; increasing per participant
using OrderId = std::uint64_t;        // assigned by the exchange on ACK; 1, 2, 3, ...; 0 = none
using Seq = std::uint64_t;            // command sequence assigned at ingress; first command = 1
using EventSeq = std::uint64_t;       // engine event sequence; first event = 1
using Price = std::int64_t;   // integer ticks; limit prices > 0; 0 = none (market / empty side)
using Qty = std::int64_t;     // integer lots
using TimeNs = std::int64_t;  // nanoseconds on the simulator's virtual clock

enum class Side : std::uint8_t { Buy = 1, Sell = 2 };
enum class OrderType : std::uint8_t { Limit = 1, Market = 2 };
enum class Tif : std::uint8_t { Gtc = 1, Ioc = 2 };

template <>
struct EnumTokens<Side> {
  static constexpr std::array entries{std::pair{Side::Buy, std::string_view{"B"}},
                                      std::pair{Side::Sell, std::string_view{"S"}}};
};
template <>
struct EnumTokens<OrderType> {
  static constexpr std::array entries{std::pair{OrderType::Limit, std::string_view{"LMT"}},
                                      std::pair{OrderType::Market, std::string_view{"MKT"}}};
};
template <>
struct EnumTokens<Tif> {
  static constexpr std::array entries{std::pair{Tif::Gtc, std::string_view{"GTC"}},
                                      std::pair{Tif::Ioc, std::string_view{"IOC"}}};
};

// Precondition: is_known(side).
[[nodiscard]] constexpr Side opposite(Side side) noexcept {
  return side == Side::Buy ? Side::Sell : Side::Buy;
}

}  // namespace lob
