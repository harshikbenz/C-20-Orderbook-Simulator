// lob::replay's journal and snapshot outputs, and lob::recover, the core of lob_recover: a run
// journaled and snapshotted by replay() recovers, from any snapshot, to the same events and hash.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ostream>
#include <sstream>
#include <streambuf>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "lob/canonical.hpp"
#include "lob/codec.hpp"
#include "lob/differential.hpp"
#include "lob/journal.hpp"
#include "lob/pooled_book.hpp"
#include "lob/replay.hpp"
#include "lob/snapshot_io.hpp"
#include "lob/stream_generator.hpp"

namespace lob {
namespace {

const std::filesystem::path kFixtures{LOB_FIXTURES_DIR};
constexpr std::uint64_t kGoldenStateHash = 0x57df9149cfe63eb2ULL;
constexpr std::uint64_t kGoldenEventsHash = 0x604429af083dd9eaULL;

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream text;
  text << in.rdbuf();
  return text.str();
}

// A fresh directory per test, removed afterwards.
class TempDir {
 public:
  explicit TempDir(const std::string& name)
      : path_(std::filesystem::temp_directory_path() / ("lob_test_" + name)) {
    std::filesystem::remove_all(path_);
    std::filesystem::create_directories(path_);
  }
  ~TempDir() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  TempDir(TempDir&&) = delete;
  TempDir& operator=(TempDir&&) = delete;
  [[nodiscard]] const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

// Replays the golden trace with a journal and a snapshot after every command.
std::string journaled_golden(const std::filesystem::path& snapshot_dir) {
  std::ifstream commands(kFixtures / "golden.csv", std::ios::binary);
  std::ostringstream journal;
  ReplayOptions options;
  options.journal_out = &journal;
  options.snapshot_dir = snapshot_dir;
  options.snapshot_every = 1;
  options.check_invariants = true;
  const ReplaySummary s = replay(commands, options);
  EXPECT_EQ(s.status, ReplayStatus::Ok) << s.message;
  EXPECT_EQ(s.snapshots_written, 7U);
  EXPECT_EQ(s.state_hash, kGoldenStateHash);
  return journal.str();
}

struct Recovered {
  ReplaySummary summary;
  std::string events;
};

Recovered run_recover(const std::string& journal, const std::filesystem::path* snapshot,
                      TornTail tail = TornTail::Discard, bool expect_golden = true) {
  std::istringstream journal_in(journal);
  std::ifstream snapshot_in;
  std::ifstream expected(kFixtures / "expected_events.csv", std::ios::binary);
  std::ostringstream events;
  RecoverOptions options;
  if (snapshot != nullptr) {
    snapshot_in.open(*snapshot, std::ios::binary);
    options.snapshot = &snapshot_in;
  }
  options.torn_tail = tail;
  options.events_out = &events;
  if (expect_golden) options.expected_events = &expected;
  options.check_invariants = true;
  return {recover(journal_in, options), events.str()};
}

TEST(Recover, FromTheJournalAloneMatchesTheOriginalRun) {
  const TempDir dir("recover_alone");
  const Recovered r = run_recover(journaled_golden(dir.path()), nullptr);
  EXPECT_EQ(r.summary.status, ReplayStatus::Ok) << r.summary.message;
  EXPECT_EQ(r.summary.commands, 7U);
  EXPECT_EQ(r.summary.snapshot_seq, 0U);
  EXPECT_EQ(r.summary.events_hash, kGoldenEventsHash);
  EXPECT_EQ(r.summary.state_hash, kGoldenStateHash);
  EXPECT_EQ(r.events, read_file(kFixtures / "expected_events.csv"));
}

// Gate A6 end to end, through files: every snapshot plus the rest of the journal.
TEST(Recover, FromEverySnapshotReproducesTheRestOfTheRun) {
  const TempDir dir("recover_every");
  const std::string journal = journaled_golden(dir.path());
  const std::string expected = read_file(kFixtures / "expected_events.csv");
  for (Seq k = 1; k <= 7; ++k) {
    SCOPED_TRACE("snapshot after command " + std::to_string(k));
    const auto path = dir.path() / snapshot_file_name(k);
    const Recovered r = run_recover(journal, &path);
    EXPECT_EQ(r.summary.status, ReplayStatus::Ok) << r.summary.message;
    EXPECT_EQ(r.summary.snapshot_seq, k);
    EXPECT_EQ(r.summary.skipped, k);
    EXPECT_EQ(r.summary.commands, 7 - k);
    EXPECT_EQ(r.summary.last_seq, 7U);
    EXPECT_EQ(r.summary.state_hash, kGoldenStateHash);
    // The recovered events are exactly the tail of the uninterrupted run's events file.
    std::ifstream snapshot_in(path, std::ios::binary);
    const auto skipped_events = read_snapshot(snapshot_in).snapshot.last_event_seq;
    std::istringstream all(expected);
    const std::vector<Event> want = read_all_events(all);
    std::ostringstream tail;
    write_event_header(tail);
    for (std::size_t i = skipped_events; i < want.size(); ++i) write_event(tail, want[i]);
    EXPECT_EQ(r.events, tail.str());
  }
}

TEST(Recover, ATornFinalRecordIsDroppedAndReportedOrRefused) {
  const TempDir dir("recover_torn");
  const std::string journal = journaled_golden(dir.path());
  const std::string torn = journal.substr(0, journal.size() - 9);
  const std::size_t last_start = journal.rfind('\n', journal.size() - 2) + 1;

  const auto path = dir.path() / snapshot_file_name(3);
  const Recovered r = run_recover(torn, &path, TornTail::Discard, false);
  EXPECT_EQ(r.summary.status, ReplayStatus::Ok) << r.summary.message;
  ASSERT_TRUE(r.summary.discarded_tail);
  EXPECT_EQ(r.summary.discarded_tail->offset, last_start);
  EXPECT_EQ(r.summary.discarded_tail->bytes, torn.size() - last_start);
  EXPECT_EQ(r.summary.last_seq, 6U);
  std::ifstream six(dir.path() / snapshot_file_name(6), std::ios::binary);
  EXPECT_EQ(r.summary.state_hash, hash_state(read_snapshot(six).snapshot));

  const Recovered strict = run_recover(torn, &path, TornTail::Reject, false);
  EXPECT_EQ(strict.summary.status, ReplayStatus::InputError);
  EXPECT_NE(strict.summary.message.find("journal: line 12 (byte " + std::to_string(last_start) +
                                        "): truncated record"),
            std::string::npos)
      << strict.summary.message;
}

TEST(Recover, RefusesASnapshotThatDoesNotFitTheJournal) {
  const TempDir dir("recover_mismatch");
  const std::string journal = journaled_golden(dir.path());
  const auto snap5 = dir.path() / snapshot_file_name(5);

  // A journal segment that starts later than the snapshot ends: commands are missing.
  std::istringstream in(journal);
  JournalReader reader(in);
  std::ostringstream segment;
  JournalWriter writer(segment, reader.header());
  while (auto e = reader.next()) {
    if (e->seq >= 7) (void)writer.append(*e);
  }
  Recovered r = run_recover(segment.str(), &snap5, TornTail::Discard, false);
  EXPECT_EQ(r.summary.status, ReplayStatus::InputError);
  EXPECT_NE(r.summary.message.find("the snapshot ends at seq 5 but the journal continues at seq 7"),
            std::string::npos)
      << r.summary.message;

  // A journal that ends before the snapshot: the snapshot is newer than the log.
  const std::string short_journal = journal.substr(0, journal.find("\n4,") + 1);
  r = run_recover(short_journal, &snap5, TornTail::Discard, false);
  EXPECT_EQ(r.summary.status, ReplayStatus::InputError);
  EXPECT_NE(r.summary.message.find("the journal ends at seq 3, before the snapshot's seq 5"),
            std::string::npos)
      << r.summary.message;

  // A snapshot from another configuration.
  std::ifstream commands(kFixtures / "golden.csv", std::ios::binary);
  const TempDir other_dir("recover_other");
  ReplayOptions options;
  options.capacity.max_live_orders = 50;
  options.snapshot_dir = other_dir.path();
  ASSERT_EQ(replay(commands, options).status, ReplayStatus::Ok);
  const auto other = other_dir.path() / snapshot_file_name(7);
  r = run_recover(journal, &other, TornTail::Discard, false);
  EXPECT_EQ(r.summary.status, ReplayStatus::InputError);
  EXPECT_NE(r.summary.message.find("different configurations"), std::string::npos);
}

TEST(Recover, ReportsDamagedInputsByFile) {
  const TempDir dir("recover_damaged");
  std::string journal = journaled_golden(dir.path());
  const auto snap2 = dir.path() / snapshot_file_name(2);

  std::string corrupt = journal;
  corrupt[corrupt.find("\n3,") + 1] = '4';  // record 3's checksum no longer matches
  Recovered r = run_recover(corrupt, &snap2, TornTail::Discard, false);
  EXPECT_EQ(r.summary.status, ReplayStatus::InputError);
  EXPECT_NE(r.summary.message.find("journal: line 8"), std::string::npos) << r.summary.message;
  EXPECT_NE(r.summary.message.find("checksum mismatch"), std::string::npos);

  r = run_recover("#lob-journal,v9\n", nullptr, TornTail::Discard, false);
  EXPECT_EQ(r.summary.status, ReplayStatus::InputError);
  EXPECT_NE(r.summary.message.find("journal: line 1 (byte 0): unsupported format version 9"),
            std::string::npos)
      << r.summary.message;

  std::string snapshot_text = read_file(snap2);
  snapshot_text.resize(snapshot_text.size() - 5);
  const auto bad = dir.path() / "bad.csv";
  std::ofstream(bad, std::ios::binary) << snapshot_text;
  r = run_recover(journal, &bad, TornTail::Discard, false);
  EXPECT_EQ(r.summary.status, ReplayStatus::InputError);
  EXPECT_NE(r.summary.message.find("snapshot: line"), std::string::npos) << r.summary.message;

  RecoverOptions unknown;
  unknown.engine = "turbo";
  std::istringstream in(journal);
  EXPECT_EQ(recover(in, unknown).status, ReplayStatus::UsageError);
}

TEST(Replay, JournalAndSnapshotFailuresAreOutputErrors) {
  std::ifstream commands(kFixtures / "golden.csv", std::ios::binary);
  std::ostringstream journal;
  journal.setstate(std::ios::badbit);
  ReplayOptions options;
  options.journal_out = &journal;
  ReplaySummary s = replay(commands, options);
  EXPECT_EQ(s.status, ReplayStatus::OutputError);
  EXPECT_EQ(s.message, "could not write the journal");
  EXPECT_EQ(s.commands, 0U) << "write-ahead: nothing is applied that is not journaled";

  std::ifstream again(kFixtures / "golden.csv", std::ios::binary);
  ReplayOptions to_missing_dir;
  to_missing_dir.snapshot_dir = std::filesystem::temp_directory_path() / "lob_no_such_dir" / "x";
  to_missing_dir.snapshot_every = 2;
  s = replay(again, to_missing_dir);
  EXPECT_EQ(s.status, ReplayStatus::OutputError);
  EXPECT_EQ(s.commands, 2U) << "stops at the first snapshot it cannot write";
  EXPECT_NE(s.message.find("snapshot: cannot create"), std::string::npos) << s.message;
}

// Accepts the first `lines` lines written to it and then fails, like a disk that fills up.
class FailsAfterLines : public std::streambuf {
 public:
  explicit FailsAfterLines(int lines) : lines_left_(lines) {}

