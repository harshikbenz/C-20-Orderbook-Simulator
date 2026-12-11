// The differential runner and shrinker (gate LOB-A3 tooling). The full A3 run (100 seeds x 10,000
// commands) is the lob_diff_a3 ctest; these tests check that the runner finds and shrinks planted
// bugs, so that a clean A3 run means something.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "lob/book.hpp"
#include "lob/codec.hpp"
#include "lob/commands.hpp"
#include "lob/differential.hpp"
#include "lob/ladder_book.hpp"
#include "lob/pooled_book.hpp"
#include "lob/stream_generator.hpp"

namespace lob {
namespace {

std::vector<Envelope> golden_commands(EngineConfig& config) {
  std::ifstream in(std::string(LOB_FIXTURES_DIR) + "/golden.csv", std::ios::binary);
  CommandReader reader(in);
  config = EngineConfig{reader.header().instrument, Capacity{}};
  std::vector<Envelope> commands;
  while (auto e = reader.next()) commands.push_back(*e);
  return commands;
}

// A pooled engine with one planted bug.
enum class Bug : std::uint8_t {
  ReduceToOneIsReduceToTwo,  // changes events: a reduce to 1 lot is applied as a reduce to 2
  ThirdOrderJumpsTheQueue,   // changes only the snapshot: it shows a level's 3rd order first
};

template <Bug kBug>
class BuggyBook {
 public:
  static constexpr std::string_view kName = "buggy";
  explicit BuggyBook(EngineConfig config) : book_(std::move(config)) {}
  BuggyBook(EngineConfig config, const Snapshot& snapshot) : book_(std::move(config), snapshot) {}

  template <EventSink S>
  ApplyResult apply(const Envelope& envelope, S& sink) {
    if constexpr (kBug == Bug::ReduceToOneIsReduceToTwo) {
      if (const auto* r = std::get_if<Reduce>(&envelope.command);
          r != nullptr && r->new_leaves == 1) {
        Envelope changed = envelope;
        std::get<Reduce>(changed.command).new_leaves = 2;
        return book_.apply(changed, sink);
      }
    }
    return book_.apply(envelope, sink);
  }
  [[nodiscard]] TopOfBook top() const { return book_.top(); }
  [[nodiscard]] Snapshot snapshot() const {
    Snapshot s = book_.snapshot();
    if constexpr (kBug == Bug::ThirdOrderJumpsTheQueue) {
      for (auto* side : {&s.bids, &s.asks}) {
        for (LevelEntry& level : *side) {
          if (level.orders.size() >= 3)
            std::rotate(level.orders.begin(), level.orders.begin() + 2, level.orders.begin() + 3);
        }
      }
    }
    return s;
  }
  [[nodiscard]] std::size_t live_orders() const { return book_.live_orders(); }

