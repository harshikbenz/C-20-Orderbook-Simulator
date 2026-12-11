// The level stores on their own: the tick bitmap (checked against std::set), and both stores
// (SortedLevels, TickLevels) checked against a std::map model of each side under random use.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "lob/config.hpp"
#include "lob/ladder_book.hpp"
#include "lob/pooled/level.hpp"
#include "lob/pooled/sorted_levels.hpp"
#include "lob/pooled/tick_bitmap.hpp"
#include "lob/pooled/tick_levels.hpp"
#include "lob/rng.hpp"
#include "support/harness.hpp"

namespace lob::pooled {
namespace {

// ---- TickBitmap --------------------------------------------------------------------------------

std::size_t model_prev(const std::set<std::size_t>& bits, std::size_t i) {
  const auto it = bits.upper_bound(i);
  return it == bits.begin() ? TickBitmap::npos : *std::prev(it);
}

std::size_t model_next(const std::set<std::size_t>& bits, std::size_t i) {
  const auto it = bits.lower_bound(i);
  return it == bits.end() ? TickBitmap::npos : *it;
}

// Sizes around word and layer boundaries; 300,000 positions need four layers.
TEST(TickBitmap, MatchesStdSetUnderRandomSetsClearsAndSearches) {
  for (const std::size_t size : {1U, 2U, 63U, 64U, 65U, 4095U, 4096U, 4097U, 262'145U, 300'000U}) {
    SCOPED_TRACE("size " + std::to_string(size));
    TickBitmap bitmap(size);
    std::set<std::size_t> model;
    Xoshiro256ss rng(size);
    // Few positions in play for large sizes, so the searches cross many empty words and layers.
    const std::size_t spread = size < 5'000 ? size : 40;
    for (int step = 0; step < 4'000; ++step) {
      const std::size_t i = bernoulli(rng, 1, 2) ? uniform_below(rng, size)
                                                 : uniform_below(rng, spread) * (size / spread);
      if (bernoulli(rng, 1, 2)) {
        bitmap.set(i);
        model.insert(i);
      } else {
        bitmap.clear(i);
        model.erase(i);
      }
      const std::size_t q = uniform_below(rng, size);
      ASSERT_EQ(bitmap.test(q), model.contains(q)) << "test " << q;
      ASSERT_EQ(bitmap.find_prev(q), model_prev(model, q)) << "find_prev " << q;
      ASSERT_EQ(bitmap.find_next(q), model_next(model, q)) << "find_next " << q;
      ASSERT_EQ(bitmap.find_prev(size - 1), model_prev(model, size - 1));
      ASSERT_EQ(bitmap.find_next(0), model_next(model, 0));
    }
    ASSERT_EQ(bitmap.check(), std::nullopt);
  }
}

TEST(TickBitmap, EdgesOfTheRange) {
  TickBitmap bitmap(130);
  EXPECT_EQ(bitmap.find_prev(129), TickBitmap::npos);
  EXPECT_EQ(bitmap.find_next(0), TickBitmap::npos);
  bitmap.set(0);
  bitmap.set(129);
  EXPECT_EQ(bitmap.find_prev(0), 0U);
  EXPECT_EQ(bitmap.find_next(129), 129U);
  EXPECT_EQ(bitmap.find_next(1), 129U);
  EXPECT_EQ(bitmap.find_prev(128), 0U);
  EXPECT_EQ(bitmap.find_next(130), TickBitmap::npos) << "past the end is allowed and empty";
  EXPECT_EQ(bitmap.find_next(TickBitmap::npos), TickBitmap::npos);
  bitmap.clear(0);
  bitmap.clear(0);  // clearing a clear bit changes nothing
  EXPECT_EQ(bitmap.find_prev(128), TickBitmap::npos);
  EXPECT_EQ(bitmap.check(), std::nullopt);
}

// Summaries are cleared again when the last bit of a word goes, not only set.
TEST(TickBitmap, SummariesFollowTheWordsTheyDescribe) {
  TickBitmap bitmap(64 * 64 * 3);
  for (std::size_t i = 0; i < bitmap.size(); i += 97) bitmap.set(i);
  ASSERT_EQ(bitmap.check(), std::nullopt);
  for (std::size_t i = 0; i < bitmap.size(); i += 97) bitmap.clear(i);
  ASSERT_EQ(bitmap.check(), std::nullopt);
  EXPECT_EQ(bitmap.find_next(0), TickBitmap::npos);
  EXPECT_EQ(bitmap.find_prev(bitmap.size() - 1), TickBitmap::npos);
}

// ---- both level stores against a model ---------------------------------------------------------

EngineConfig store_config() {
  EngineConfig config = test::test_config(Capacity{.max_price_levels = 40});
  config.instrument.min_price = 50;
  config.instrument.max_price = 250;
  return config;
}

template <class Store>
class LevelStores : public ::testing::Test {};
using Stores = ::testing::Types<SortedLevels, TickLevels>;
TYPED_TEST_SUITE(LevelStores, Stores);

// The model: one map per side from price to level ID, and the walk order a side must have.
struct Model {
  std::map<Price, LevelId, std::greater<>> bids;  // best (highest) first
  std::map<Price, LevelId> asks;                  // best (lowest) first

