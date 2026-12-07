// Checks the hand-derived golden fixtures (spec section 04, docs/semantics.md section 12) for
// internal consistency before any engine exists. In Phase 1 the reference engine must reproduce
// fixtures/expected_events.csv exactly (gate LOB-A1); these tests make sure that target is right.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#include "lob/canonical.hpp"
#include "lob/codec.hpp"

namespace lob {
namespace {

const std::filesystem::path kFixtures{LOB_FIXTURES_DIR};

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  EXPECT_TRUE(in) << "cannot open " << path;
  std::ostringstream text;
  text << in.rdbuf();
  return text.str();
}

std::vector<Envelope> golden_commands(CommandFileHeader* header = nullptr) {
  std::istringstream in(read_file(kFixtures / "golden.csv"));
  return read_all_commands(in, header);
}

std::vector<Event> golden_events() {
  std::istringstream in(read_file(kFixtures / "expected_events.csv"));
  return read_all_events(in);
}

std::map<std::string, std::uint64_t> golden_hashes() {
  std::map<std::string, std::uint64_t> hashes;
  std::istringstream in(read_file(kFixtures / "golden_hashes.txt"));
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line.front() == '#') continue;
    const auto eq = line.find('=');
    hashes[line.substr(0, eq)] = std::stoull(line.substr(eq + 1), nullptr, 16);
  }
  return hashes;
}

// Participants A..E of the spec's trace are 1..5; client IDs keep the spec's order numbers.
constexpr ParticipantId kA = 1, kB = 2, kC = 3, kD = 4, kE = 5;

NewOrder limit(ParticipantId p, ClientOrderId id, Side side, Price price, Qty qty, Tif tif) {
  return NewOrder{.participant = p,
                  .cl_id = id,
                  .side = side,
                  .type = OrderType::Limit,
                  .tif = tif,
                  .post_only = false,
                  .price = price,
                  .qty = qty};
}

std::vector<Envelope> expected_commands() {
  return {
      {1, 1000, limit(kA, 1, Side::Sell, 101, 5, Tif::Gtc)},
      {2, 2000, limit(kB, 2, Side::Sell, 101, 4, Tif::Gtc)},
      {3, 3000, limit(kC, 3, Side::Buy, 102, 7, Tif::Ioc)},
      {4, 4000, Reduce{kB, 2, 1}},
      {5, 5000, limit(kD, 4, Side::Sell, 101, 3, Tif::Gtc)},
      {6, 6000,
       Replace{.participant = kB,
               .orig_cl_id = 2,
               .new_cl_id = 5,
               .post_only = false,
               .price = 101,
               .qty = 2}},
      {7, 7000,
       NewOrder{.participant = kE,
                .cl_id = 6,
                .side = Side::Buy,
                .type = OrderType::Market,
                .tif = Tif::Ioc,
                .post_only = false,
                .price = 0,
                .qty = 4}},
  };
}

Snapshot expected_final_state() {
  Snapshot s;
  s.last_seq = 7;
  s.last_event_seq = 16;
  s.last_order_id = 6;
  s.client_id_marks = {{kA, 1}, {kB, 5}, {kC, 3}, {kD, 4}, {kE, 6}};
  s.asks = {
      LevelEntry{101, {OrderEntry{.order_id = 5, .participant = kB, .cl_id = 5, .leaves = 1}}}};
  return s;
}

// Rebuilds the resting book from the event stream alone, the way a market-data client would.
Snapshot rebuild_from_events(std::span<const Envelope> commands, std::span<const Event> events) {
  struct Resting {
    Side side;
    Price price;
    ParticipantId participant;
    ClientOrderId cl_id;
    Qty leaves;
  };
  std::map<OrderId, Resting> orders;
  std::map<Price, std::vector<OrderId>, std::greater<>> bids;
  std::map<Price, std::vector<OrderId>> asks;
  const auto remove = [&](OrderId id) {
    const Resting order = orders.at(id);
    orders.erase(id);
    auto erase_from = [&](auto& book) {
      std::erase(book.at(order.price), id);
      if (book.at(order.price).empty()) book.erase(order.price);
    };
    if (order.side == Side::Buy) {
      erase_from(bids);
    } else {
      erase_from(asks);
    }
  };

  Snapshot s;
  for (const Event& e : events) {
    switch (e.type) {
      case EventType::Ack:
        s.last_order_id = std::max(s.last_order_id, e.order_id);
        break;
      case EventType::Rested:
        orders.emplace(e.order_id, Resting{e.side, e.price, e.participant, e.cl_id, e.leaves});
        (e.side == Side::Buy ? bids[e.price] : asks[e.price]).push_back(e.order_id);
        break;
      case EventType::Trade: {
        Resting& maker = orders.at(e.other_order_id);
        EXPECT_EQ(maker.leaves - e.qty, e.other_leaves) << "event " << e.event_seq;
        maker.leaves = e.other_leaves;
        if (maker.leaves == 0) remove(e.other_order_id);
        break;
      }
      case EventType::Reduced:
        orders.at(e.order_id).leaves = e.leaves;
        break;
      case EventType::Cancelled:
      case EventType::Replaced:
        remove(e.order_id);
        break;
      case EventType::Reject:
      case EventType::Expired:
        break;
    }
    s.last_event_seq = e.event_seq;
  }

  std::map<ParticipantId, ClientOrderId> marks;
  for (const Envelope& env : commands) {
    s.last_seq = env.seq;
    if (const auto* order = std::get_if<NewOrder>(&env.command)) {
      marks[order->participant] = std::max(marks[order->participant], order->cl_id);
    } else if (const auto* replace = std::get_if<Replace>(&env.command)) {
      marks[replace->participant] = std::max(marks[replace->participant], replace->new_cl_id);
    }
  }
  for (const auto& [participant, mark] : marks) s.client_id_marks.push_back({participant, mark});

  const auto to_levels = [&orders](const auto& book) {
    std::vector<LevelEntry> levels;
    for (const auto& [price, fifo] : book) {
      LevelEntry level{price, {}};
      for (const OrderId id : fifo) {
        const Resting& o = orders.at(id);
        level.orders.push_back({id, o.participant, o.cl_id, o.leaves});
      }
      levels.push_back(std::move(level));
    }
    return levels;
  };
  s.bids = to_levels(bids);
  s.asks = to_levels(asks);
  return s;
}

