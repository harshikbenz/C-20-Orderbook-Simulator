#pragma once

// Text tokens for enums, used by the CSV codec and test output.
//
// Every project enum reserves the value 0 for "unset". Unset maps to the empty token in both
// directions. A value outside the enumerators (which a binary codec or fuzzer can produce, because
// an enum class with a fixed underlying type can hold any value of that type) has no token.

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

namespace lob {

// Specialise per enum with a constexpr array of (enumerator, token) pairs:
//   static constexpr std::array entries{std::pair{E::A, std::string_view{"A"}}, ...};
template <class E>
struct EnumTokens;

template <class E>
concept TokenEnum = std::is_enum_v<E> && requires { EnumTokens<E>::entries; };

template <TokenEnum E>
[[nodiscard]] constexpr bool is_unset(E value) noexcept {
  return static_cast<std::underlying_type_t<E>>(value) == 0;
}

// True for a named enumerator; false for unset (0) and out-of-range values.
template <TokenEnum E>
[[nodiscard]] constexpr bool is_known(E value) noexcept {
  return std::ranges::any_of(EnumTokens<E>::entries,
                             [value](const auto& entry) { return entry.first == value; });
}

template <TokenEnum E>
[[nodiscard]] constexpr std::optional<std::string_view> to_token(E value) noexcept {
  if (is_unset(value)) return std::string_view{};
  for (const auto& [enumerator, text] : EnumTokens<E>::entries) {
    if (enumerator == value) return text;
  }
  return std::nullopt;
}

template <TokenEnum E>
[[nodiscard]] constexpr std::optional<E> from_token(std::string_view text) noexcept {
  if (text.empty()) return E{};
  for (const auto& [enumerator, token] : EnumTokens<E>::entries) {
    if (token == text) return enumerator;
  }
  return std::nullopt;
}

}  // namespace lob
