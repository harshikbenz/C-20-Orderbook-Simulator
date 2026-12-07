#include "lob/journal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <istream>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "lob/codec.hpp"
#include "lob/hash.hpp"
#include "text_io.hpp"

namespace lob {
namespace {

using text::LineReader;
using text::LineStatus;
using text::Position;

constexpr std::string_view kOriginTag = "#origin";
constexpr std::ptrdiff_t kRecordColumns = 13;

std::uint64_t record_checksum(std::uint64_t previous, std::string_view row) {
  Fnv1a64 h;
  h.u64(previous);
  h.text(row);
  return h.value();
}

std::string header_text(const JournalHeader& header) {
  return std::string(kJournalMagic) + ",v" + std::to_string(header.version) + '\n' +
         text::format_instrument_line(header.config.instrument) + '\n' +
         text::format_capacity_line(header.config.capacity) + '\n' + std::string(kOriginTag) +
         ",seed=" + std::to_string(header.seed) +
         ",generator_hash=" + text::format_hex64(header.generator_hash) + '\n' +
         std::string(kJournalColumns) + '\n';
}

// Reads the next header line into the chain's starting hash.
void header_line(LineReader& lines, const std::string& problem, Fnv1a64& hash) {
  if (!lines.next()) throw CodecError(lines.position().line + 1, problem, lines.consumed());
  hash.text(lines.text());
  hash.byte('\n');
}

}  // namespace

// ---- writing ---------------------------------------------------------------------------------

JournalWriter::JournalWriter(std::ostream& out, const JournalHeader& header) : out_(&out) {
  if (header.version != kJournalFormatVersion) {
    throw std::invalid_argument("this build writes journal format v" +
                                std::to_string(kJournalFormatVersion));
  }
  if (const auto problem = validate(header.config)) {
    throw std::invalid_argument("invalid journal configuration: " + *problem);
  }
  const std::string text = header_text(header);
  chain_ = fnv1a64(text);
  *out_ << text;
  out_->flush();
}

bool JournalWriter::append(const Envelope& envelope) {
  const std::string row = format_command_row(envelope);
  chain_ = record_checksum(chain_, row);
  *out_ << row << ',' << text::format_hex64(chain_) << '\n';
  out_->flush();
  return static_cast<bool>(*out_);
}

// ---- reading ---------------------------------------------------------------------------------

JournalReader::JournalReader(std::istream& in, TornTail torn_tail)
    : lines_(in), torn_tail_(torn_tail) {
  Fnv1a64 hash;
  header_line(lines_, "empty file: missing header", hash);
  header_.version = text::parse_version_line(lines_.text(), kJournalMagic, kJournalFormatVersion,
                                             lines_.position());
  header_line(lines_, "missing instrument header line", hash);
  header_.config.instrument = text::parse_instrument_line(lines_.text(), lines_.position());
  header_line(lines_, "missing capacity header line", hash);
  header_.config.capacity =
      text::parse_capacity_line(lines_.text(), header_.config.instrument, lines_.position());
  header_line(lines_, "missing origin header line", hash);
  {
    text::TaggedLine origin(lines_.text(), kOriginTag, {"seed", "generator_hash"},
                            lines_.position());
    header_.seed = origin.number<std::uint64_t>("seed");
    header_.generator_hash = origin.hex64("generator_hash");
  }
  header_line(lines_, "missing column header line", hash);
  text::expect_columns(lines_.text(), kJournalColumns, lines_.position());
  chain_ = hash.value();
  // NOLINTNEXTLINE(cppcoreguidelines-prefer-member-initializer): only now is the header read
  valid_bytes_ = lines_.consumed();
}

std::optional<Envelope> JournalReader::next() {
  if (done_) return std::nullopt;
  const LineStatus status = lines_.read();
  const Position at = lines_.position();
  switch (status) {
    case LineStatus::End:
      done_ = true;
      return std::nullopt;
    case LineStatus::Unterminated:
      defect(at, "truncated record: missing newline at end of file", false);
      return std::nullopt;
    case LineStatus::TooLong: {
      const bool terminated = lines_.skip_rest_of_line();
      // Longer than any record: a partial record followed by garbage (zero-filled blocks).
      defect(at, "line longer than " + std::to_string(kMaxLineLength) + " bytes", terminated,
             false);
      return std::nullopt;
    }
    case LineStatus::Line:
      break;
  }

  Envelope envelope;
  try {
    envelope = parse_record(at);
  } catch (const CodecError& error) {
    defect(at, error.reason(), true);
    return std::nullopt;
  }
  // A record with a valid checksum but the wrong sequence is not damage; it is always an error.
  if (records_ == 0 && envelope.seq == 0) {
    done_ = true;
    throw CodecError(at.line, "first record has seq 0 (sequences start at 1)", at.offset);
  }
  if (records_ > 0 && envelope.seq != last_seq_ + 1) {
    done_ = true;
    throw CodecError(at.line,
                     "sequence gap: record seq " + std::to_string(envelope.seq) +
                         " does not follow seq " + std::to_string(last_seq_),
                     at.offset);
  }
  if (records_ == 0) first_seq_ = envelope.seq;
  last_seq_ = envelope.seq;
  ++records_;
  valid_bytes_ = lines_.consumed();
  return envelope;
}

Envelope JournalReader::parse_record(const Position& at) {
  const std::string_view line = lines_.text();
  const std::size_t comma = line.rfind(',');
  if (comma == std::string_view::npos) text::fail(at, "expected 13 columns, found 1");
  const std::string_view row = line.substr(0, comma);
  const std::uint64_t stated = text::parse_hex64(line.substr(comma + 1), at, "checksum");
  const std::uint64_t computed = record_checksum(chain_, row);
  if (stated != computed) {
    text::fail(at, "checksum mismatch: the record says " + text::format_hex64(stated) +
                       ", its contents and the previous record give " +
                       text::format_hex64(computed));
  }
  Envelope envelope = text::parse_command_at(row, at);
  chain_ = computed;
  return envelope;
}

void JournalReader::defect(const Position& at, const std::string& reason, bool terminated,
                           bool check_columns) {
  done_ = true;
  // An interrupted append damages only the record being written, so it leaves at most one bad
  // line, at the end, with at most one record's columns. Anything else is damage to records that
  // were completely written, and dropping them would lose data.
  const char* why = nullptr;
  if (terminated && !lines_.at_end()) {
    why = "more records follow";
  } else if (check_columns && std::ranges::count(lines_.text(), ',') >= kRecordColumns) {
    why = "the line has more columns than one record";
  }
  if (torn_tail_ == TornTail::Discard && why == nullptr) {
    discarded_ = DiscardedTail{at.line, at.offset, lines_.consumed() - at.offset, reason};
    return;
  }
  std::string message = reason;
  if (torn_tail_ == TornTail::Discard) {
    message += std::string(" (not a torn final record: ") + why + ")";
  }
  throw CodecError(at.line, message, at.offset);
}

}  // namespace lob
