// Gate A6, restart determinism: a snapshot taken after any command, written to a file, read back
// and restored into a fresh engine, then fed the remaining commands, reproduces the uninterrupted
// run's events and final state hash exactly. Every engine in `Engines` must pass.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "lob/canonical.hpp"
#include "lob/codec.hpp"
#include "lob/snapshot_io.hpp"
#include "support/harness.hpp"
#include "support/stream_generator.hpp"

namespace lob::test {
namespace {

// A restart goes through the real file format, not just the in-memory struct.
Snapshot through_file(const EngineConfig& config, const Snapshot& snapshot) {
  std::stringstream file;
  write_snapshot(file, config, snapshot);
  const SnapshotFile read = read_snapshot(file);
  EXPECT_EQ(read.config, config);
  return read.snapshot;
}

// One uninterrupted run, with snapshots kept at the requested points.
struct Recording {
  EngineConfig config;
  std::vector<Envelope> commands;
  std::vector<Event> events;
  std::map<std::size_t, Snapshot> snapshots;  // after this many commands
  std::uint64_t final_state_hash = 0;
};

template <OrderBook Book>
Recording record(const EngineConfig& config, std::vector<Envelope> commands,
                 const std::vector<std::size_t>& points) {
  Recording r{config, std::move(commands), {}, {}, 0};
  Book book(config);
  const auto keep = [&](std::size_t k) {
    if (std::ranges::find(points, k) != points.end()) r.snapshots[k] = book.snapshot();
  };
  keep(0);
  for (std::size_t i = 0; i < r.commands.size(); ++i) {
    VectorSink sink;
    (void)book.apply(r.commands[i], sink);
    r.events.insert(r.events.end(), sink.events.begin(), sink.events.end());
    keep(i + 1);
  }
  r.final_state_hash = hash_state(book.snapshot());
  return r;
}

// A random stream generated against the engine, so cancels and replaces mostly hit live orders.
template <OrderBook Book>
std::vector<Envelope> random_commands(std::uint64_t seed, std::size_t n, const StreamShape& shape,
                                      const EngineConfig& config) {
  Book book(config);
  StreamGenerator generator(seed, shape);
  std::vector<Envelope> commands;
  for (std::size_t i = 1; i <= n; ++i) {
    const Envelope e{i, static_cast<TimeNs>(i) * 1000, generator.next()};
    VectorSink sink;
    (void)book.apply(e, sink);
    for (const Event& event : sink.events) generator.observe(event);
    commands.push_back(e);
  }
  return commands;
}

// Restores the snapshot taken after k commands and runs the rest; everything must match.
template <OrderBook Book>
void expect_restart_reproduces(const Recording& r, std::size_t k) {
  SCOPED_TRACE("restart after command " + std::to_string(k));
  const Snapshot& at_k = r.snapshots.at(k);
  Book restored(r.config, through_file(r.config, at_k));
  EXPECT_EQ(restored.snapshot(), at_k);
  expect_invariants(restored);

  std::vector<Event> events;
  for (std::size_t i = k; i < r.commands.size(); ++i) {
    VectorSink sink;
    const ApplyResult result = restored.apply(r.commands[i], sink);
    ASSERT_NE(result.status, ApplyStatus::SequenceError);
    expect_invariants(restored);
    events.insert(events.end(), sink.events.begin(), sink.events.end());
  }
  // Event sequences are contiguous from 1, so the events after the snapshot start here.
  const auto first = r.events.begin() + static_cast<std::ptrdiff_t>(at_k.last_event_seq);
  EXPECT_EQ(events, std::vector<Event>(first, r.events.end()));
  EXPECT_EQ(hash_state(restored.snapshot()), r.final_state_hash);
}

template <class Book>
class Restore : public ::testing::Test {};
TYPED_TEST_SUITE(Restore, Engines);

TYPED_TEST(Restore, GoldenTraceRestartsAfterEveryCommand) {
  std::ifstream in(std::string(LOB_FIXTURES_DIR) + "/golden.csv", std::ios::binary);
  CommandFileHeader header;
  auto commands = read_all_commands(in, &header);
  const std::vector<std::size_t> every{0, 1, 2, 3, 4, 5, 6, 7};
  const Recording r =
      record<TypeParam>(EngineConfig{header.instrument, Capacity{}}, std::move(commands), every);
  EXPECT_EQ(r.final_state_hash, 0x57df9149cfe63eb2ULL) << "pinned in fixtures/golden_hashes.txt";
  for (const std::size_t k : every) expect_restart_reproduces<TypeParam>(r, k);
}

// The A6 property test: 12 seeds x 3,000 commands with tight limits, restarted at the start, the
// end, and points in between, plus a deep book.
TYPED_TEST(Restore, RandomStreamsRestartAtSeveralPoints) {
  const Capacity tight{.max_live_orders = 20, .max_price_levels = 8};
  const std::vector<std::size_t> points{0, 1, 2, 499, 1000, 1501, 2222, 2999, 3000};
  for (std::uint64_t seed = 1; seed <= 12 && !this->HasFailure(); ++seed) {
    SCOPED_TRACE("seed " + std::to_string(seed));
    const EngineConfig config = stream_config(StreamShape{}, tight);
    const Recording r = record<TypeParam>(
        config, random_commands<TypeParam>(seed, 3000, StreamShape{}, config), points);
    for (const std::size_t k : points) expect_restart_reproduces<TypeParam>(r, k);
  }

  StreamShape deep;
  deep.participants = 50;
  deep.low = 400;
  deep.high = 600;
  deep.max_qty = 100;
  deep.mix = {60, 4, 2, 6, 6, 6, 8, 4};
  const EngineConfig config = stream_config(deep, Capacity{});
  const std::vector<std::size_t> deep_points{1000, 2500, 3999};
  const Recording r =
      record<TypeParam>(config, random_commands<TypeParam>(99, 4000, deep, config), deep_points);
  EXPECT_GT(r.snapshots.at(3999).asks.size() + r.snapshots.at(3999).bids.size(), 50U)
      << "the deep book should have many levels";
  for (const std::size_t k : deep_points) expect_restart_reproduces<TypeParam>(r, k);
}

// Restarting again and again within one run changes nothing either.
TYPED_TEST(Restore, ChainedRestartsMatchOneUninterruptedRun) {
  const EngineConfig config = stream_config(StreamShape{}, Capacity{.max_live_orders = 20});
  const auto commands = random_commands<TypeParam>(5, 2000, StreamShape{}, config);
  const Recording r = record<TypeParam>(config, commands, {});

  std::vector<Event> events;
  Snapshot state = TypeParam(config).snapshot();
  for (std::size_t begin = 0; begin < commands.size(); begin += 250) {
    TypeParam book(config, through_file(config, state));
    for (std::size_t i = begin; i < begin + 250 && i < commands.size(); ++i) {
      VectorSink sink;
      (void)book.apply(commands[i], sink);
      events.insert(events.end(), sink.events.begin(), sink.events.end());
    }
    state = book.snapshot();
  }
  EXPECT_EQ(events, r.events);
  EXPECT_EQ(hash_state(state), r.final_state_hash);
}

// A rejected client ID is consumed, and stays consumed across a restart (spec section 09).
TYPED_TEST(Restore, ConsumedClientIdsSurviveARestart) {
  Harness<TypeParam> before;
  EXPECT_TRUE(before.send(buy(1, 3, 100, 5)).applied());
  EXPECT_TRUE(before.send(buy(1, 5, 0, 5)).rejected_with(RejectCode::InvalidPrice));
  const Snapshot s = before.snapshot();

  TypeParam after(test_config(), through_file(test_config(), s));
  VectorSink sink;
  const auto send = [&](Seq seq, const Command& c) {
    sink.events.clear();
    return after.apply(Envelope{seq, 0, c}, sink);
  };
  EXPECT_EQ(send(3, buy(1, 5, 100, 5)).reject, RejectCode::DuplicateClientOrderId)
      << "rejected ID reused";
  EXPECT_EQ(send(4, buy(1, 4, 100, 5)).reject, RejectCode::DuplicateClientOrderId);
  EXPECT_EQ(send(5, buy(1, 6, 100, 5)).status, ApplyStatus::Applied);
  // Exchange order IDs and event sequence numbers continue where they stopped.
  ASSERT_FALSE(sink.events.empty());
  EXPECT_EQ(sink.events.front().order_id, s.last_order_id + 1);
  EXPECT_EQ(sink.events.front().event_seq, s.last_event_seq + 3);
  EXPECT_EQ(send(7, cancel(1, 3)).status, ApplyStatus::SequenceError) << "seq continues too";
  EXPECT_EQ(send(6, cancel(1, 3)).status, ApplyStatus::Applied) << "restored order is indexed";
}

}  // namespace
}  // namespace lob::test