  [[nodiscard]] std::vector<Price> walk(Side side) const {
    std::vector<Price> prices;
    if (side == Side::Buy) {
      for (const auto& level : bids) prices.push_back(level.first);
    } else {
      for (const auto& level : asks) prices.push_back(level.first);
    }
    return prices;
  }
};

template <class Store>
std::vector<Price> walk(const Store& store, Side side) {
  std::vector<Price> prices;
  for (LevelId id = store.best(side); id != kNoLevel; id = store.next_worse(id)) {
    prices.push_back(store.price(id));
    if (prices.size() > 1'000) break;  // a broken next_worse must fail, not hang
  }
  return prices;
}

TYPED_TEST(LevelStores, MatchStdMapUnderRandomAddsAndRemoves) {
  const EngineConfig config = store_config();
  TypeParam store(config);
  Model model;
  Xoshiro256ss rng(11);
  for (int step = 0; step < 20'000; ++step) {
    // Bids below 150, asks at or above it, as in an uncrossed book.
    const Side side = bernoulli(rng, 1, 2) ? Side::Buy : Side::Sell;
    const Price price = side == Side::Buy ? uniform_int(rng, 50, 149) : uniform_int(rng, 150, 250);
    const LevelId found = store.find(side, price);
    const bool present =
        side == Side::Buy ? model.bids.contains(price) : model.asks.contains(price);
    ASSERT_EQ(found != kNoLevel, present) << "find " << price;
    ASSERT_EQ(store.find(opposite(side), price), kNoLevel) << "never on both sides";
    if (present) {
      ASSERT_EQ(store.price(found), price);
      ASSERT_EQ(store[found].side, side);
      store.remove(found);
      if (side == Side::Buy) {
        model.bids.erase(price);
      } else {
        model.asks.erase(price);
      }
    } else if (store.size() < config.capacity.max_price_levels) {
      const LevelId id = store.add(side, price);
      EXPECT_EQ(store[id].count, 0U);
      EXPECT_EQ(store[id].head, kNoSlot);
      if (side == Side::Buy) {
        model.bids[price] = id;
      } else {
        model.asks[price] = id;
      }
    }
    ASSERT_EQ(store.size(), model.bids.size() + model.asks.size());
    if (step % 97 == 0) {
      ASSERT_EQ(walk(store, Side::Buy), model.walk(Side::Buy));
      ASSERT_EQ(walk(store, Side::Sell), model.walk(Side::Sell));
      ASSERT_EQ(store.check(), std::nullopt);
    }
  }
}

// A level removed and added again starts empty, whatever it held before.
TYPED_TEST(LevelStores, AReusedLevelStartsEmpty) {
  TypeParam store(store_config());
  LevelId id = store.add(Side::Buy, 100);
  store[id].count = 3;
  store[id].total = 30;
  store[id].head = 7;
  store.remove(id);
  EXPECT_EQ(store.find(Side::Buy, 100), kNoLevel);
  id = store.add(Side::Buy, 100);
  EXPECT_EQ(store[id].count, 0U);
  EXPECT_EQ(store[id].total, 0);
  EXPECT_EQ(store[id].head, kNoSlot);
  EXPECT_EQ(store.check(), std::nullopt);
}

TYPED_TEST(LevelStores, PricesOutsideTheBandAreNeverFound) {
  TypeParam store(store_config());
  (void)store.add(Side::Buy, 50);
  (void)store.add(Side::Sell, 250);
  EXPECT_EQ(store.find(Side::Buy, 49), kNoLevel);
  EXPECT_EQ(store.find(Side::Sell, 251), kNoLevel);
  EXPECT_EQ(store.find(Side::Buy, 0), kNoLevel);
  EXPECT_NE(store.find(Side::Buy, 50), kNoLevel);
  EXPECT_NE(store.find(Side::Sell, 250), kNoLevel);
}

// ---- the ladder's price band limit -------------------------------------------------------------

TEST(TickLevels, RefusesABandWiderThanItsLimit) {
  EngineConfig config = test::test_config();
  config.instrument.min_price = 1;
  config.instrument.max_price = static_cast<Price>(TickLevels::kMaxTicks);
  EXPECT_EQ(TickLevels::unsupported(config), std::nullopt);
  config.instrument.max_price += 1;
  ASSERT_NE(TickLevels::unsupported(config), std::nullopt);
  EXPECT_NE(TickLevels::unsupported(config)->find("4194305 ticks"), std::string::npos);
  EXPECT_THROW((void)LadderBook(config), std::invalid_argument);
  // The band's position does not matter, only its width.
  config.instrument.min_price = 1'000'000'000;
  config.instrument.max_price = 1'000'000'000 + 999;
  EXPECT_EQ(TickLevels::unsupported(config), std::nullopt);
}

}  // namespace
}  // namespace lob::pooled