 protected:
  int_type overflow(int_type c) override {
    if (traits_type::eq_int_type(c, traits_type::eof())) return traits_type::not_eof(c);
    if (lines_left_ == 0) return traits_type::eof();
    if (traits_type::to_char_type(c) == '\n') --lines_left_;
    return c;
  }

 private:
  int lines_left_;
};

// Write-ahead: a command that cannot be journaled is never applied. The journal fails while
// record 4 is written, so the run must stop in exactly the state after command 3.
TEST(Replay, ACommandThatCannotBeJournaledIsNotApplied) {
  const std::string golden = read_file(kFixtures / "golden.csv");
  std::size_t end = 0;
  for (int line = 0; line < 6; ++line) end = golden.find('\n', end) + 1;  // header + 3 commands
  std::istringstream first_three(golden.substr(0, end));
  const ReplaySummary expected = replay(first_three, ReplayOptions{});
  ASSERT_EQ(expected.status, ReplayStatus::Ok) << expected.message;

  std::istringstream commands(golden);
  FailsAfterLines disk(5 + 3);  // the journal header is 5 lines
  std::ostream journal(&disk);
  ReplayOptions options;
  options.journal_out = &journal;
  const ReplaySummary s = replay(commands, options);
  EXPECT_EQ(s.status, ReplayStatus::OutputError);
  EXPECT_EQ(s.message, "could not write the journal");
  EXPECT_EQ(s.commands, 3U);
  EXPECT_EQ(s.last_seq, 3U);
  EXPECT_EQ(s.state_hash, expected.state_hash) << "command 4 changed the book without a record";
}

// Snapshots and journals are engine-neutral: a run written by any engine recovers, from any
// snapshot, on every engine to the same events and final state. Generated streams, so the
// snapshots hold deep books, partially filled orders and (on the tight workload) a full pool.
TEST(Recover, EveryEngineRestartsEveryEnginesRun) {
  constexpr std::uint64_t kCommands = 1'500;
  constexpr std::uint64_t kEvery = 250;
  for (const Workload& workload : standard_workloads()) {
    const EngineConfig config = stream_config(workload.shape, workload.capacity);
    const DiffResult generated = diff_generated<PooledBook>(workload, 7, kCommands + 200);
    ASSERT_FALSE(generated.divergence.has_value()) << generated.divergence->what;
    // Files cannot hold the generator's out-of-range enum values; drop those commands.
    std::vector<Envelope> writable;
    for (const Envelope& envelope : generated.commands) {
      if (has_text_form(envelope)) writable.push_back(envelope);
    }
    writable = renumbered(std::move(writable));
    ASSERT_GE(writable.size(), kCommands);
    writable.resize(kCommands);
    std::ostringstream csv;
    write_command_header(csv, CommandFileHeader{.instrument = config.instrument});
    for (const Envelope& envelope : writable) write_command(csv, envelope);

    for (const std::string_view writer_name : engine_names()) {
      const std::string writer(writer_name);
      const TempDir dir("recover_cross_" + std::string(workload.name) + "_" + writer);
      std::istringstream commands(csv.str());
      std::ostringstream journal;
      std::ostringstream events;
      ReplayOptions options;
      options.engine = writer;
      options.capacity = config.capacity;
      options.journal_out = &journal;
      options.events_out = &events;
      options.snapshot_dir = dir.path();
      options.snapshot_every = kEvery;
      const ReplaySummary run = replay(commands, options);
      ASSERT_EQ(run.status, ReplayStatus::Ok) << run.message;
      ASSERT_EQ(run.snapshots_written, kCommands / kEvery);

      for (const std::string_view reader_name : engine_names()) {
        const std::string reader(reader_name);
        for (Seq k = kEvery; k <= kCommands; k += kEvery) {
          SCOPED_TRACE(std::string(workload.name) + ": " + writer + " run, snapshot " +
                       std::to_string(k) + ", recovered by " + reader);
          std::istringstream journal_in(journal.str());
          std::istringstream expected(events.str());
          std::ifstream snapshot_in(dir.path() / snapshot_file_name(k), std::ios::binary);
          RecoverOptions recover_options;
          recover_options.engine = reader;
          recover_options.snapshot = &snapshot_in;
          recover_options.expected_events = &expected;
          recover_options.check_invariants = true;
          const ReplaySummary r = recover(journal_in, recover_options);
          EXPECT_EQ(r.status, ReplayStatus::Ok) << r.message;
          EXPECT_EQ(r.snapshot_seq, k);
          EXPECT_EQ(r.commands, kCommands - k);
          EXPECT_EQ(r.state_hash, run.state_hash);
        }
      }
    }
  }
}

TEST(Replay, SnapshotFileNamesSortBySequence) {
  EXPECT_EQ(snapshot_file_name(0), "snapshot-000000000000.csv");
  EXPECT_EQ(snapshot_file_name(42), "snapshot-000000000042.csv");
  EXPECT_EQ(snapshot_file_name(1'000'000'000'000), "snapshot-1000000000000.csv");
}

}  // namespace
}  // namespace lob
