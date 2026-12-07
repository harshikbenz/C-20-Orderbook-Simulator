// The pooled engine's building blocks on their own: the order pool (slots, free list, generation-
// checked handles) and the open-addressed ID index (checked against std::map).

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "lob/pooled/id_index.hpp"
#include "lob/pooled/order_pool.hpp"
#include "lob/pooled_book.hpp"
#include "lob/rng.hpp"
#include "support/harness.hpp"

namespace lob::pooled {
namespace {

TEST(OrderPool, HandsOutEverySlotOnceThenRunsOut) {
  OrderPool pool(3);
  std::vector<Handle> handles;
  for (SlotIndex i = 0; i < 3; ++i) {
    const std::optional<Handle> h = pool.acquire();
    ASSERT_TRUE(h.has_value());
    EXPECT_EQ(h->slot, i);
    EXPECT_EQ(h->generation, 0U);
    handles.push_back(*h);
  }
  EXPECT_EQ(pool.live(), 3U);
  EXPECT_FALSE(pool.acquire().has_value()) << "a full pool must refuse, not grow";
  EXPECT_TRUE(pool.free_list_consistent());
}

// Spec review question: "Can a stale pool handle cancel a different order?" No: releasing a slot
// bumps its generation, so the old handle stops resolving even after the slot is reused.
TEST(OrderPool, AStaleHandleNeverResolvesToTheSlotsNextOrder) {
  OrderPool pool(2);
  const Handle first = *pool.acquire();
  pool[first.slot].order_id = 1;
  pool.release(first.slot);
  EXPECT_EQ(pool.get(first), nullptr) << "released";

  const Handle reused = *pool.acquire();
  ASSERT_EQ(reused.slot, first.slot) << "free slots are reused last-in, first-out";
  EXPECT_EQ(reused.generation, first.generation + 1);
  pool[reused.slot].order_id = 2;
  EXPECT_EQ(pool.get(first), nullptr) << "the old handle must not reach the new order";
  ASSERT_NE(pool.get(reused), nullptr);
  EXPECT_EQ(pool.get(reused)->order_id, 2U);
  EXPECT_EQ(pool.get(Handle{7, 0}), nullptr) << "out of range";
  EXPECT_EQ(pool.get(Handle{}), nullptr) << "default handle";
}

TEST(OrderPool, FreeListStaysConsistentUnderRandomUse) {
  OrderPool pool(64);
  Xoshiro256ss rng(7);
  std::vector<Handle> live;
  for (int step = 0; step < 20'000; ++step) {
    if (!live.empty() && (live.size() == 64 || bernoulli(rng, 1, 2))) {
      const std::size_t i = uniform_below(rng, live.size());
      pool.release(live[i].slot);
      EXPECT_EQ(pool.get(live[i]), nullptr);
      live.erase(live.begin() + static_cast<std::ptrdiff_t>(i));
    } else {
      const std::optional<Handle> h = pool.acquire();
      ASSERT_TRUE(h.has_value());
      live.push_back(*h);
    }
    ASSERT_EQ(pool.live(), live.size());
  }
  EXPECT_TRUE(pool.free_list_consistent());
  for (const Handle h : live) EXPECT_NE(pool.get(h), nullptr);
}

TEST(IdIndex, TableIsAPowerOfTwoAtLeastTwiceTheEntries) {
  EXPECT_EQ(IdIndex(1).table_size(), 8U);
  EXPECT_EQ(IdIndex(4).table_size(), 8U);
  EXPECT_EQ(IdIndex(5).table_size(), 16U);
  EXPECT_EQ(IdIndex(100'000).table_size(), 262'144U);
}

// Random inserts and erases against std::map, in a table of 8 slots holding up to 4 keys, so probe
// runs wrap around the end of the table and every erase exercises the backward shift.
TEST(IdIndex, MatchesStdMapUnderRandomInsertsAndErases) {
  for (const std::uint32_t max_entries : {4U, 13U, 100U}) {
    IdIndex index(max_entries);
    std::map<std::pair<ParticipantId, ClientOrderId>, Handle> model;
    Xoshiro256ss rng(max_entries);
    const auto key = [&] {
      return std::pair{static_cast<ParticipantId>(uniform_int(rng, 1, 3)),
                       static_cast<ClientOrderId>(uniform_int(rng, 1, 3 * max_entries))};
    };
    for (std::uint32_t step = 0; step < 50'000; ++step) {
      const auto [p, id] = key();
      if (model.contains({p, id})) {
        EXPECT_TRUE(index.erase(p, id));
        model.erase({p, id});
      } else if (model.size() < max_entries) {
        const Handle h{step, step * 3};
        index.insert(p, id, h);
        model[{p, id}] = h;
      } else {
        EXPECT_FALSE(index.erase(p, id)) << "absent key";
      }
      ASSERT_EQ(index.size(), model.size());
      if (step % 97 == 0) {
        // Every key in the key space: present ones map to their handle, absent ones are absent.
        for (ParticipantId q = 1; q <= 3; ++q) {
          for (ClientOrderId c = 1; c <= 3 * max_entries; ++c) {
            const auto it = model.find({q, c});
            const std::optional<Handle> found = index.find(q, c);
            if (it == model.end()) {
              ASSERT_FALSE(found.has_value()) << q << "/" << c << " at step " << step;
            } else {
              ASSERT_TRUE(found.has_value()) << q << "/" << c << " at step " << step;
              ASSERT_EQ(*found, it->second);
            }
          }
        }
      }
    }
  }
}

// Heavy churn (half the keys erased and re-inserted 50 times) keeps every key findable and the
// probe runs as short as in a table built fresh with the same keys.
TEST(IdIndex, ChurnKeepsTheTableCorrectAndCompact) {
  IdIndex index(1000);
  for (ClientOrderId id = 1; id <= 1000; ++id) index.insert(1, id, Handle{0, 0});
  for (int round = 0; round < 50; ++round) {
    for (ClientOrderId id = 1; id <= 1000; id += 2) EXPECT_TRUE(index.erase(1, id));
    for (ClientOrderId id = 1; id <= 1000; id += 2) index.insert(1, id, Handle{0, 0});
  }
  IdIndex fresh(1000);
  for (ClientOrderId id = 1; id <= 1000; ++id) fresh.insert(1, id, Handle{0, 0});
  EXPECT_EQ(index.size(), 1000U);
  EXPECT_LE(index.longest_probe(), fresh.longest_probe() + 8)
      << "probe runs must not grow with churn";
  for (ClientOrderId id = 1; id <= 1000; ++id) EXPECT_TRUE(index.find(1, id).has_value());
  EXPECT_FALSE(index.find(1, 1001).has_value());
}

// The same question at the level of the book: an order's slot is reused by the next order, and
// the cancelled order's ID still names nothing.
TEST(PooledBook, ACancelledOrdersIdCannotReachTheOrderReusingItsSlot) {
  test::Harness<PooledBook> h(test::test_config(Capacity{.max_live_orders = 1}));
  ASSERT_TRUE(h.send(test::sell(1, 1, 100, 5)).applied());
  ASSERT_TRUE(h.send(test::cancel(1, 1)).applied());
  ASSERT_TRUE(h.send(test::sell(1, 2, 100, 7)).applied()) << "reuses the only slot";
  EXPECT_TRUE(h.send(test::cancel(1, 1)).rejected_with(RejectCode::UnknownOrder));
  EXPECT_TRUE(h.send(test::reduce(1, 1, 1)).rejected_with(RejectCode::UnknownOrder));
  EXPECT_EQ(test::asks(h), "100{1/2x7}");
}

}  // namespace
}  // namespace lob::pooled
