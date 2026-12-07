#pragma once

// Replays a command file through an engine. This is everything the lob_replay tool does except
// argument parsing and printing, kept as a library function so tests can call it in-process.
// The replay streams: one command is read, applied, and its events hashed, written and compared
// before the next is read, so memory use does not grow with the file.

#include <cstdint>
#include <iosfwd>
#include <span>
#include <string>
#include <string_view>

#include "lob/config.hpp"

namespace lob {

// Also the process exit codes of lob_replay.
enum class ReplayStatus : std::uint8_t {
  Ok = 0,
  Mismatch = 1,     // the events differ from the expected events file
  UsageError = 2,   // bad arguments or an unknown engine
  InputError = 3,   // unreadable or malformed input, invalid instrument, or a sequence error
  OutputError = 4,  // the events file could not be written
};

struct ReplayOptions {
  std::string engine{"reference"};
  Capacity capacity{};
  std::ostream* events_out = nullptr;       // receives the canonical events file, if set
  std::istream* expected_events = nullptr;  // events file to compare against, if set
};

struct ReplaySummary {
  ReplayStatus status = ReplayStatus::Ok;
  std::string message;  // the first problem found, when status != Ok
  std::uint64_t commands = 0;
  std::uint64_t events = 0;
  std::uint64_t rejects = 0;
  std::uint64_t trades = 0;
  // Hashes of what was processed (docs/semantics.md section 10). After a mismatch the replay
  // continues, so these still describe the whole run; after an input error they cover the
  // commands before it.
  std::uint64_t commands_hash = 0;
  std::uint64_t events_hash = 0;
  std::uint64_t state_hash = 0;
};

[[nodiscard]] std::span<const std::string_view> engine_names() noexcept;

// Never throws for bad input: every problem is reported through the status and message.
[[nodiscard]] ReplaySummary replay(std::istream& commands, const ReplayOptions& options);

}  // namespace lob
