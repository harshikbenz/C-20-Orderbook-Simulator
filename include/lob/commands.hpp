#pragma once

// Inbound commands (docs/semantics.md section 3). Fields are plain values: the engine validates
// every field, including enum ranges, and never trusts the producer.

#include <array>
#include <cstdint>
#include <iosfwd>
#include <string_view>
#include <utility>
#include <variant>

#include "lob/enum_tokens.hpp"
#include "lob/types.hpp"

namespace lob {

struct NewOrder {
  ParticipantId participant{};
  ClientOrderId cl_id{};
  Side side{};
  OrderType type{};
  Tif tif{};
  bool post_only{false};  // rest-only: rejected instead of trading if it would cross
  Price price{};          // limit price in ticks; must be 0 for market orders
  Qty qty{};
  friend bool operator==(const NewOrder&, const NewOrder&) = default;
};

struct Cancel {
  ParticipantId participant{};
  ClientOrderId cl_id{};  // the participant's order to cancel
  friend bool operator==(const Cancel&, const Cancel&) = default;
};

struct Reduce {
  ParticipantId participant{};
  ClientOrderId cl_id{};  // the participant's order to reduce
  Qty new_leaves{};       // strictly smaller than current leaves; 0 cancels; keeps priority
  friend bool operator==(const Reduce&, const Reduce&) = default;
};

// Cancel-replace: removes the old order and enters a new GTC limit order on the same side with a
// new client ID. Always loses time priority.
struct Replace {
  ParticipantId participant{};
  ClientOrderId orig_cl_id{};
  ClientOrderId new_cl_id{};
  bool post_only{false};
  Price price{};
  Qty qty{};
  friend bool operator==(const Replace&, const Replace&) = default;
};

using Command = std::variant<NewOrder, Cancel, Reduce, Replace>;

enum class CommandKind : std::uint8_t { New = 1, Cancel = 2, Reduce = 3, Replace = 4 };

template <>
struct EnumTokens<CommandKind> {
  static constexpr std::array entries{std::pair{CommandKind::New, std::string_view{"NEW"}},
                                      std::pair{CommandKind::Cancel, std::string_view{"CXL"}},
                                      std::pair{CommandKind::Reduce, std::string_view{"RED"}},
                                      std::pair{CommandKind::Replace, std::string_view{"RPL"}}};
};

// Every alternative is nothrow-copyable, so a Command can never become valueless_by_exception:
// index() is always 0..3 and std::visit cannot throw. That is why the helpers below are noexcept.
static_assert(std::is_nothrow_copy_constructible_v<NewOrder> &&
              std::is_nothrow_copy_constructible_v<Cancel> &&
              std::is_nothrow_copy_constructible_v<Reduce> &&
              std::is_nothrow_copy_constructible_v<Replace>);

// Variant alternative order matches the CommandKind values.
static_assert(std::is_same_v<std::variant_alternative_t<0, Command>, NewOrder>);
static_assert(std::is_same_v<std::variant_alternative_t<1, Command>, Cancel>);
static_assert(std::is_same_v<std::variant_alternative_t<2, Command>, Reduce>);
static_assert(std::is_same_v<std::variant_alternative_t<3, Command>, Replace>);

[[nodiscard]] constexpr CommandKind kind_of(const Command& command) noexcept {
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): index() is never npos (above)
  return static_cast<CommandKind>(command.index() + 1);
}

// NOLINTNEXTLINE(bugprone-exception-escape): std::visit cannot throw here (see above)
[[nodiscard]] constexpr ParticipantId participant_of(const Command& command) noexcept {
  return std::visit([](const auto& c) { return c.participant; }, command);
}

// A command stamped by the sequencer. `seq` is authoritative for processing order;
// `exchange_time` is informational (the engine never matches on time).
struct Envelope {
  Seq seq{};
  TimeNs exchange_time{};
  Command command;
  friend bool operator==(const Envelope&, const Envelope&) = default;
};

// GoogleTest pretty-printer (defined in codec.cpp).
void PrintTo(const Envelope& envelope, std::ostream* os);

}  // namespace lob
