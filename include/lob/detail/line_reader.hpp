#pragma once

// Bounded line reading for the strict text formats (lob/codec.hpp, lob/journal.hpp,
// lob/snapshot_io.hpp). Not part of the public API; it is in a header only because the readers
// hold one by value.

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <string>
#include <string_view>

namespace lob::text {

inline constexpr std::size_t kMaxLineLength = 4096;
inline constexpr std::uint64_t kUnknownOffset = ~std::uint64_t{0};

// Where a line starts: its 1-based number and the byte offset of its first character.
struct Position {
  std::size_t line = 0;
  std::uint64_t offset = kUnknownOffset;
};

enum class LineStatus : std::uint8_t {
  Line,          // a complete line; text() holds it without '\n' (and without a final '\r')
  End,           // clean end of input: the previous line ended with '\n'
  Unterminated,  // the input ended inside a line, as a truncated write leaves it
  TooLong,       // the line exceeds kMaxLineLength; reading stopped at the limit
};

// Reads '\n'-terminated lines while never holding more than kMaxLineLength + 2 bytes, so a hostile
// file (say, a gigabyte without a newline) cannot make a parser allocate without bound.
class LineReader {
 public:
  explicit LineReader(std::istream& in);

  // Reads the next line and reports what it found. Never throws.
  [[nodiscard]] LineStatus read();
  // read() for strict readers: Unterminated and TooLong throw CodecError. False at a clean end.
  [[nodiscard]] bool next();
  // After TooLong: consumes the rest of that line. Returns true if it ended with '\n'.
  bool skip_rest_of_line();
  // True when no input is left.
  [[nodiscard]] bool at_end() const;

  [[nodiscard]] std::string_view text() const noexcept { return buffer_; }
  [[nodiscard]] Position position() const noexcept { return {line_, start_}; }
  // Bytes consumed so far: the offset just past the current line.
  [[nodiscard]] std::uint64_t consumed() const noexcept { return offset_; }

 private:
  std::streambuf* buf_;
  std::string buffer_;
  std::size_t line_ = 0;      // number of the current line
  std::uint64_t start_ = 0;   // offset of the current line
  std::uint64_t offset_ = 0;  // bytes consumed
  bool mid_line_ = false;     // TooLong stopped before the line's '\n'
};

}  // namespace lob::text
