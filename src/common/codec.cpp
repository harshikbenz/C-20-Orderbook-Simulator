#include "lob/codec.hpp"

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <istream>
#include <optional>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "lob/enum_tokens.hpp"

namespace lob {
namespace {

using namespace std::string_literals;

template <class... Ts>
struct Overloaded : Ts... {
  using Ts::operator()...;
};
template <class... Ts>
Overloaded(Ts...) -> Overloaded<Ts...>;

[[noreturn]] void fail(std::size_t line, std::string_view column, const std::string& problem) {
  throw CodecError(line, "column '"s + std::string(column) + "' " + problem);
}

// ---- reading ---------------------------------------------------------------------------------

// Reads one '\n'-terminated line into `out` (a trailing '\r' is dropped). Returns false at a clean
// end of file. A last line without its newline is a truncated write and is an error, never data.
bool read_line(std::istream& in, std::string& out, std::size_t& line) {
  if (!std::getline(in, out)) {
    if (in.bad()) throw CodecError(line + 1, "I/O error while reading");
    return false;
  }
  ++line;
  if (in.eof()) throw CodecError(line, "truncated line: missing newline at end of file");
  if (!out.empty() && out.back() == '\r') out.pop_back();
  if (out.size() > kMaxLineLength) {
    throw CodecError(line, "line longer than " + std::to_string(kMaxLineLength) + " bytes");
  }
  return true;
}

template <std::size_t N>
std::array<std::string_view, N> split_fields(std::string_view row, std::size_t line) {
  std::array<std::string_view, N> fields{};
  std::size_t count = 0;
  std::size_t start = 0;
  for (;;) {
    const std::size_t comma = row.find(',', start);
    const std::size_t end = comma == std::string_view::npos ? row.size() : comma;
    if (count == N) {
      throw CodecError(line, "too many columns (expected " + std::to_string(N) + ")");
    }
    fields[count++] = row.substr(start, end - start);
    if (comma == std::string_view::npos) break;
    start = comma + 1;
  }
  if (count != N) {
    throw CodecError(line,
                     "expected " + std::to_string(N) + " columns, found " + std::to_string(count));
  }
  return fields;
}

template <class T>
T parse_number(std::string_view field, std::size_t line, std::string_view column) {
  static_assert(std::is_integral_v<T>);
  if (field.empty()) fail(line, column, "is required");
  T value{};
  const char* const first = field.data();
  const char* const last = first + field.size();
  const auto [ptr, ec] = std::from_chars(first, last, value);
  if (ec == std::errc::result_out_of_range) fail(line, column, "is out of range");
  if (ec != std::errc{} || ptr != last) {
    fail(line, column, "is not an integer: '" + std::string(field) + "'");
  }
  return value;
}

template <TokenEnum E>
E parse_enum(std::string_view field, std::size_t line, std::string_view column) {
  const std::optional<E> value = from_token<E>(field);
  if (!value) fail(line, column, "has unknown value '" + std::string(field) + "'");
  return *value;
}

template <TokenEnum E>
E parse_required_enum(std::string_view field, std::size_t line, std::string_view column) {
  const E value = parse_enum<E>(field, line, column);
  if (is_unset(value)) fail(line, column, "is required");
  return value;
}

bool parse_flag(std::string_view field, std::size_t line, std::string_view column) {
  if (field == "0") return false;
  if (field == "1") return true;
  fail(line, column, "must be 0 or 1, got '" + std::string(field) + "'");
}

void require_empty(std::string_view field, std::size_t line, std::string_view column,
                   std::string_view command) {
  if (!field.empty()) fail(line, column, "must be empty for " + std::string(command));
}

// ---- writing ---------------------------------------------------------------------------------

class RowBuilder {
 public:
  explicit RowBuilder(std::string& out) : out_(&out) {}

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

  template <TokenEnum E>
  void token(E value) {
    separator();
    const std::optional<std::string_view> text = to_token(value);
    if (!text) {
      throw std::invalid_argument("enum value " + std::to_string(static_cast<unsigned>(value)) +
                                  " has no text token");
    }
    out_->append(*text);
  }

  void flag(bool value) {
    separator();
    out_->push_back(value ? '1' : '0');
  }

