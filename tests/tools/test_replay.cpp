// lob::replay, the core of the lob_replay tool: results, hashes, and every failure path.

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "lob/codec.hpp"
#include "lob/replay.hpp"

namespace lob {
namespace {

const std::filesystem::path kFixtures{LOB_FIXTURES_DIR};

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream text;
  text << in.rdbuf();
  return text.str();
}

std::uint64_t pinned_hash(const std::string& key) {
  std::istringstream in(read_file(kFixtures / "golden_hashes.txt"));
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind(key + "=", 0) == 0) return std::stoull(line.substr(key.size() + 1), nullptr, 16);
  }
  ADD_FAILURE() << "no pinned hash " << key;
  return 0;
}

std::string events_text(const std::vector<Event>& events) {
  std::ostringstream out;
  write_event_header(out);
  for (const Event& e : events) write_event(out, e);
  return out.str();
}

std::vector<Event> golden_events() {
  std::istringstream in(read_file(kFixtures / "expected_events.csv"));
  return read_all_events(in);
}

ReplaySummary replay_golden(const std::string& expected, std::ostream* out = nullptr,
                            Capacity capacity = {}) {
  std::istringstream commands(read_file(kFixtures / "golden.csv"));
  std::istringstream expected_in(expected);
  ReplayOptions options;
  options.capacity = capacity;
  options.events_out = out;
  options.expected_events = &expected_in;
  return replay(commands, options);
}

TEST(Replay, GoldenTraceMatchesTheFixturesAndPinnedHashes) {
  std::ostringstream out;
  const ReplaySummary s = replay_golden(read_file(kFixtures / "expected_events.csv"), &out);
  EXPECT_EQ(s.status, ReplayStatus::Ok) << s.message;
  EXPECT_EQ(s.commands, 7U);
  EXPECT_EQ(s.events, golden_events().size());
  EXPECT_EQ(s.rejects, 0U);
  EXPECT_EQ(s.trades, 4U);
  EXPECT_EQ(s.commands_hash, pinned_hash("commands"));
  EXPECT_EQ(s.events_hash, pinned_hash("events"));
  EXPECT_EQ(s.state_hash, pinned_hash("final_state"));
  // The written events file is the canonical text of the expected events.
  EXPECT_EQ(out.str(), events_text(golden_events()));
}

TEST(Replay, ReportsTheFirstDifferenceAndKeepsGoing) {
  std::vector<Event> expected = golden_events();
  expected[4].qty += 1;
  expected[9].qty += 1;  // only the first difference is reported
  const ReplaySummary s = replay_golden(events_text(expected));
  EXPECT_EQ(s.status, ReplayStatus::Mismatch);
  EXPECT_NE(s.message.find("first difference at event 5"), std::string::npos) << s.message;
  // The run still finishes, so the summary describes all of it.
  EXPECT_EQ(s.commands, 7U);
  EXPECT_EQ(s.events_hash, pinned_hash("events"));
}

TEST(Replay, ExpectedFileWithTooFewOrTooManyEvents) {
  std::vector<Event> fewer = golden_events();
  fewer.pop_back();
  const ReplaySummary short_file = replay_golden(events_text(fewer));
  EXPECT_EQ(short_file.status, ReplayStatus::Mismatch);
  EXPECT_NE(short_file.message.find("more events than expected"), std::string::npos);

  std::vector<Event> more = golden_events();
  more.push_back(more.back());
  more.back().event_seq += 1;
  const ReplaySummary long_file = replay_golden(events_text(more));
  EXPECT_EQ(long_file.status, ReplayStatus::Mismatch);
  EXPECT_NE(long_file.message.find("expected file has more events"), std::string::npos);
}

TEST(Replay, CapacityOptionReachesTheEngine) {
  // The golden trace needs two resting orders at once.
  const ReplaySummary s = replay_golden(read_file(kFixtures / "expected_events.csv"), nullptr,
                                        Capacity{.max_live_orders = 1});
  EXPECT_EQ(s.status, ReplayStatus::Mismatch);
  EXPECT_GT(s.rejects, 0U);
}

TEST(Replay, SequenceGapStopsTheReplay) {
  std::istringstream golden(read_file(kFixtures / "golden.csv"));
  CommandFileHeader header;
  std::vector<Envelope> commands = read_all_commands(golden, &header);
  commands[2].seq = 9;
  std::ostringstream text;
  write_command_header(text, header);
  for (const Envelope& e : commands) write_command(text, e);
  std::istringstream in(text.str());
  const ReplaySummary s = replay(in, ReplayOptions{});
  EXPECT_EQ(s.status, ReplayStatus::InputError);
  EXPECT_NE(s.message.find("command seq 9 does not follow seq 2"), std::string::npos) << s.message;
  EXPECT_EQ(s.commands, 2U);
}

