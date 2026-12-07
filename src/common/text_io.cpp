#include "text_io.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <istream>
#include <string>
#include <string_view>

namespace lob::text {

using namespace std::string_literals;
using Traits = std::char_traits<char>;

std::string quoted(std::string_view input) {
  constexpr std::size_t kShown = 40;
  constexpr std::string_view kHex = "0123456789abcdef";
  std::string out = "'";
  for (const char c : input.substr(0, kShown)) {
    const auto byte = static_cast<unsigned char>(c);
    if (byte >= 0x20U && byte < 0x7FU) {
      out += c;
    } else {
      out += "\\x";
      out += kHex[byte >> 4U];
      out += kHex[byte & 0xFU];
    }
  }
  out += '\'';
  if (input.size() > kShown) out += "... (" + std::to_string(input.size()) + " bytes)";
  return out;
}

void fail(const Position& at, const std::string& message) {
  throw CodecError(at.line, message, at.offset);
}

void fail_column(const Position& at, std::string_view column, const std::string& problem) {
  fail(at, "column '"s + std::string(column) + "' " + problem);
}

// ---- LineReader ------------------------------------------------------------------------------

LineReader::LineReader(std::istream& in) : buf_(in.rdbuf()) {
  // Room for the longest legal line plus a '\r', and one byte to detect an over-long line.
  buffer_.reserve(kMaxLineLength + 2);
}

LineStatus LineReader::read() {
  buffer_.clear();
  start_ = offset_;
  mid_line_ = false;
  if (buf_ == nullptr) return LineStatus::End;
  for (;;) {
    const Traits::int_type c = buf_->sbumpc();
    if (Traits::eq_int_type(c, Traits::eof())) {
      if (buffer_.empty()) return LineStatus::End;
      ++line_;
      return LineStatus::Unterminated;
    }
    ++offset_;
    const char ch = Traits::to_char_type(c);
    if (ch == '\n') break;
    // kMaxLineLength characters plus a '\r' are legal; one more is not, so stop reading here.
    if (buffer_.size() == kMaxLineLength + 1) {
      ++line_;
      mid_line_ = true;
      return LineStatus::TooLong;
    }
    buffer_.push_back(ch);
  }
  ++line_;
  if (!buffer_.empty() && buffer_.back() == '\r') buffer_.pop_back();
  return buffer_.size() > kMaxLineLength ? LineStatus::TooLong : LineStatus::Line;
}

bool LineReader::next() {
  switch (read()) {
    case LineStatus::Line:
      return true;
    case LineStatus::End:
      return false;
    case LineStatus::Unterminated:
      fail(position(), "truncated line: missing newline at end of file");
    case LineStatus::TooLong:
      fail(position(), "line longer than " + std::to_string(kMaxLineLength) + " bytes");
  }
  return false;
}

bool LineReader::skip_rest_of_line() {
  if (!mid_line_) return true;
  mid_line_ = false;
  for (;;) {
    const Traits::int_type c = buf_->sbumpc();
    if (Traits::eq_int_type(c, Traits::eof())) return false;
    ++offset_;
    if (Traits::to_char_type(c) == '\n') return true;
  }
}

bool LineReader::at_end() const {
  return buf_ == nullptr || Traits::eq_int_type(buf_->sgetc(), Traits::eof());
}

// ---- fields ----------------------------------------------------------------------------------

bool parse_flag(std::string_view field, const Position& at, std::string_view column) {
  if (field == "0") return false;
  if (field == "1") return true;
  fail_column(at, column, "must be 0 or 1, got " + quoted(field));
}

void require_empty(std::string_view field, const Position& at, std::string_view column,
                   std::string_view record) {
  if (!field.empty()) fail_column(at, column, "must be empty for " + std::string(record));
}

namespace {
constexpr std::string_view kHexDigits = "0123456789abcdef";
constexpr std::size_t kHex64Length = 18;  // "0x" + 16 digits
}  // namespace

std::uint64_t parse_hex64(std::string_view field, const Position& at, std::string_view column) {
  if (field.size() != kHex64Length || !field.starts_with("0x")) {
    fail_column(at, column, "must be 0x and 16 lowercase hex digits, got " + quoted(field));
  }
  std::uint64_t value = 0;
  for (const char c : field.substr(2)) {
    const std::size_t digit = kHexDigits.find(c);
    if (digit == std::string_view::npos) {
      fail_column(at, column,
                  "has a character that is not a lowercase hex digit: " + quoted(field));
    }
    value = (value << 4U) | digit;
  }
  return value;
}

std::string format_hex64(std::uint64_t value) {
  std::string out(kHex64Length, '0');
  out[1] = 'x';
  for (std::size_t i = kHex64Length; i-- > 2;) {
    out[i] = kHexDigits[value & 0xFU];
    value >>= 4U;
  }
  return out;
}

// ---- header lines ----------------------------------------------------------------------------

std::uint32_t parse_version_line(std::string_view text, std::string_view magic,
                                 std::uint32_t supported, const Position& at) {
  const std::size_t comma = text.find(',');
  if (comma == std::string_view::npos || text.substr(0, comma) != magic) {
    fail(at, "expected '" + std::string(magic) + ",v<version>' as the first line");
  }
  const std::string_view version = text.substr(comma + 1);
  if (version.size() < 2 || version.front() != 'v') {
    fail(at, "malformed version " + quoted(version));
  }
  const auto number = parse_number<std::uint32_t>(version.substr(1), at, "version");
  if (number != supported) {
    fail(at, "unsupported format version " + std::to_string(number) + " (this build reads v" +
                 std::to_string(supported) + ")");
  }
  return number;
}

void expect_columns(std::string_view text, std::string_view expected, const Position& at) {
  if (text != expected) fail(at, "column header must be exactly: " + std::string(expected));
}

TaggedLine::TaggedLine(std::string_view text, std::string_view tag,
                       std::initializer_list<std::string_view> keys, const Position& at)
    : noun_(tag.substr(1)), at_(at) {
  const std::size_t tag_end = text.find(',');
  if (text.substr(0, tag_end) != tag) fail(at, "expected '" + std::string(tag) + "' header line");
  for (std::size_t start = tag_end; start != std::string_view::npos;) {
    const std::size_t comma = text.find(',', start + 1);
    const std::size_t length =
        comma == std::string_view::npos ? std::string_view::npos : comma - start - 1;
    const std::string_view item = text.substr(start + 1, length);
    start = comma;
    const std::size_t eq = item.find('=');
    if (eq == std::string_view::npos) {
      fail(at, std::string(noun_) + " field " + quoted(item) + " is not key=value");
    }
    const std::string_view key = item.substr(0, eq);
    if (std::ranges::find(keys, key) == keys.end()) {
      fail(at, "unknown " + std::string(noun_) + " key " + quoted(key));
    }
    for (const Item& existing : items_) {
      if (existing.key == key) {
        fail(at, std::string(noun_) + " key " + quoted(key) + " repeated");
      }
    }
    items_.push_back({key, item.substr(eq + 1)});
  }
}

std::string_view TaggedLine::take(std::string_view key) {
  for (const Item& item : items_) {
    if (item.key == key) return item.value;
  }
  fail(at_, std::string(noun_) + " key '" + std::string(key) + "' missing");
}

InstrumentConfig parse_instrument_line(std::string_view text, const Position& at) {
  TaggedLine line(
      text, kInstrumentTag,
      {"symbol", "min_price", "max_price", "max_order_qty", "tick_value", "lot_multiplier"}, at);
  InstrumentConfig inst;
  inst.symbol = std::string(line.value("symbol"));
  inst.min_price = line.number<Price>("min_price");
  inst.max_price = line.number<Price>("max_price");
  inst.max_order_qty = line.number<Qty>("max_order_qty");
  inst.tick_value = line.number<std::int64_t>("tick_value");
  inst.lot_multiplier = line.number<std::int64_t>("lot_multiplier");
  if (const auto problem = validate(EngineConfig{inst, Capacity{}})) {
    fail(at, "invalid instrument: " + *problem);
  }
  return inst;
}

Capacity parse_capacity_line(std::string_view text, const InstrumentConfig& instrument,
                             const Position& at) {
  TaggedLine line(text, kCapacityTag, {"max_live_orders", "max_price_levels", "max_participants"},
                  at);
  Capacity cap;
  cap.max_live_orders = line.number<std::uint32_t>("max_live_orders");
  cap.max_price_levels = line.number<std::uint32_t>("max_price_levels");
  cap.max_participants = line.number<std::uint32_t>("max_participants");
  if (const auto problem = validate(EngineConfig{instrument, cap})) {
    fail(at, "invalid capacity: " + *problem);
  }
  return cap;
}

std::string format_instrument_line(const InstrumentConfig& inst) {
  return std::string(kInstrumentTag) + ",symbol=" + inst.symbol +
         ",min_price=" + std::to_string(inst.min_price) +
         ",max_price=" + std::to_string(inst.max_price) +
         ",max_order_qty=" + std::to_string(inst.max_order_qty) +
         ",tick_value=" + std::to_string(inst.tick_value) +
         ",lot_multiplier=" + std::to_string(inst.lot_multiplier);
}

std::string format_capacity_line(const Capacity& cap) {
  return std::string(kCapacityTag) + ",max_live_orders=" + std::to_string(cap.max_live_orders) +
         ",max_price_levels=" + std::to_string(cap.max_price_levels) +
         ",max_participants=" + std::to_string(cap.max_participants);
}

}  // namespace lob::text
