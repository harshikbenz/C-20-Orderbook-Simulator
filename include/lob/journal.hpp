#pragma once

// The command journal (docs/semantics.md section 14): the command file format plus the full
// configuration and a checksum on every record, written before each command is applied.
//
//   #lob-journal,v1
//   #instrument,symbol=GOLDEN,min_price=1,...
//   #capacity,max_live_orders=100000,max_price_levels=10000,max_participants=1024
//   #origin,seed=0,generator_hash=0x0000000000000000
//   seq,time_ns,cmd,participant,cl_id,orig_cl_id,side,type,tif,post_only,price,qty,checksum
//   1,1000,NEW,1,1,,S,LMT,GTC,0,101,5,0x....
//
// Checksums form a chain: record i's checksum is FNV-1a-64 over (checksum of record i-1, as a
// little-endian u64) followed by the record's text before ",checksum"; record 0 is the header,
// hashed as its five lines each followed by '\n'. A damaged byte breaks exactly one record's
// checksum, and a record moved from another journal, or a different header, breaks the chain.
// FNV-1a detects accidents, not tampering.
//
// Records must have contiguous sequence numbers. The first may be any seq >= 1, so a journal can
// be one segment that starts after a snapshot.

#include <cstdint>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>

#include "lob/commands.hpp"
#include "lob/config.hpp"
#include "lob/detail/line_reader.hpp"
#include "lob/types.hpp"

namespace lob {

inline constexpr std::uint32_t kJournalFormatVersion = 1;
inline constexpr std::string_view kJournalMagic = "#lob-journal";
inline constexpr std::string_view kJournalColumns =
    "seq,time_ns,cmd,participant,cl_id,orig_cl_id,side,type,tif,post_only,price,qty,checksum";

struct JournalHeader {
  std::uint32_t version{kJournalFormatVersion};
  EngineConfig config;
  std::uint64_t seed{};            // workload generator seed; 0 when the commands came from a file
  std::uint64_t generator_hash{};  // hash of the generator's configuration; 0 when there was none
  friend bool operator==(const JournalHeader&, const JournalHeader&) = default;
};

class JournalWriter {
 public:
  // Writes and flushes the header. Throws std::invalid_argument for an invalid configuration.
  JournalWriter(std::ostream& out, const JournalHeader& header);

  // Appends one record and flushes it, so a crash can lose at most the record being written.
  // Returns false if the stream has failed. Throws std::invalid_argument for an enum value the
  // text format cannot hold (no command file or generator produces one).
  bool append(const Envelope& envelope);

 private:
  std::ostream* out_;
  std::uint64_t chain_ = 0;  // checksum of the last record written (the header's before the first)
};

// What a reader does with a defective final record.
enum class TornTail : std::uint8_t {
  Reject = 1,   // strict: every defect is an error
  Discard = 2,  // recovery: a damaged *last* line with at most one record's columns is what an
                // interrupted append leaves; drop it and report it. Damage anywhere else is
                // still an error, because dropping it would lose completely written records.
};

struct DiscardedTail {
  std::size_t line = 0;      // line number of the discarded record
  std::uint64_t offset = 0;  // its byte offset = the length of the valid journal
  std::uint64_t bytes = 0;   // its length, through the end of the file
  std::string reason;        // why it is not a valid record
  friend bool operator==(const DiscardedTail&, const DiscardedTail&) = default;
};

class JournalReader {
 public:
  // Reads and validates the header. Throws CodecError.
  explicit JournalReader(std::istream& in, TornTail torn_tail = TornTail::Reject);

  [[nodiscard]] const JournalHeader& header() const noexcept { return header_; }

  // The next record's command, or nullopt at the end. Throws CodecError, naming the line and byte
  // offset, for a malformed record, a checksum mismatch, a sequence gap, or (under
  // TornTail::Reject) a truncated last record.
  [[nodiscard]] std::optional<Envelope> next();

  // Set when next() has dropped a torn final record (TornTail::Discard only).
  [[nodiscard]] const std::optional<DiscardedTail>& discarded() const noexcept {
    return discarded_;
  }
  // Bytes from the start of the file through the last valid record: where a writer resuming
  // this journal would truncate it before appending.
  [[nodiscard]] std::uint64_t valid_bytes() const noexcept { return valid_bytes_; }
  [[nodiscard]] std::uint64_t records() const noexcept { return records_; }
  [[nodiscard]] Seq first_seq() const noexcept { return first_seq_; }  // 0 = no record yet
  [[nodiscard]] Seq last_seq() const noexcept { return last_seq_; }    // 0 = no record yet

 private:
  // A record that is not valid; either throws or (torn final record) ends the journal.
  void defect(const text::Position& at, const std::string& reason, bool terminated,
              bool check_columns = true);
  [[nodiscard]] Envelope parse_record(const text::Position& at);

  text::LineReader lines_;
  JournalHeader header_;
  TornTail torn_tail_;
  std::uint64_t chain_ = 0;
  std::uint64_t valid_bytes_ = 0;
  std::uint64_t records_ = 0;
  Seq first_seq_ = 0;
  Seq last_seq_ = 0;
  std::optional<DiscardedTail> discarded_;
  bool done_ = false;
};

}  // namespace lob
