#pragma once

// Versioned CSV formats for command streams and event streams (docs/semantics.md section 4).
//
// Readers are strict: a malformed header or row throws CodecError naming the line, its byte
// offset and the column, and nothing is ever skipped. Lines are bounded while they are read
// (kMaxLineLength), so no input can make a reader allocate without bound. Writers produce the
// canonical form, so read -> write reproduces the input byte for byte.

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "lob/commands.hpp"
#include "lob/config.hpp"
#include "lob/detail/line_reader.hpp"
#include "lob/events.hpp"

namespace lob {

class CodecError : public std::runtime_error {
 public:
  static constexpr std::uint64_t kUnknownOffset = text::kUnknownOffset;

  // what() reads "line 5 (byte 230): <message>", or "line 5: <message>" when the offset is
  // unknown (a single row parsed on its own), or just the message when line is 0.
  CodecError(std::size_t line, const std::string& message, std::uint64_t offset = kUnknownOffset);
  // 1-based line number in the input; 0 when the error is not tied to a line.
  [[nodiscard]] std::size_t line() const noexcept { return line_; }
  // Byte offset of the start of that line, or kUnknownOffset.
  [[nodiscard]] std::uint64_t offset() const noexcept { return offset_; }
  // The message without the position.
  [[nodiscard]] const std::string& reason() const noexcept { return reason_; }

 private:
  std::size_t line_;
  std::uint64_t offset_;
  std::string reason_;
};

inline constexpr std::uint32_t kCommandFormatVersion = 1;
inline constexpr std::uint32_t kEventFormatVersion = 1;
inline constexpr std::size_t kMaxLineLength = text::kMaxLineLength;
inline constexpr std::string_view kCommandMagic = "#lob-commands";
inline constexpr std::string_view kEventMagic = "#lob-events";
inline constexpr std::string_view kInstrumentTag = "#instrument";
inline constexpr std::string_view kCommandColumns =
    "seq,time_ns,cmd,participant,cl_id,orig_cl_id,side,type,tif,post_only,price,qty";
inline constexpr std::string_view kEventColumns =
    "event_seq,cmd_seq,type,cmd,participant,cl_id,order_id,side,price,qty,leaves,"
    "other_participant,other_cl_id,other_order_id,other_leaves,reason,reject";

struct CommandFileHeader {
  std::uint32_t version{kCommandFormatVersion};
  InstrumentConfig instrument;
  friend bool operator==(const CommandFileHeader&, const CommandFileHeader&) = default;
};

class CommandReader {
 public:
  // Reads and validates the three header lines. Throws CodecError.
  explicit CommandReader(std::istream& in);
  [[nodiscard]] const CommandFileHeader& header() const noexcept { return header_; }
  // The next command, or nullopt at end of file. Throws CodecError on a malformed row.
  [[nodiscard]] std::optional<Envelope> next();

 private:
  text::LineReader lines_;
  CommandFileHeader header_;
};

class EventReader {
 public:
  // Reads and validates the two header lines. Throws CodecError.
  explicit EventReader(std::istream& in);
  // The next event, or nullopt at end of file. Throws CodecError on a malformed row.
  [[nodiscard]] std::optional<Event> next();

 private:
  text::LineReader lines_;
};

// Single-row parsers (no header). `line` is only used in error messages.
[[nodiscard]] Envelope parse_command_row(std::string_view row, std::size_t line = 0);
[[nodiscard]] Event parse_event_row(std::string_view row, std::size_t line = 0);

// Canonical row text without the trailing newline. Throws std::invalid_argument for an enum value
// outside its enumerators, which the text format cannot represent (the binary codec can).
[[nodiscard]] std::string format_command_row(const Envelope& envelope);
[[nodiscard]] std::string format_event_row(const Event& event);
// For messages: format_command_row, except that an enum value with no token is shown as "?<value>"
// (which no parser accepts) instead of throwing.
[[nodiscard]] std::string describe_command_row(const Envelope& envelope);
// False exactly when format_command_row would throw.
[[nodiscard]] bool has_text_form(const Envelope& envelope) noexcept;

void write_command_header(std::ostream& out, const CommandFileHeader& header);
void write_command(std::ostream& out, const Envelope& envelope);
void write_event_header(std::ostream& out);
void write_event(std::ostream& out, const Event& event);

[[nodiscard]] std::vector<Envelope> read_all_commands(std::istream& in,
                                                      CommandFileHeader* header = nullptr);
[[nodiscard]] std::vector<Event> read_all_events(std::istream& in);

}  // namespace lob
