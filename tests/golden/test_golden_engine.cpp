// Gate LOB-A1: every engine reproduces the golden trace exactly: events, FIFO order, depth, and
// state hash after every command (spec section 04; docs/semantics.md section 12).

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "lob/canonical.hpp"
#include "lob/codec.hpp"
#include "support/harness.hpp"

namespace lob::test {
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

// The resting book after each golden command, written out by hand from the spec's narrative.
// All resting orders are asks at 101; bids stay empty.
//   order_id, participant, cl_id, leaves
const std::vector<std::vector<OrderEntry>> kAsksAt101AfterStep{
    {{1, 1, 1, 5}},                // 1: A sells 5
    {{1, 1, 1, 5}, {2, 2, 2, 4}},  // 2: B sells 4 behind A
    {{2, 2, 2, 2}},                // 3: C takes 5 from A and 2 from B
    {{2, 2, 2, 1}},                // 4: B reduces to 1, keeps its place
    {{2, 2, 2, 1}, {4, 4, 4, 3}},  // 5: D sells 3 behind B
    {{4, 4, 4, 3}, {5, 2, 5, 2}},  // 6: B's replacement goes to the back
    {{5, 2, 5, 1}},                // 7: E's market buy takes 3 from D and 1 from B
};

template <class Book>
class GoldenTrace : public ::testing::Test {};
TYPED_TEST_SUITE(GoldenTrace, Engines);

TYPED_TEST(GoldenTrace, ReproducesEventsDepthAndHashAfterEveryCommand) {
  std::istringstream command_text(read_file(kFixtures / "golden.csv"));
  CommandFileHeader header;
  const std::vector<Envelope> commands = read_all_commands(command_text, &header);
  std::istringstream event_text(read_file(kFixtures / "expected_events.csv"));
  const std::vector<Event> expected_events = read_all_events(event_text);
  ASSERT_EQ(commands.size(), kAsksAt101AfterStep.size());

  TypeParam book(EngineConfig{header.instrument, Capacity{}});
  std::vector<Event> produced;
  Snapshot expected;  // bookkeeping fields derived from the fixtures; levels from the table above
  std::map<ParticipantId, ClientOrderId> marks;

  for (std::size_t step = 0; step < commands.size(); ++step) {
    const Envelope& env = commands[step];
    SCOPED_TRACE("golden command seq " + std::to_string(env.seq));

    VectorSink sink;
    const ApplyResult result = book.apply(env, sink);
    EXPECT_EQ(result.status, ApplyStatus::Applied);
    EXPECT_EQ(result.events, sink.events.size());

    // Events: exactly this command's slice of the expected stream, field for field.
    std::vector<Event> expected_slice;
    std::copy_if(expected_events.begin(), expected_events.end(), std::back_inserter(expected_slice),
                 [&](const Event& e) { return e.cmd_seq == env.seq; });
    EXPECT_EQ(sink.events, expected_slice);
    produced.insert(produced.end(), sink.events.begin(), sink.events.end());

    // Book: FIFO order and depth, and every bookkeeping field of the snapshot.
    expected.last_seq = env.seq;
    expected.last_event_seq =
        expected_slice.empty() ? expected.last_event_seq : expected_slice.back().event_seq;
    for (const Event& e : expected_slice) {
      if (e.type == EventType::Ack) expected.last_order_id = e.order_id;
    }
    if (const auto* order = std::get_if<NewOrder>(&env.command))
      marks[order->participant] = order->cl_id;
    if (const auto* rpl = std::get_if<Replace>(&env.command))
      marks[rpl->participant] = rpl->new_cl_id;
    expected.client_id_marks.clear();
    for (const auto& [participant, mark] : marks)
      expected.client_id_marks.push_back({participant, mark});
    expected.asks = {LevelEntry{101, kAsksAt101AfterStep[step]}};

    const Snapshot actual = book.snapshot();
    EXPECT_EQ(actual, expected);
    EXPECT_EQ(hash_state(actual), hash_state(expected));

    Qty depth = 0;
    for (const OrderEntry& o : kAsksAt101AfterStep[step]) depth += o.leaves;
    EXPECT_EQ(book.top(), (TopOfBook{0, 0, 101, depth}));
    expect_invariants(book);
  }

  EXPECT_EQ(hash_events(produced), pinned_hash("events"));
  EXPECT_EQ(hash_state(book.snapshot()), pinned_hash("final_state"));
}

}  // namespace
}  // namespace lob::test