TEST(GoldenFixture, CommandsEncodeTheSpecTrace) {
  CommandFileHeader header;
  EXPECT_EQ(golden_commands(&header), expected_commands());
  EXPECT_EQ(header.instrument.symbol, "GOLDEN");
  EXPECT_EQ(header.instrument.min_price, 1);
  EXPECT_EQ(header.instrument.max_price, 10'000);
}

TEST(GoldenFixture, FilesAreInCanonicalForm) {
  CommandFileHeader header;
  const auto commands = golden_commands(&header);
  std::ostringstream command_text;
  write_command_header(command_text, header);
  for (const Envelope& env : commands) write_command(command_text, env);
  EXPECT_EQ(command_text.str(), read_file(kFixtures / "golden.csv"));

  std::ostringstream event_text;
  write_event_header(event_text);
  for (const Event& e : golden_events()) write_event(event_text, e);
  EXPECT_EQ(event_text.str(), read_file(kFixtures / "expected_events.csv"));
}

TEST(GoldenFixture, EventStreamFollowsTheReportOrderingRules) {
  const auto commands = golden_commands();
  const auto events = golden_events();
  ASSERT_EQ(events.size(), 16U);

  OrderId next_order_id = 1;
  std::size_t i = 0;
  for (const Envelope& env : commands) {
    // Every command produces a contiguous, non-empty run of events tagged with its kind.
    ASSERT_LT(i, events.size());
    const std::size_t first = i;
    while (i < events.size() && events[i].cmd_seq == env.seq) {
      EXPECT_EQ(events[i].event_seq, i + 1) << "event sequence must be contiguous from 1";
      EXPECT_EQ(events[i].cmd, kind_of(env.command));
      if (events[i].type == EventType::Ack) {
        EXPECT_EQ(events[i].order_id, next_order_id++) << "exchange IDs are assigned in ACK order";
      }
      ++i;
    }
    ASSERT_GT(i, first) << "command " << env.seq << " produced no events";

    const EventType opener = events[first].type;
    switch (kind_of(env.command)) {
      case CommandKind::New:
        EXPECT_TRUE(opener == EventType::Ack || opener == EventType::Reject);
        break;
      case CommandKind::Replace:
        EXPECT_TRUE(opener == EventType::Replaced || opener == EventType::Reject);
        if (opener == EventType::Replaced) {
          EXPECT_EQ(events[first + 1].type, EventType::Ack);
        }
        break;
      case CommandKind::Reduce:
        EXPECT_TRUE(opener == EventType::Reduced || opener == EventType::Cancelled ||
                    opener == EventType::Reject);
        break;
      case CommandKind::Cancel:
        EXPECT_TRUE(opener == EventType::Cancelled || opener == EventType::Reject);
        break;
    }
    // After an ACK: trades, then at most one RESTED or EXPIRED, which must come last.
    for (std::size_t k = first; k < i; ++k) {
      const EventType t = events[k].type;
      if (t == EventType::Rested || t == EventType::Expired) {
        EXPECT_EQ(k, i - 1);
      }
    }
  }
  EXPECT_EQ(i, events.size()) << "events reference commands that do not exist";
}

TEST(GoldenFixture, QuantityIsConservedForEveryOrder) {
  const auto events = golden_events();
  const Snapshot final_state = expected_final_state();
  std::map<OrderId, Qty> accepted, filled, removed, resting;
  for (const Event& e : events) {
    switch (e.type) {
      case EventType::Ack:
        accepted[e.order_id] += e.qty;
        break;
      case EventType::Trade:
        filled[e.order_id] += e.qty;        // taker
        filled[e.other_order_id] += e.qty;  // maker
        break;
      case EventType::Reduced:
      case EventType::Cancelled:
      case EventType::Replaced:
      case EventType::Expired:
        removed[e.order_id] += e.qty;
        break;
      case EventType::Rested:
      case EventType::Reject:
        break;
    }
  }
  for (const auto& side : {final_state.bids, final_state.asks}) {
    for (const auto& level : side) {
      for (const auto& order : level.orders) resting[order.order_id] += order.leaves;
    }
  }
  for (const auto& [id, qty] : accepted) {
    EXPECT_EQ(qty, filled[id] + removed[id] + resting[id]) << "order " << id;
  }
}

TEST(GoldenFixture, BookRebuiltFromEventsMatchesTheExpectedFinalState) {
  EXPECT_EQ(rebuild_from_events(golden_commands(), golden_events()), expected_final_state());
}

TEST(GoldenFixture, CanonicalHashesMatchThePinnedValues) {
  const auto pinned = golden_hashes();
  EXPECT_EQ(hash_commands(golden_commands()), pinned.at("commands"));
  EXPECT_EQ(hash_events(golden_events()), pinned.at("events"));
  EXPECT_EQ(hash_state(expected_final_state()), pinned.at("final_state"));
}

}  // namespace
}  // namespace lob