 private:
  void separator() {
    if (!first_) out_->push_back(',');
    first_ = false;
  }
  std::string* out_;
  bool first_ = true;
};

// ---- instrument header -----------------------------------------------------------------------

struct IntegerField {
  std::string_view key;
  std::int64_t InstrumentConfig::* member;  // Price and Qty are int64 aliases
};
constexpr std::array kIntegerFields{
    IntegerField{"min_price", &InstrumentConfig::min_price},
    IntegerField{"max_price", &InstrumentConfig::max_price},
    IntegerField{"max_order_qty", &InstrumentConfig::max_order_qty},
    IntegerField{"tick_value", &InstrumentConfig::tick_value},
    IntegerField{"lot_multiplier", &InstrumentConfig::lot_multiplier},
};

// Applies one "key=value" item of the instrument line.
void apply_instrument_item(InstrumentConfig& inst, std::set<std::string_view, std::less<>>& seen,
                           std::string_view item, std::size_t line) {
  const std::size_t eq = item.find('=');
  if (eq == std::string_view::npos) {
    throw CodecError(line, "instrument field '" + std::string(item) + "' is not key=value");
  }
  const std::string_view key = item.substr(0, eq);
  const std::string_view value = item.substr(eq + 1);
  if (!seen.insert(key).second) {
    throw CodecError(line, "instrument key '" + std::string(key) + "' repeated");
  }
  if (key == "symbol") {
    inst.symbol = std::string(value);
    return;
  }
  for (const auto& [name, member] : kIntegerFields) {
    if (key == name) {
      inst.*member = parse_number<std::int64_t>(value, line, key);
      return;
    }
  }
  throw CodecError(line, "unknown instrument key '" + std::string(key) + "'");
}

InstrumentConfig parse_instrument_line(std::string_view text, std::size_t line) {
  const std::size_t tag_end = text.find(',');
  if (text.substr(0, tag_end) != kInstrumentTag) {
    throw CodecError(line, "expected '" + std::string(kInstrumentTag) + "' header line");
  }
  InstrumentConfig inst;
  std::set<std::string_view, std::less<>> seen;
  for (std::size_t start = tag_end; start != std::string_view::npos;) {
    const std::size_t comma = text.find(',', start + 1);
    const std::size_t length =
        comma == std::string_view::npos ? std::string_view::npos : comma - start - 1;
    apply_instrument_item(inst, seen, text.substr(start + 1, length), line);
    start = comma;
  }
  if (!seen.contains("symbol")) throw CodecError(line, "instrument key 'symbol' missing");
  for (const auto& field : kIntegerFields) {
    if (!seen.contains(field.key)) {
      throw CodecError(line, "instrument key '" + std::string(field.key) + "' missing");
    }
  }
  if (const auto problem = validate(EngineConfig{inst, Capacity{}})) {
    throw CodecError(line, "invalid instrument: " + *problem);
  }
  return inst;
}

std::uint32_t parse_version_line(std::string_view text, std::string_view magic,
                                 std::uint32_t supported, std::size_t line) {
  const std::size_t comma = text.find(',');
  if (comma == std::string_view::npos || text.substr(0, comma) != magic) {
    throw CodecError(line, "expected '" + std::string(magic) + ",v<version>' as the first line");
  }
  const std::string_view version = text.substr(comma + 1);
  if (version.size() < 2 || version.front() != 'v') {
    throw CodecError(line, "malformed version '" + std::string(version) + "'");
  }
  const auto number = parse_number<std::uint32_t>(version.substr(1), line, "version");
  if (number != supported) {
    throw CodecError(line, "unsupported format version " + std::to_string(number) +
                               " (this build reads v" + std::to_string(supported) + ")");
  }
  return number;
}

void expect_columns(std::string_view text, std::string_view expected, std::size_t line) {
  if (text != expected) {
    throw CodecError(line, "column header must be exactly: " + std::string(expected));
  }
}

}  // namespace

CodecError::CodecError(std::size_t line, const std::string& message)
    : std::runtime_error(line == 0 ? message : "line " + std::to_string(line) + ": " + message),
      line_(line) {}

// ---- commands --------------------------------------------------------------------------------

namespace {
// Column positions in a command row (kCommandColumns).
namespace column {
constexpr std::size_t kSeq = 0;
constexpr std::size_t kTime = 1;
constexpr std::size_t kCmd = 2;
constexpr std::size_t kParticipant = 3;
constexpr std::size_t kClId = 4;
constexpr std::size_t kOrigClId = 5;
constexpr std::size_t kSide = 6;
constexpr std::size_t kType = 7;
constexpr std::size_t kTif = 8;
constexpr std::size_t kPostOnly = 9;
constexpr std::size_t kPrice = 10;
constexpr std::size_t kQty = 11;
constexpr std::array<std::string_view, 12> kNames{"seq",   "time_ns",    "cmd",   "participant",
                                                  "cl_id", "orig_cl_id", "side",  "type",
                                                  "tif",   "post_only",  "price", "qty"};
}  // namespace column
}  // namespace

Envelope parse_command_row(std::string_view row, std::size_t line) {
  using namespace column;
  const auto f = split_fields<12>(row, line);

  Envelope envelope;
  envelope.seq = parse_number<Seq>(f[kSeq], line, "seq");
  envelope.exchange_time = parse_number<TimeNs>(f[kTime], line, "time_ns");
  const auto kind = parse_required_enum<CommandKind>(f[kCmd], line, "cmd");
  const auto participant = parse_number<ParticipantId>(f[kParticipant], line, "participant");
  const auto cl_id = parse_number<ClientOrderId>(f[kClId], line, "cl_id");
  const std::string_view cmd = f[kCmd];

  switch (kind) {
    case CommandKind::New: {
      require_empty(f[kOrigClId], line, "orig_cl_id", cmd);
      NewOrder c;
      c.participant = participant;
      c.cl_id = cl_id;
      c.side = parse_enum<Side>(f[kSide], line, "side");  // empty -> unset -> engine rejects
      c.type = parse_enum<OrderType>(f[kType], line, "type");
      c.tif = parse_enum<Tif>(f[kTif], line, "tif");
      c.post_only = parse_flag(f[kPostOnly], line, "post_only");
      c.price = parse_number<Price>(f[kPrice], line, "price");
      c.qty = parse_number<Qty>(f[kQty], line, "qty");
      envelope.command = c;
      break;
    }
    case CommandKind::Cancel: {
      for (const std::size_t col : {kOrigClId, kSide, kType, kTif, kPostOnly, kPrice, kQty}) {
        require_empty(f[col], line, kNames[col], cmd);
      }
      envelope.command = Cancel{participant, cl_id};
      break;
    }
    case CommandKind::Reduce: {
      for (const std::size_t col : {kOrigClId, kSide, kType, kTif, kPostOnly, kPrice}) {
        require_empty(f[col], line, kNames[col], cmd);
      }
      envelope.command = Reduce{participant, cl_id, parse_number<Qty>(f[kQty], line, "qty")};
      break;
    }
    case CommandKind::Replace: {
      require_empty(f[kSide], line, "side", cmd);
      require_empty(f[kType], line, "type", cmd);
      require_empty(f[kTif], line, "tif", cmd);
      Replace c;
      c.participant = participant;
      c.orig_cl_id = parse_number<ClientOrderId>(f[kOrigClId], line, "orig_cl_id");
      c.new_cl_id = cl_id;
      c.post_only = parse_flag(f[kPostOnly], line, "post_only");
      c.price = parse_number<Price>(f[kPrice], line, "price");
      c.qty = parse_number<Qty>(f[kQty], line, "qty");
      envelope.command = c;
      break;
    }
  }
  return envelope;
}

std::string format_command_row(const Envelope& envelope) {
  std::string out;
  out.reserve(96);
  RowBuilder row(out);
  row.number(envelope.seq);
  row.number(envelope.exchange_time);
  row.token(kind_of(envelope.command));
  std::visit(Overloaded{
                 [&row](const NewOrder& c) {
                   row.number(c.participant);
                   row.number(c.cl_id);
                   row.empty();  // orig_cl_id
                   row.token(c.side);
                   row.token(c.type);
                   row.token(c.tif);
                   row.flag(c.post_only);
                   row.number(c.price);
                   row.number(c.qty);
                 },
                 [&row](const Cancel& c) {
                   row.number(c.participant);
                   row.number(c.cl_id);
                   for (int i = 0; i < 7; ++i) row.empty();
                 },
                 [&row](const Reduce& c) {
                   row.number(c.participant);
                   row.number(c.cl_id);
                   for (int i = 0; i < 6; ++i) row.empty();
                   row.number(c.new_leaves);
                 },
                 [&row](const Replace& c) {
                   row.number(c.participant);
                   row.number(c.new_cl_id);
                   row.number(c.orig_cl_id);
                   row.empty();  // side
                   row.empty();  // type
                   row.empty();  // tif
                   row.flag(c.post_only);
                   row.number(c.price);
                   row.number(c.qty);
                 },
             },
             envelope.command);
  return out;
}

void write_command_header(std::ostream& out, const CommandFileHeader& header) {
  out << kCommandMagic << ",v" << header.version << '\n';
  const InstrumentConfig& inst = header.instrument;
  out << kInstrumentTag << ",symbol=" << inst.symbol << ",min_price=" << inst.min_price
      << ",max_price=" << inst.max_price << ",max_order_qty=" << inst.max_order_qty
      << ",tick_value=" << inst.tick_value << ",lot_multiplier=" << inst.lot_multiplier << '\n';
  out << kCommandColumns << '\n';
}

void write_command(std::ostream& out, const Envelope& envelope) {
  out << format_command_row(envelope) << '\n';
}

CommandReader::CommandReader(std::istream& in) : in_(&in) {
  if (!read_line(*in_, buffer_, line_)) throw CodecError(1, "empty file: missing header");
  header_.version = parse_version_line(buffer_, kCommandMagic, kCommandFormatVersion, line_);
  if (!read_line(*in_, buffer_, line_)) throw CodecError(2, "missing instrument header line");
  header_.instrument = parse_instrument_line(buffer_, line_);
  if (!read_line(*in_, buffer_, line_)) throw CodecError(3, "missing column header line");
  expect_columns(buffer_, kCommandColumns, line_);
}

std::optional<Envelope> CommandReader::next() {
  if (!read_line(*in_, buffer_, line_)) return std::nullopt;
  return parse_command_row(buffer_, line_);
}

std::vector<Envelope> read_all_commands(std::istream& in, CommandFileHeader* header) {
  CommandReader reader(in);
  if (header != nullptr) *header = reader.header();
  std::vector<Envelope> envelopes;
  while (auto envelope = reader.next()) envelopes.push_back(*envelope);
  return envelopes;
}

// ---- events ----------------------------------------------------------------------------------

Event parse_event_row(std::string_view row, std::size_t line) {
  const auto f = split_fields<17>(row, line);
  Event e;
  e.event_seq = parse_number<EventSeq>(f[0], line, "event_seq");
  e.cmd_seq = parse_number<Seq>(f[1], line, "cmd_seq");
  e.type = parse_required_enum<EventType>(f[2], line, "type");
  e.cmd = parse_required_enum<CommandKind>(f[3], line, "cmd");
  e.participant = parse_number<ParticipantId>(f[4], line, "participant");
  e.cl_id = parse_number<ClientOrderId>(f[5], line, "cl_id");
  e.order_id = parse_number<OrderId>(f[6], line, "order_id");
  e.side = parse_enum<Side>(f[7], line, "side");
  e.price = parse_number<Price>(f[8], line, "price");
  e.qty = parse_number<Qty>(f[9], line, "qty");
  e.leaves = parse_number<Qty>(f[10], line, "leaves");
  e.other_participant = parse_number<ParticipantId>(f[11], line, "other_participant");
  e.other_cl_id = parse_number<ClientOrderId>(f[12], line, "other_cl_id");
  e.other_order_id = parse_number<OrderId>(f[13], line, "other_order_id");
  e.other_leaves = parse_number<Qty>(f[14], line, "other_leaves");
  e.reason = parse_enum<Reason>(f[15], line, "reason");
  e.reject = parse_enum<RejectCode>(f[16], line, "reject");
  return e;
}

std::string format_event_row(const Event& e) {
  std::string out;
  out.reserve(128);
  RowBuilder row(out);
  row.number(e.event_seq);
  row.number(e.cmd_seq);
  row.token(e.type);
  row.token(e.cmd);
  row.number(e.participant);
  row.number(e.cl_id);
  row.number(e.order_id);
  row.token(e.side);
  row.number(e.price);
  row.number(e.qty);
  row.number(e.leaves);
  row.number(e.other_participant);
  row.number(e.other_cl_id);
  row.number(e.other_order_id);
  row.number(e.other_leaves);
  row.token(e.reason);
  row.token(e.reject);
  return out;
}

void write_event_header(std::ostream& out) {
  out << kEventMagic << ",v" << kEventFormatVersion << '\n' << kEventColumns << '\n';
}

void write_event(std::ostream& out, const Event& event) { out << format_event_row(event) << '\n'; }

EventReader::EventReader(std::istream& in) : in_(&in) {
  if (!read_line(*in_, buffer_, line_)) throw CodecError(1, "empty file: missing header");
  (void)parse_version_line(buffer_, kEventMagic, kEventFormatVersion, line_);
  if (!read_line(*in_, buffer_, line_)) throw CodecError(2, "missing column header line");
  expect_columns(buffer_, kEventColumns, line_);
}

std::optional<Event> EventReader::next() {
  if (!read_line(*in_, buffer_, line_)) return std::nullopt;
  return parse_event_row(buffer_, line_);
}

std::vector<Event> read_all_events(std::istream& in) {
  EventReader reader(in);
  std::vector<Event> events;
  while (auto event = reader.next()) events.push_back(*event);
  return events;
}

// ---- GoogleTest printers ---------------------------------------------------------------------

void PrintTo(const Envelope& envelope, std::ostream* os) {
  try {
    *os << format_command_row(envelope);
  } catch (const std::invalid_argument&) {
    *os << "<envelope seq=" << envelope.seq << " with an out-of-range enum>";
  }
}

void PrintTo(const Event& event, std::ostream* os) {
  try {
    *os << format_event_row(event);
  } catch (const std::invalid_argument&) {
    *os << "<event seq=" << event.event_seq << " with an out-of-range enum>";
  }
}

}  // namespace lob
