#pragma once

// Building blocks shared by the strict text formats (commands, events, journal, snapshot):
//
//   parse_*      field parsers that throw CodecError naming the position and the column
//   RowBuilder   canonical row writer
//   TaggedLine   "#tag,key=value,..." header lines (instrument, capacity, state, ...)
//
// Private to the library: only src/ includes this header.

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iosfwd>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

#include "lob/codec.hpp"
#include "lob/config.hpp"
#include "lob/detail/line_reader.hpp"
#include "lob/enum_tokens.hpp"

namespace lob::text {

// Input text quoted for an error message: in single quotes, bytes outside printable ASCII as
// \xNN (a NUL would otherwise cut what() short), and at most 40 bytes of it.
[[nodiscard]] std::string quoted(std::string_view input);

[[noreturn]] void fail(const Position& at, const std::string& message);
[[noreturn]] void fail_column(const Position& at, std::string_view column,
                              const std::string& problem);

// ---- fields ----------------------------------------------------------------------------------

template <std::size_t N>
[[nodiscard]] std::array<std::string_view, N> split_fields(std::string_view row,
                                                           const Position& at) {
  std::array<std::string_view, N> fields{};
  std::size_t count = 0;
  std::size_t start = 0;
  for (;;) {
    const std::size_t comma = row.find(',', start);
    const std::size_t end = comma == std::string_view::npos ? row.size() : comma;
    if (count == N) fail(at, "too many columns (expected " + std::to_string(N) + ")");
    fields[count++] = row.substr(start, end - start);
    if (comma == std::string_view::npos) break;
    start = comma + 1;
  }
  if (count != N) {
    fail(at, "expected " + std::to_string(N) + " columns, found " + std::to_string(count));
  }
  return fields;
}

// A decimal integer: no sign for unsigned types, no leading '+', no spaces, in range.
template <class T>
[[nodiscard]] T parse_number(std::string_view field, const Position& at, std::string_view column) {
  static_assert(std::is_integral_v<T>);
  if (field.empty()) fail_column(at, column, "is required");
  T value{};
  const char* const first = field.data();
  const char* const last = first + field.size();
  const auto [ptr, ec] = std::from_chars(first, last, value);
  if (ec == std::errc::result_out_of_range) fail_column(at, column, "is out of range");
  if (ec != std::errc{} || ptr != last) {
    fail_column(at, column, "is not an integer: " + quoted(field));
  }
  return value;
}

template <TokenEnum E>
[[nodiscard]] E parse_enum(std::string_view field, const Position& at, std::string_view column) {
  const std::optional<E> value = from_token<E>(field);
  if (!value) fail_column(at, column, "has unknown value " + quoted(field));
  return *value;
}

template <TokenEnum E>
[[nodiscard]] E parse_required_enum(std::string_view field, const Position& at,
                                    std::string_view column) {
  const E value = parse_enum<E>(field, at, column);
  if (is_unset(value)) fail_column(at, column, "is required");
  return value;
}

[[nodiscard]] bool parse_flag(std::string_view field, const Position& at, std::string_view column);
void require_empty(std::string_view field, const Position& at, std::string_view column,
                   std::string_view record);

// Hashes and checksums are written as "0x" and exactly 16 lowercase hex digits.
[[nodiscard]] std::uint64_t parse_hex64(std::string_view field, const Position& at,
                                        std::string_view column);
[[nodiscard]] std::string format_hex64(std::uint64_t value);

// ---- writing ---------------------------------------------------------------------------------

class RowBuilder {
 public:
  // What token() does with an enum value outside its enumerators.
  enum class Unknown : std::uint8_t {
    Throw,
    Show,  // writes "?<value>", which no parser accepts: for messages only
  };
  explicit RowBuilder(std::string& out, Unknown unknown = Unknown::Throw)
      : out_(&out), unknown_(unknown) {}

  void empty() { separator(); }

  template <class T>
  void number(T value) {
    static_assert(std::is_integral_v<T>);
    separator();
    std::array<char, 24> buffer{};
    const auto [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    (void)ec;  // 24 bytes always fit a 64-bit integer
    out_->append(buffer.data(), static_cast<std::size_t>(ptr - buffer.data()));
  }

  // A value outside the enumerators has no token: throws std::invalid_argument, or with
  // Unknown::Show writes "?<value>".
  template <TokenEnum E>
  void token(E value) {
    separator();
    const std::optional<std::string_view> text = to_token(value);
    if (text) {
      out_->append(*text);
      return;
    }
    const std::string number = std::to_string(static_cast<unsigned>(value));
    if (unknown_ == Unknown::Throw) {
      throw std::invalid_argument("enum value " + number + " has no text token");
    }
    out_->append("?" + number);
  }

  void flag(bool value) {
    separator();
    out_->push_back(value ? '1' : '0');
  }

  void raw(std::string_view text) {
    separator();
    out_->append(text);
  }

 private:
  void separator() {
    if (!first_) out_->push_back(',');
    first_ = false;
  }
  std::string* out_;
  Unknown unknown_;
  bool first_ = true;
};

// ---- header lines ----------------------------------------------------------------------------

// "<magic>,v<version>"; throws unless the version is exactly `supported`.
std::uint32_t parse_version_line(std::string_view text, std::string_view magic,
                                 std::uint32_t supported, const Position& at);
void expect_columns(std::string_view text, std::string_view expected, const Position& at);

// "#tag,key=value,key=value". Each key must be one of `keys` and appear once; reading a key that
// is absent throws.
class TaggedLine {
 public:
  TaggedLine(std::string_view text, std::string_view tag,
             std::initializer_list<std::string_view> keys, const Position& at);

  template <class T>
  [[nodiscard]] T number(std::string_view key) {
    return parse_number<T>(take(key), at_, key);
  }
  [[nodiscard]] std::uint64_t hex64(std::string_view key) {
    return parse_hex64(take(key), at_, key);
  }
  [[nodiscard]] std::string_view value(std::string_view key) { return take(key); }

 private:
  struct Item {
    std::string_view key;
    std::string_view value;
  };
  [[nodiscard]] std::string_view take(std::string_view key);

  std::string_view noun_;  // the tag without '#', for messages
  Position at_;
  std::vector<Item> items_;
};

// The command-row parser of lob/codec.hpp, reporting the byte offset too (the journal uses it).
[[nodiscard]] Envelope parse_command_at(std::string_view row, const Position& at);

inline constexpr std::string_view kCapacityTag = "#capacity";

// Both validate what they parse and throw CodecError naming the problem.
[[nodiscard]] InstrumentConfig parse_instrument_line(std::string_view text, const Position& at);
[[nodiscard]] Capacity parse_capacity_line(std::string_view text,
                                           const InstrumentConfig& instrument, const Position& at);
[[nodiscard]] std::string format_instrument_line(const InstrumentConfig& instrument);
[[nodiscard]] std::string format_capacity_line(const Capacity& capacity);

}  // namespace lob::text
