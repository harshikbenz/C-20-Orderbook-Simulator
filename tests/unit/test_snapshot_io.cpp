// Snapshot files (lob/snapshot_io.hpp) and snapshot validation (lob/snapshot.hpp).

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "lob/canonical.hpp"
#include "lob/codec.hpp"
#include "lob/hash.hpp"
#include "lob/reference_book.hpp"
#include "lob/snapshot.hpp"
#include "lob/snapshot_io.hpp"

namespace lob {
namespace {

EngineConfig golden_config() {
  std::ifstream in(std::string(LOB_FIXTURES_DIR) + "/golden.csv", std::ios::binary);
  CommandFileHeader header;
  (void)read_all_commands(in, &header);
  return EngineConfig{header.instrument, Capacity{}};
}

// The state after golden command 7 (docs/semantics.md section 12).
Snapshot golden_final() {
  Snapshot s;
  s.last_seq = 7;
  s.last_event_seq = 16;
  s.last_order_id = 6;
  s.client_id_marks = {{1, 1}, {2, 5}, {3, 3}, {4, 4}, {5, 6}};
  s.asks = {{101, {{5, 2, 5, 1}}}};
  return s;
}

// A richer state: both sides, several levels, FIFO queues.
Snapshot two_sided() {
  Snapshot s;
  s.last_seq = 20;
  s.last_event_seq = 30;
  s.last_order_id = 12;
  s.client_id_marks = {{1, 9}, {2, 4}, {7, 3}};
  s.bids = {{100, {{3, 1, 2, 5}, {8, 2, 4, 1}}}, {98, {{4, 1, 3, 7}}}};
  s.asks = {{102, {{2, 7, 1, 2}}}, {105, {{9, 1, 9, 4}, {12, 7, 3, 1}}}};
  return s;
}

std::string to_text(const Snapshot& s, const EngineConfig& config = golden_config()) {
  std::ostringstream out;
  write_snapshot(out, config, s);
  return out.str();
}

SnapshotFile from_text(const std::string& text) {
  std::istringstream in(text);
  return read_snapshot(in);
}

std::string read_error(const std::string& text) {
  try {
    (void)from_text(text);
  } catch (const CodecError& e) {
    return e.what();
  }
  return "<no error>";
}

TEST(SnapshotFile, GoldenFinalStateIsCanonicalText) {
  EXPECT_EQ(to_text(golden_final()),
            "#lob-snapshot,v1\n"
            "#instrument,symbol=GOLDEN,min_price=1,max_price=10000,max_order_qty=1000000,"
            "tick_value=1,lot_multiplier=1\n"
            "#capacity,max_live_orders=100000,max_price_levels=10000,max_participants=1024\n"
            "#state,last_seq=7,last_event_seq=16,last_order_id=6\n"
            "record,side,price,order_id,participant,cl_id,leaves\n"
            "MARK,,,,1,1,\n"
            "MARK,,,,2,5,\n"
            "MARK,,,,3,3,\n"
            "MARK,,,,4,4,\n"
            "MARK,,,,5,6,\n"
            "ORDER,S,101,5,2,5,1\n"
            "#end,state_hash=0x57df9149cfe63eb2,checksum=0x931da02c6b667ecd\n");
}

TEST(SnapshotFile, RoundTripsExactly) {
  for (const Snapshot& s : {Snapshot{}, golden_final(), two_sided()}) {
    const std::string text = to_text(s);
    const SnapshotFile file = from_text(text);
    EXPECT_EQ(file.snapshot, s);
    EXPECT_EQ(file.config, golden_config());
    EXPECT_EQ(to_text(file.snapshot), text) << "read -> write is byte for byte";
  }
}

TEST(SnapshotFile, EveryTruncationIsDetected) {
  const std::string full = to_text(two_sided());
  for (std::size_t cut = 0; cut < full.size(); ++cut) {
    EXPECT_NE(read_error(full.substr(0, cut)), "<no error>") << "cut at byte " << cut;
  }
}

// The checksum covers every line, the configuration included.
TEST(SnapshotFile, EverySingleByteChangeIsDetected) {
  const std::string full = to_text(two_sided());
  for (std::size_t pos = 0; pos < full.size(); ++pos) {
    for (const char replacement : {'1', '9', 'x', ',', '\n', '\0'}) {
      if (full[pos] == replacement) continue;
      std::string text = full;
      text[pos] = replacement;
      EXPECT_NE(read_error(text), "<no error>")
          << "byte " << pos << " -> code " << static_cast<int>(replacement);
    }
  }
}

TEST(SnapshotFile, ReportsStructuralErrorsWithPositions) {
  const std::string head =
      "#lob-snapshot,v1\n"
      "#instrument,symbol=T,min_price=1,max_price=100,max_order_qty=10,tick_value=1,"
      "lot_multiplier=1\n"
      "#capacity,max_live_orders=2,max_price_levels=2,max_participants=3\n"
      "#state,last_seq=5,last_event_seq=9,last_order_id=4\n"
      "record,side,price,order_id,participant,cl_id,leaves\n";
  const struct {
    std::string body;
    std::string message;
  } cases[] = {
      {"MARK,,,,1,1,\nORDER,B,50,1,1,1,3\nMARK,,,,2,1,\n", "line 8 (byte 312): MARK rows must"},
      {"ORDER,S,60,1,1,1,3\nORDER,B,50,2,1,1,3\n", "bid rows must come before ask rows"},
      {"ORDER,B,50,1,1,1,3\nORDER,B,50,2,1,2,3\nORDER,B,50,3,1,3,3\n",
       "more ORDER rows than max_live_orders"},
      {"MARK,,,,1,1,\nMARK,,,,2,1,\nMARK,,,,3,1,\nMARK,,,,1,1,\n",
       "more MARK rows than max_participants"},
      {"BID,B,50,1,1,1,3\n", "column 'record' has unknown value 'BID'"},
      {"MARK,B,,,1,1,\n", "column 'side' must be empty for MARK"},
      {"ORDER,,50,1,1,1,3\n", "column 'side' is required"},
      {"ORDER,B,50,1,1,1\n", "expected 7 columns, found 6"},
      {"", "missing '#end' trailer"},
      {"#end,state_hash=0x0000000000000000\n", "end key 'checksum' missing"},
  };
  for (const auto& c : cases) {
    const std::string message = read_error(head + c.body);
    EXPECT_NE(message.find(c.message), std::string::npos) << "got: " << message;
  }
  // Too many levels is caught while reading, before the rows are kept.
  EngineConfig small = golden_config();
  small.capacity = {.max_live_orders = 3, .max_price_levels = 2, .max_participants = 3};
  Snapshot s;
  s.last_seq = s.last_event_seq = s.last_order_id = 3;
  s.client_id_marks = {{1, 3}};
  s.bids = {{100, {{1, 1, 1, 1}}}, {99, {{2, 1, 2, 1}}}};
  std::string text = to_text(s, small);
  text.replace(text.find("max_price_levels=2"), 18, "max_price_levels=1");
  EXPECT_NE(read_error(text).find("more price levels than max_price_levels"), std::string::npos);
}

TEST(SnapshotFile, TrailerMustMatchAndEndTheFile) {
  const std::string full = to_text(golden_final());
  EXPECT_NE(read_error(full + "x\n").find("data after the '#end' trailer"), std::string::npos);
  std::string bad_hash = full;
  bad_hash.replace(bad_hash.find("0x57df"), 6, "0x57de");
  EXPECT_NE(read_error(bad_hash).find("state_hash mismatch"), std::string::npos);
}

std::string hex(std::uint64_t value) {
  std::ostringstream out;
  out << "0x" << std::hex << std::setw(16) << std::setfill('0') << value;
  return out.str();
}

// A file whose hashes are right but whose state is impossible is still refused.
TEST(SnapshotFile, AConsistentFileWithAnImpossibleStateIsRejected) {
  Snapshot crossed = golden_final();
  crossed.bids = {{101, {{6, 5, 6, 1}}}};  // a bid at the best ask's price
  std::ostringstream refused;
  EXPECT_THROW(write_snapshot(refused, golden_config(), crossed), std::invalid_argument);

  // So build the file by hand, with both hashes computed correctly.
  const std::string valid = to_text(golden_final());
  const std::string body =
      valid.substr(0, valid.find("ORDER,S")) + "ORDER,B,101,6,5,6,1\nORDER,S,101,5,2,5,1\n";
  const std::string text = body + "#end,state_hash=" + hex(hash_state(crossed)) +
                           ",checksum=" + hex(fnv1a64(body)) + "\n";
  EXPECT_NE(read_error(text).find("invalid snapshot: book is crossed"), std::string::npos)
      << read_error(text);
}

TEST(SaveSnapshot, ReplacesTheFileAtomically) {
  const auto dir = std::filesystem::temp_directory_path() / "lob_test_save_snapshot";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto path = dir / "s.csv";
  ASSERT_EQ(save_snapshot(path, golden_config(), two_sided()), std::nullopt);
  ASSERT_EQ(save_snapshot(path, golden_config(), golden_final()), std::nullopt);
  std::ifstream in(path, std::ios::binary);
  EXPECT_EQ(read_snapshot(in).snapshot, golden_final());
  EXPECT_FALSE(std::filesystem::exists(dir / "s.csv.tmp")) << "temporary file left behind";

  const auto problem = save_snapshot(dir / "missing" / "s.csv", golden_config(), golden_final());
  ASSERT_TRUE(problem);
  EXPECT_NE(problem->find("cannot create"), std::string::npos);
  std::filesystem::remove_all(dir);
}

// ---- validate(snapshot, config) -------------------------------------------------------------

std::string problem(const Snapshot& s, const EngineConfig& config = golden_config()) {
  return validate(s, config).value_or("<valid>");
}

TEST(SnapshotValidation, AcceptsReachableStates) {
  EXPECT_EQ(problem(Snapshot{}), "<valid>");
  EXPECT_EQ(problem(golden_final()), "<valid>");
  EXPECT_EQ(problem(two_sided()), "<valid>");
}

TEST(SnapshotValidation, RejectsEachKindOfImpossibleState) {
  using Edit = std::function<void(Snapshot&)>;
  constexpr auto kHuge = std::numeric_limits<std::uint64_t>::max();
  const struct {
    Edit edit;
    std::string message;
  } cases[] = {
      {[](Snapshot& s) { s.format_version = 2; }, "unsupported snapshot format version 2"},
      {[](Snapshot& s) { s.last_seq = s.last_event_seq = s.last_order_id = kHuge; },
       "a counter exceeds 2^63 - 1"},
      {[](Snapshot& s) { s.last_event_seq = 3; }, "last_event_seq < last_seq"},
      {[](Snapshot& s) { s.last_order_id = 99; }, "last_order_id > last_event_seq"},
      {[](Snapshot& s) {
         s.last_seq = s.last_event_seq = 0;
         s.last_order_id = 0;
       },
       "state present although no command was applied"},
      {[](Snapshot& s) { s.client_id_marks.push_back({1, 1}); }, "not in ascending participant"},
      {[](Snapshot& s) { s.client_id_marks[0].high_water = 0; }, "zero (zero marks are omitted)"},
      {[](Snapshot& s) { s.client_id_marks.push_back({2000, 1}); }, "invalid participant"},
      {[](Snapshot& s) { s.asks[0].price = 10'001; }, "price outside the band"},
      {[](Snapshot& s) { s.asks[1].price = 101; }, "levels not in strict best-first price order"},
      {[](Snapshot& s) { s.bids[0].orders.clear(); }, "empty level"},
      {[](Snapshot& s) { std::swap(s.bids[0].orders[0], s.bids[0].orders[1]); },
       "FIFO not in arrival (order ID) order"},
      {[](Snapshot& s) { s.bids[1].orders[0].order_id = 13; }, "order ID outside 1..last_order_id"},
      {[](Snapshot& s) { s.bids[1].orders[0].order_id = 9; }, "an order ID appears twice"},
      {[](Snapshot& s) { s.asks[0].orders[0].cl_id = 3; },
       "a (participant, client ID) pair appears twice"},
      {[](Snapshot& s) { s.asks[0].orders[0].cl_id = 4; },
       "client ID above its participant's consumed mark"},
      {[](Snapshot& s) { s.asks[0].orders[0].participant = 5; },
       "client ID above its participant's consumed mark"},
      {[](Snapshot& s) { s.asks[0].orders[0].participant = 0; }, "invalid participant"},
      {[](Snapshot& s) { s.asks[0].orders[0].leaves = 0; }, "leaves outside 1..max_order_qty"},
      {[](Snapshot& s) { s.asks[0].orders[0].leaves = 1'000'001; },
       "leaves outside 1..max_order_qty"},
      {[](Snapshot& s) { s.bids[0].price = 102; }, "book is crossed: best bid 102 >= best ask 102"},
  };
  for (const auto& c : cases) {
    Snapshot s = two_sided();
    c.edit(s);
    EXPECT_NE(problem(s).find(c.message), std::string::npos)
        << "want: " << c.message << "\n got: " << problem(s);
  }
}

TEST(SnapshotValidation, EnforcesCapacity) {
  EngineConfig tight = golden_config();
  tight.capacity.max_live_orders = 5;
  EXPECT_EQ(problem(two_sided(), tight), "more orders than max_live_orders");
  tight = golden_config();
  tight.capacity.max_price_levels = 3;
  EXPECT_EQ(problem(two_sided(), tight), "more price levels than max_price_levels");
  tight = golden_config();
  tight.capacity.max_participants = 2;
  EXPECT_NE(problem(two_sided(), tight).find("more client-ID marks than participants"),
            std::string::npos);
  tight.capacity.max_participants = 0;
  EXPECT_NE(problem(two_sided(), tight).find("invalid configuration"), std::string::npos);
}

// The engine runs the same validation, and a failed restore throws instead of half-restoring.
TEST(SnapshotValidation, EngineRestoreRefusesInvalidSnapshots) {
  Snapshot s = two_sided();
  s.bids[0].price = 102;
  EXPECT_THROW((void)ReferenceBook(golden_config(), s), std::invalid_argument);
  EXPECT_EQ(ReferenceBook(golden_config(), two_sided()).snapshot(), two_sided());
}

}  // namespace
}  // namespace lob
