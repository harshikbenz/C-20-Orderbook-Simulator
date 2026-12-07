#pragma once

// The library cores of the lob_replay and lob_recover tools: everything except argument parsing
// and printing, kept as functions so tests can call them in-process. Both stream: one command is
// read, journaled, applied, and its events hashed, written and compared before the next is read,
// so memory use does not grow with the input.

#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "lob/config.hpp"
#include "lob/journal.hpp"
#include "lob/types.hpp"

namespace lob {

// Also the process exit codes of lob_replay and lob_recover.
enum class ReplayStatus : std::uint8_t {
  Ok = 0,
  Mismatch = 1,            // the events differ from the expected events file
  UsageError = 2,          // bad arguments or an unknown engine
  InputError = 3,          // unreadable or malformed input, invalid configuration, sequence error
  OutputError = 4,         // an events, journal or snapshot file could not be written
  InvariantViolation = 5,  // check_invariants found a broken book invariant
};

struct ReplayOptions {
  std::string engine{"reference"};
  Capacity capacity{};
  std::ostream* events_out = nullptr;       // receives the canonical events file, if set
  std::istream* expected_events = nullptr;  // events file to compare against, if set
  // Receives a journal of every command, each record written and flushed before it is applied.
  std::ostream* journal_out = nullptr;
  // If set, snapshot-<seq>.csv files are written here (atomically): after every command whose
  // seq is a multiple of snapshot_every (when it is not 0), and after the last command.
  std::optional<std::filesystem::path> snapshot_dir;
  std::uint64_t snapshot_every = 0;
  bool check_invariants = false;  // run the engine's full self-check after every command
};

struct RecoverOptions {
  std::string engine{"reference"};
  // Start from this snapshot file instead of an empty book. Journal records at or before its
  // last_seq are verified but not applied.
  std::istream* snapshot = nullptr;
  // Discard: a torn final record is dropped and reported. Reject: it is an input error.
  TornTail torn_tail = TornTail::Discard;
  std::ostream* events_out = nullptr;
  // The events of the uninterrupted run. Events up to the snapshot's last_event_seq are skipped,
  // and the rest must match what the recovered engine produces.
  std::istream* expected_events = nullptr;
  bool check_invariants = false;
};

struct ReplaySummary {
  ReplayStatus status = ReplayStatus::Ok;
  std::string message;         // the first problem found, when status != Ok
  std::uint64_t commands = 0;  // commands applied
  std::uint64_t events = 0;
  std::uint64_t rejects = 0;
  std::uint64_t trades = 0;
  Seq last_seq = 0;  // the last applied command (for recover(): the snapshot's, if none)
  // Hashes of what was processed (docs/semantics.md section 10). After a mismatch the run
  // continues, so these still describe the whole run; after an input error they cover the
  // commands before it.
  std::uint64_t commands_hash = 0;
  std::uint64_t events_hash = 0;
  std::uint64_t state_hash = 0;
  std::uint64_t snapshots_written = 0;  // replay() only

  // recover() only.
  Seq snapshot_seq = 0;       // the snapshot's last_seq; 0 = started from an empty book
  std::uint64_t skipped = 0;  // journal records at or before the snapshot (verified, not applied)
  std::optional<DiscardedTail> discarded_tail;
};

[[nodiscard]] std::span<const std::string_view> engine_names() noexcept;

// Never throws for bad input: every problem is reported through the status and message.
[[nodiscard]] ReplaySummary replay(std::istream& commands, const ReplayOptions& options);

// Rebuilds the engine from an optional snapshot plus a journal, then continues with the journal
// records after the snapshot. The result's state_hash equals that of the uninterrupted run.
[[nodiscard]] ReplaySummary recover(std::istream& journal, const RecoverOptions& options);

// The file name replay() gives the snapshot taken after command `seq`.
[[nodiscard]] std::string snapshot_file_name(Seq seq);

}  // namespace lob
