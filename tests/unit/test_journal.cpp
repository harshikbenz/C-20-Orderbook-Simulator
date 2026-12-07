// The command journal (lob/journal.hpp): round trip, checksum chain, and every way a crash or a
// damaged disk can leave the file. Truncation and corruption are tried at every byte offset.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "lob/codec.hpp"
#include "lob/commands.hpp"
#include "lob/journal.hpp"

namespace lob {
namespace {

std::vector<Envelope> golden_commands(CommandFileHeader* header = nullptr) {
  std::ifstream in(std::string(LOB_FIXTURES_DIR) + "/golden.csv", std::ios::binary);
  return read_all_commands(in, header);
}

JournalHeader golden_header() {
  CommandFileHeader file;
  (void)golden_commands(&file);
  return JournalHeader{.config = EngineConfig{file.instrument, Capacity{}},
                       .seed = 42,
                       .generator_hash = 0x0123456789abcdefULL};
}

std::string write_journal(const std::vector<Envelope>& envelopes,
                          const JournalHeader& header = golden_header()) {
  std::ostringstream out;
  JournalWriter writer(out, header);
  for (const Envelope& e : envelopes) EXPECT_TRUE(writer.append(e));
  return out.str();
}

struct ReadResult {
  std::vector<Envelope> envelopes;
  std::optional<DiscardedTail> discarded;
  std::uint64_t valid_bytes = 0;
  std::optional<CodecError> error;
};

ReadResult read_journal(const std::string& text, TornTail policy) {
  ReadResult r;
  std::istringstream in(text);
  try {
    JournalReader reader(in, policy);
    while (auto e = reader.next()) r.envelopes.push_back(*e);
    r.discarded = reader.discarded();
    r.valid_bytes = reader.valid_bytes();
  } catch (const CodecError& error) {
    r.error = error;
  }
  return r;
}

// Byte offsets where each record line starts, plus the end of the file.
std::vector<std::size_t> record_starts(const std::string& journal) {
  std::vector<std::size_t> starts;
  std::size_t pos = 0;
  for (int header_line = 0; header_line < 5; ++header_line) pos = journal.find('\n', pos) + 1;
  while (pos < journal.size()) {
    starts.push_back(pos);
    pos = journal.find('\n', pos) + 1;
  }
  starts.push_back(journal.size());
  return starts;
}

TEST(Journal, RoundTripsCommandsAndHeader) {
  const auto commands = golden_commands();
  const std::string text = write_journal(commands);
  std::istringstream in(text);
  JournalReader reader(in);
  EXPECT_EQ(reader.header(), golden_header());
  std::vector<Envelope> read;
  while (auto e = reader.next()) read.push_back(*e);
  EXPECT_EQ(read, commands);
  EXPECT_EQ(reader.records(), 7U);
  EXPECT_EQ(reader.first_seq(), 1U);
  EXPECT_EQ(reader.last_seq(), 7U);
  EXPECT_EQ(reader.valid_bytes(), text.size());
  EXPECT_FALSE(reader.discarded());
}

TEST(Journal, RecordsAreTheCommandRowPlusAChainedChecksum) {
  const auto commands = golden_commands();
  const std::string text = write_journal(commands);
  EXPECT_EQ(text.substr(0, text.find('\n')), "#lob-journal,v1");
  EXPECT_NE(text.find("\n#capacity,max_live_orders=100000,max_price_levels=10000,"
                      "max_participants=1024\n#origin,seed=42,generator_hash=0x0123456789abcdef\n"),
            std::string::npos);
  // Each record is exactly the command file's row, then the checksum.
  const auto starts = record_starts(text);
  for (std::size_t i = 0; i < commands.size(); ++i) {
    const std::string line = text.substr(starts[i], starts[i + 1] - starts[i] - 1);
    EXPECT_EQ(line.substr(0, line.rfind(',')), format_command_row(commands[i]));
    EXPECT_EQ(line.size() - line.rfind(','), 19U) << "',0x' + 16 hex digits";
  }
  // The chain binds records to the header: the same commands under another header give
  // different checksums for every record.
  JournalHeader other = golden_header();
  other.seed = 43;
  const std::string text2 = write_journal(commands, other);
  const auto starts2 = record_starts(text2);
  for (std::size_t i = 0; i < commands.size(); ++i) {
    EXPECT_NE(text.substr(starts[i + 1] - 17, 16), text2.substr(starts2[i + 1] - 17, 16));
  }
}

TEST(Journal, ASegmentMayStartAfterSeqOne) {
  auto commands = golden_commands();
  commands.erase(commands.begin(), commands.begin() + 4);  // seq 5, 6, 7
  const ReadResult r = read_journal(write_journal(commands), TornTail::Reject);
  ASSERT_FALSE(r.error) << r.error->what();
  EXPECT_EQ(r.envelopes, commands);
}

TEST(Journal, SequenceGapsAreErrorsUnderEveryPolicy) {
  auto commands = golden_commands();
  commands.erase(commands.begin() + 2);  // 1, 2, 4, ...
  const std::string text = write_journal(commands);
  for (const TornTail policy : {TornTail::Reject, TornTail::Discard}) {
    const ReadResult r = read_journal(text, policy);
    ASSERT_TRUE(r.error);
    EXPECT_EQ(r.error->line(), 8U);
    EXPECT_EQ(r.error->offset(), record_starts(text)[2]);
    EXPECT_NE(std::string(r.error->what()).find("sequence gap: record seq 4 does not follow seq 2"),
              std::string::npos)
        << r.error->what();
  }
  // Even when the out-of-sequence record is the last one: it is not damage, so never discarded.
  commands = golden_commands();
  commands.back().seq = 9;
  EXPECT_TRUE(read_journal(write_journal(commands), TornTail::Discard).error);

  commands = golden_commands();
  commands.resize(1);
  commands[0].seq = 0;
  const ReadResult zero = read_journal(write_journal(commands), TornTail::Discard);
  ASSERT_TRUE(zero.error);
  EXPECT_NE(std::string(zero.error->what()).find("seq 0"), std::string::npos);
}

// A crash during an append leaves a prefix of the file. Strict reading reports exactly where;
// recovery keeps every complete record and reports the partial one.
TEST(Journal, TruncationAtEveryByteOffset) {
  const auto commands = golden_commands();
  const std::string full = write_journal(commands);
  const auto starts = record_starts(full);
  for (std::size_t cut = 0; cut < full.size(); ++cut) {
    SCOPED_TRACE("cut at byte " + std::to_string(cut));
    const std::string text = full.substr(0, cut);
    const ReadResult strict = read_journal(text, TornTail::Reject);
    const ReadResult lenient = read_journal(text, TornTail::Discard);
    if (cut < starts.front()) {  // inside the header: nothing to recover
      EXPECT_TRUE(strict.error);
      EXPECT_TRUE(lenient.error);
      continue;
    }
    std::size_t complete = 0;  // records that end at or before the cut
    while (complete + 1 < starts.size() && starts[complete + 1] <= cut) ++complete;
    const bool at_boundary = starts[complete] == cut;
    const std::vector<Envelope> kept(commands.begin(),
                                     commands.begin() + static_cast<std::ptrdiff_t>(complete));

    if (at_boundary) {
      EXPECT_FALSE(strict.error);
      EXPECT_EQ(strict.envelopes, kept);
    } else {
      ASSERT_TRUE(strict.error);
      EXPECT_EQ(strict.error->offset(), starts[complete]);
      EXPECT_EQ(strict.error->line(), 6 + complete);
    }
    ASSERT_FALSE(lenient.error) << lenient.error->what();
    EXPECT_EQ(lenient.envelopes, kept);
    EXPECT_EQ(lenient.valid_bytes, starts[complete]);
    if (at_boundary) {
      EXPECT_FALSE(lenient.discarded);
    } else {
      ASSERT_TRUE(lenient.discarded);
      EXPECT_EQ(lenient.discarded->offset, starts[complete]);
      EXPECT_EQ(lenient.discarded->bytes, cut - starts[complete]);
      EXPECT_EQ(lenient.discarded->line, 6 + complete);
    }
  }
}

// Any single damaged byte in a record is caught, in the record that holds it. Recovery may drop
// a damaged record only when it could be a torn append: the last line, holding at most one
// record. Damage further back, or a damaged newline that merges the last two records, is never
// silently dropped.
TEST(Journal, CorruptionOfEveryRecordByte) {
  const auto commands = golden_commands();
  const std::string full = write_journal(commands);
  const auto starts = record_starts(full);
  for (std::size_t pos = starts.front(); pos < full.size(); ++pos) {
    for (const char replacement : {'7', 'x', ',', '\n', '\0'}) {
      if (full[pos] == replacement) continue;
      std::string text = full;
      text[pos] = replacement;
      SCOPED_TRACE("byte " + std::to_string(pos) + " -> code " +
                   std::to_string(static_cast<int>(replacement)));
      std::size_t record = 0;
      while (starts[record + 1] <= pos) ++record;
      const std::string damaged = text.substr(starts[record]);
      const std::string first_line = damaged.substr(0, damaged.find('\n'));
      const bool torn_shape = record + 1 == commands.size() &&
                              std::ranges::count(damaged, '\n') <= 1 &&
                              std::ranges::count(first_line, ',') <= 12;

      const ReadResult strict = read_journal(text, TornTail::Reject);
      ASSERT_TRUE(strict.error);
      EXPECT_EQ(strict.error->offset(), starts[record]);

      const ReadResult lenient = read_journal(text, TornTail::Discard);
      if (torn_shape) {
        ASSERT_FALSE(lenient.error) << lenient.error->what();
        EXPECT_EQ(lenient.envelopes.size(), commands.size() - 1);
        ASSERT_TRUE(lenient.discarded);
        EXPECT_EQ(lenient.discarded->offset, starts[record]);
      } else {
        ASSERT_TRUE(lenient.error);
        EXPECT_EQ(lenient.error->offset(), starts[record]);
        EXPECT_NE(std::string(lenient.error->what()).find("not a torn final record"),
                  std::string::npos)
            << lenient.error->what();
      }
    }
  }
}

TEST(Journal, AGarbageTailIsReadInBoundedChunksAndDiscarded) {
  const std::string full = write_journal(golden_commands());
  // A crash on some file systems leaves zero-filled blocks after the last good write.
  const std::string zeros(100'000, '\0');
  for (const std::string& tail : {zeros, zeros + "\n", std::string(5000, 'x') + "\n"}) {
    const ReadResult lenient = read_journal(full + tail, TornTail::Discard);
    ASSERT_FALSE(lenient.error) << lenient.error->what();
    EXPECT_EQ(lenient.envelopes.size(), 7U);
    ASSERT_TRUE(lenient.discarded);
    EXPECT_EQ(lenient.discarded->offset, full.size());
    EXPECT_EQ(lenient.discarded->bytes, tail.size());
    EXPECT_TRUE(read_journal(full + tail, TornTail::Reject).error);
  }
}

TEST(Journal, RejectsBadHeaders) {
  const std::string full = write_journal(golden_commands());
  const auto replace_line = [&full](std::size_t line, const std::string& with) {
    std::size_t begin = 0;
    for (std::size_t i = 1; i < line; ++i) begin = full.find('\n', begin) + 1;
    const std::size_t end = full.find('\n', begin);
    return full.substr(0, begin) + with + full.substr(end);
  };
  const struct {
    std::string text;
    std::size_t line;
    std::string message;
  } cases[] = {
      {"", 1, "empty file"},
      {replace_line(1, "#lob-journal,v2"), 1, "unsupported format version 2"},
      {replace_line(1, "#lob-commands,v1"), 1, "expected '#lob-journal,v<version>'"},
      {replace_line(3, "#capacity,max_live_orders=0,max_price_levels=1,max_participants=1"), 3,
       "invalid capacity: max_live_orders must be >= 1"},
      {replace_line(3, "#capacity,max_live_orders=99999999,max_price_levels=1,max_participants=1"),
       3, "max_live_orders must be <= 16777216"},
      {replace_line(4, "#origin,seed=1"), 4, "origin key 'generator_hash' missing"},
      {replace_line(4, "#origin,seed=1,generator_hash=0xABCDEF0123456789"), 4,
       "not a lowercase hex digit"},
      {replace_line(5, "seq,time_ns"), 5, "column header must be exactly"},
      {full.substr(0, full.find("#origin")), 4, "missing origin header line"},
  };
  for (const auto& c : cases) {
    const ReadResult r = read_journal(c.text, TornTail::Discard);
    ASSERT_TRUE(r.error) << c.message;
    EXPECT_EQ(r.error->line(), c.line) << r.error->what();
    EXPECT_NE(std::string(r.error->what()).find(c.message), std::string::npos) << r.error->what();
  }
}

TEST(Journal, WriterRefusesWhatItCannotRecord) {
  std::ostringstream out;
  JournalHeader header = golden_header();
  header.config.capacity.max_participants = 0;
  EXPECT_THROW((void)JournalWriter(out, header), std::invalid_argument);
  header = golden_header();
  header.version = 2;
  EXPECT_THROW((void)JournalWriter(out, header), std::invalid_argument);

  JournalWriter writer(out, golden_header());
  NewOrder bad;
  bad.side = static_cast<Side>(9);  // no text token
  EXPECT_THROW((void)writer.append(Envelope{1, 0, bad}), std::invalid_argument);

  std::ostringstream failing;
  JournalWriter broken(failing, golden_header());
  failing.setstate(std::ios::badbit);
  EXPECT_FALSE(broken.append(golden_commands().front()));
}

}  // namespace
}  // namespace lob