TEST(Replay, MalformedFilesAreInputErrorsNamingTheFile) {
  std::string commands = read_file(kFixtures / "golden.csv");
  commands += "8,8000,NEW,1,9,,B,LMT,GTC,0,abc,1\n";
  std::istringstream in(commands);
  const ReplaySummary bad_commands = replay(in, ReplayOptions{});
  EXPECT_EQ(bad_commands.status, ReplayStatus::InputError);
  EXPECT_EQ(bad_commands.message.rfind("commands: ", 0), 0U) << bad_commands.message;
  EXPECT_EQ(bad_commands.commands, 7U);

  const ReplaySummary bad_expected = replay_golden("not an events file\n");
  EXPECT_EQ(bad_expected.status, ReplayStatus::InputError);
  EXPECT_EQ(bad_expected.message.rfind("expected events: ", 0), 0U) << bad_expected.message;
}

TEST(Replay, InvalidInstrumentIsAnInputError) {
  std::string commands = read_file(kFixtures / "golden.csv");
  const std::string from = "min_price=1,";
  const auto at = commands.find(from);
  ASSERT_NE(at, std::string::npos);
  commands.replace(at, from.size(), "min_price=20000,");  // above max_price=10000
  std::istringstream in(commands);
  const ReplaySummary s = replay(in, ReplayOptions{});
  EXPECT_EQ(s.status, ReplayStatus::InputError) << s.message;
}

TEST(Replay, UnknownEngineIsAUsageError) {
  std::istringstream in(read_file(kFixtures / "golden.csv"));
  ReplayOptions options;
  options.engine = "turbo";
  const ReplaySummary s = replay(in, options);
  EXPECT_EQ(s.status, ReplayStatus::UsageError);
  EXPECT_NE(s.message.find("turbo"), std::string::npos);
  EXPECT_NE(s.message.find("reference, pooled, ladder"), std::string::npos) << s.message;
  EXPECT_EQ(engine_names().size(), 3U);
}

TEST(Replay, EveryEngineReproducesTheGoldenRun) {
  for (const std::string_view engine : engine_names()) {
    SCOPED_TRACE(std::string(engine));
    std::istringstream in(read_file(kFixtures / "golden.csv"));
    std::ifstream expected(kFixtures / "expected_events.csv", std::ios::binary);
    ReplayOptions options;
    options.engine = std::string(engine);
    options.expected_events = &expected;
    options.check_invariants = true;
    const ReplaySummary s = replay(in, options);
    EXPECT_EQ(s.status, ReplayStatus::Ok) << s.message;
    EXPECT_EQ(s.events_hash, 0x604429af083dd9eaULL);
    EXPECT_EQ(s.state_hash, 0x57df9149cfe63eb2ULL);
  }
}

// The ladder allocates a level per tick, so it refuses a band wider than its limit as an input
// error naming the reason; the other engines run the same file.
TEST(Replay, TheLadderRefusesAPriceBandWiderThanItsLimit) {
  std::string commands = read_file(kFixtures / "golden.csv");
  const std::string from = "max_price=10000,";
  const auto at = commands.find(from);
  ASSERT_NE(at, std::string::npos);
  commands.replace(at, from.size(), "max_price=9000000,");
  for (const std::string_view engine : engine_names()) {
    SCOPED_TRACE(std::string(engine));
    std::istringstream in(commands);
    ReplayOptions options;
    options.engine = std::string(engine);
    const ReplaySummary s = replay(in, options);
    if (engine == "ladder") {
      EXPECT_EQ(s.status, ReplayStatus::InputError);
      EXPECT_NE(s.message.find("the ladder engine cannot run this configuration"),
                std::string::npos)
          << s.message;
      EXPECT_NE(s.message.find("9000000 ticks"), std::string::npos) << s.message;
    } else {
      EXPECT_EQ(s.status, ReplayStatus::Ok) << s.message;
    }
  }
}

TEST(Replay, UnwritableOutputIsAnOutputError) {
  std::ostringstream out;
  out.setstate(std::ios::badbit);
  std::istringstream in(read_file(kFixtures / "golden.csv"));
  ReplayOptions options;
  options.events_out = &out;
  const ReplaySummary s = replay(in, options);
  EXPECT_EQ(s.status, ReplayStatus::OutputError);
}

}  // namespace
}  // namespace lob
