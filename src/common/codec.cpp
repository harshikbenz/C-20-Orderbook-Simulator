#include "lob/codec.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <istream>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "lob/detail/overloaded.hpp"
#include "lob/enum_tokens.hpp"
#include "text_io.hpp"

namespace lob {

using detail::Overloaded;
using text::LineReader;
using text::Position;
using text::RowBuilder;

namespace {
std::string locate(std::size_t line, std::uint64_t offset, const std::string& message) {
  if (line == 0) return message;
  std::string where = "line " + std::to_string(line);
  if (offset != CodecError::kUnknownOffset) where += " (byte " + std::to_string(offset) + ")";
  return where + ": " + message;
}
}  // namespace

CodecError::CodecError(std::size_t line, const std::string& message, std::uint64_t offset)
    : std::runtime_error(locate(line, offset, message)),
      line_(line),
      offset_(offset),
      reason_(message) {}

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

namespace {

using text::parse_enum;
using text::parse_flag;
using text::parse_number;
using text::parse_required_enum;
using text::require_empty;

Envelope command_from_row(std::string_view row, const Position& line) {
  using namespace column;
  const auto f = text::split_fields<12>(row, line);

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

Event parse_event_at(std::string_view row, const Position& line) {
  const auto f = text::split_fields<17>(row, line);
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

}  // namespace

Envelope text::parse_command_at(std::string_view row, const Position& at) {
  return command_from_row(row, at);
}

Envelope parse_command_row(std::string_view row, std::size_t line) {
  return command_from_row(row, Position{line, CodecError::kUnknownOffset});
}

Event parse_event_row(std::string_view row, std::size_t line) {
  return parse_event_at(row, Position{line, CodecError::kUnknownOffset});
}

namespace {

std::string command_row(const Envelope& envelope, RowBuilder::Unknown unknown) {
  std::string out;
  out.reserve(96);
  RowBuilder row(out, unknown);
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

}  // namespace

std::string format_command_row(const Envelope& envelope) {
  return command_row(envelope, RowBuilder::Unknown::Throw);
}

std::string describe_command_row(const Envelope& envelope) {
  return command_row(envelope, RowBuilder::Unknown::Show);
}

bool has_text_form(const Envelope& envelope) noexcept {
  const auto* order = std::get_if<NewOrder>(&envelope.command);
  return order == nullptr ||
         (to_token(order->side).has_value() && to_token(order->type).has_value() &&
          to_token(order->tif).has_value());
}

void write_command_header(std::ostream& out, const CommandFileHeader& header) {
  out << kCommandMagic << ",v" << header.version << '\n'
      << text::format_instrument_line(header.instrument) << '\n'
      << kCommandColumns << '\n';
}

void write_command(std::ostream& out, const Envelope& envelope) {
  out << format_command_row(envelope) << '\n';
}

namespace {
// Reads the next header line; `problem` is the error when the file ends first.
void header_line(LineReader& lines, const std::string& problem) {
  if (!lines.next()) throw CodecError(lines.position().line + 1, problem, lines.consumed());
}
}  // namespace

CommandReader::CommandReader(std::istream& in) : lines_(in) {
  header_line(lines_, "empty file: missing header");
  header_.version = text::parse_version_line(lines_.text(), kCommandMagic, kCommandFormatVersion,
                                             lines_.position());
  header_line(lines_, "missing instrument header line");
  header_.instrument = text::parse_instrument_line(lines_.text(), lines_.position());
  header_line(lines_, "missing column header line");
  text::expect_columns(lines_.text(), kCommandColumns, lines_.position());
}

std::optional<Envelope> CommandReader::next() {
  if (!lines_.next()) return std::nullopt;
  return command_from_row(lines_.text(), lines_.position());
}

std::vector<Envelope> read_all_commands(std::istream& in, CommandFileHeader* header) {
  CommandReader reader(in);
  if (header != nullptr) *header = reader.header();
  std::vector<Envelope> envelopes;
  while (auto envelope = reader.next()) envelopes.push_back(*envelope);
  return envelopes;
}

// ---- events ----------------------------------------------------------------------------------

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

EventReader::EventReader(std::istream& in) : lines_(in) {
  header_line(lines_, "empty file: missing header");
  (void)text::parse_version_line(lines_.text(), kEventMagic, kEventFormatVersion,
                                 lines_.position());
  header_line(lines_, "missing column header line");
  text::expect_columns(lines_.text(), kEventColumns, lines_.position());
}

std::optional<Event> EventReader::next() {
  if (!lines_.next()) return std::nullopt;
  return parse_event_at(lines_.text(), lines_.position());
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