 private:
  PooledBook book_;
};

TEST(Differential, GoldenTraceIsIdentical) {
  EngineConfig config;
  const std::vector<Envelope> commands = golden_commands(config);
  const DiffResult r = diff_commands<PooledBook, LadderBook>(config, commands);
  EXPECT_FALSE(r.divergence.has_value()) << r.divergence->what;
  EXPECT_EQ(r.stats.commands, 7U);
  EXPECT_EQ(r.stats.events, 16U);
  EXPECT_EQ(r.stats.events_hash, 0x604429af083dd9eaULL);
  EXPECT_EQ(r.stats.state_hash, 0x57df9149cfe63eb2ULL);
}

TEST(Differential, GeneratedStreamsAreIdenticalOnEveryWorkload) {
  for (const Workload& workload : standard_workloads()) {
    for (std::uint64_t seed = 1; seed <= 3; ++seed) {
      const DiffResult r = diff_generated<PooledBook, LadderBook>(workload, seed, 2'000);
      ASSERT_FALSE(r.divergence.has_value()) << workload.name << " seed " << seed << " seq "
                                             << r.divergence->seq << ": " << r.divergence->what;
      EXPECT_EQ(r.stats.commands, 2'000U);
      EXPECT_GT(r.stats.trades, 100U) << workload.name;
    }
  }
}

TEST(Differential, ShrinkListIsOneMinimal) {
  std::vector<int> items(100);
  for (int i = 0; i < 100; ++i) items[static_cast<std::size_t>(i)] = i;
  const auto has = [](const std::vector<int>& v, int x) {
    return std::find(v.begin(), v.end(), x) != v.end();
  };
  std::uint64_t tests = 0;
  const std::vector<int> pair = shrink_list(
      items, [&](const std::vector<int>& v) { return has(v, 37) && has(v, 81); }, 100'000, &tests);
  EXPECT_EQ(pair, (std::vector<int>{37, 81}));
  EXPECT_LT(tests, 200U) << "ddmin should need far fewer tests than subsets";

  // Order matters: any multiple of 10 that comes after a 5.
  const auto ordered = [](const std::vector<int>& v) {
    const auto five = std::find(v.begin(), v.end(), 5);
    return five != v.end() &&
           std::any_of(five, v.end(), [](int x) { return x > 0 && x % 10 == 0; });
  };
  const std::vector<int> two = shrink_list(items, ordered);
  ASSERT_EQ(two.size(), 2U);
  EXPECT_EQ(two[0], 5);
  EXPECT_TRUE(ordered(two));
}

// Removing any one command from a shrunk list must make the engines agree again.
template <OrderBook Candidate>
void expect_one_minimal(const EngineConfig& config, const std::vector<Envelope>& shrunk) {
  ASSERT_TRUE(diff_commands<Candidate>(config, shrunk).divergence.has_value());
  for (std::size_t i = 0; i < shrunk.size(); ++i) {
    std::vector<Envelope> fewer = shrunk;
    fewer.erase(fewer.begin() + static_cast<std::ptrdiff_t>(i));
    EXPECT_FALSE(diff_commands<Candidate>(config, renumbered(fewer)).divergence.has_value())
        << "command " << i + 1 << " is not needed";
  }
}

TEST(Differential, FindsAndShrinksABugThatChangesEvents) {
  using Book = BuggyBook<Bug::ReduceToOneIsReduceToTwo>;
  const Workload& tight = standard_workloads()[0];
  const DiffResult r = diff_generated<Book>(tight, 1, 10'000);
  ASSERT_TRUE(r.divergence.has_value()) << "the planted bug was not found";
  EXPECT_EQ(r.divergence->engine, "buggy");
  EXPECT_NE(r.divergence->what.find("differs"), std::string::npos) << r.divergence->what;

  const EngineConfig config = stream_config(tight.shape, tight.capacity);
  const std::vector<Envelope> shrunk = shrink_commands<Book>(config, r.commands);
  // The essence of the bug: an order rests, then is reduced to 1 lot.
  ASSERT_EQ(shrunk.size(), 2U) << "shrunk from " << r.commands.size() << " commands";
  EXPECT_TRUE(std::holds_alternative<NewOrder>(shrunk[0].command));
  ASSERT_TRUE(std::holds_alternative<Reduce>(shrunk[1].command));
  EXPECT_EQ(std::get<Reduce>(shrunk[1].command).new_leaves, 1);
  EXPECT_EQ(shrunk[0].seq, 1U);
  EXPECT_EQ(shrunk[1].seq, 2U);
  expect_one_minimal<Book>(config, shrunk);
}

TEST(Differential, FindsAndShrinksABugVisibleOnlyInTheSnapshot) {
  using Book = BuggyBook<Bug::ThirdOrderJumpsTheQueue>;
  const Workload& deep = standard_workloads()[2];
  const DiffResult r = diff_generated<Book>(deep, 1, 10'000);
  ASSERT_TRUE(r.divergence.has_value()) << "the planted bug was not found";
  EXPECT_NE(r.divergence->what.find("snapshot"), std::string::npos) << r.divergence->what;

  const EngineConfig config = stream_config(deep.shape, deep.capacity);
  const std::vector<Envelope> shrunk = shrink_commands<Book>(config, r.commands);
  // Three orders resting at one price is the smallest book that shows the bug.
  ASSERT_EQ(shrunk.size(), 3U) << "shrunk from " << r.commands.size() << " commands";
  expect_one_minimal<Book>(config, shrunk);
}

// Several candidates run in lockstep; the report names the one that differs, wherever it is in
// the list, and the others keep agreeing with the reference up to that command.
TEST(Differential, NamesTheCandidateThatDiffers) {
  using Book = BuggyBook<Bug::ReduceToOneIsReduceToTwo>;
  const Workload& tight = standard_workloads()[0];
  const DiffResult alone = diff_generated<Book>(tight, 1, 10'000);
  ASSERT_TRUE(alone.divergence.has_value());
  for (const DiffResult& r : {diff_generated<PooledBook, Book>(tight, 1, 10'000),
                              diff_generated<Book, LadderBook>(tight, 1, 10'000),
                              diff_generated<PooledBook, LadderBook, Book>(tight, 1, 10'000)}) {
    ASSERT_TRUE(r.divergence.has_value());
    EXPECT_EQ(r.divergence->engine, "buggy");
    EXPECT_EQ(r.divergence->seq, alone.divergence->seq);
    EXPECT_NE(r.divergence->what.find("buggy"), std::string::npos) << r.divergence->what;
  }
}

TEST(Differential, DescriptionsShowBothSides) {
  Event a;
  a.event_seq = 1;
  a.type = EventType::Ack;
  Event b = a;
  b.qty = 5;
  const std::vector<Event> one{a};
  const std::vector<Event> other{b};
  const std::optional<std::string> d = describe_event_difference(one, other, "pooled");
  ASSERT_TRUE(d.has_value());
  EXPECT_NE(d->find("reference " + format_event_row(a)), std::string::npos) << *d;
  EXPECT_NE(d->find("pooled " + format_event_row(b)), std::string::npos) << *d;
  EXPECT_FALSE(describe_event_difference(one, one, "pooled").has_value());

  const std::optional<std::string> extra = describe_event_difference(one, {}, "pooled");
  ASSERT_TRUE(extra.has_value());
  EXPECT_NE(extra->find("the reference emitted 1 events, pooled 0"), std::string::npos) << *extra;
}

}  // namespace
}  // namespace lob
