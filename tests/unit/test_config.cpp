#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>

#include "lob/checked.hpp"
#include "lob/config.hpp"

namespace lob {
namespace {

constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
constexpr auto kMin = std::numeric_limits<std::int64_t>::min();

std::string problem(const EngineConfig& config) { return validate(config).value_or("<valid>"); }

TEST(Config, DefaultsAreValid) { EXPECT_EQ(validate(EngineConfig{}), std::nullopt); }

TEST(Config, RejectsBadPriceBand) {
  EngineConfig config;
  config.instrument.min_price = 0;
  EXPECT_EQ(problem(config), "min_price must be >= 1");
  config.instrument.min_price = 10;
  config.instrument.max_price = 9;
  EXPECT_EQ(problem(config), "max_price must be >= min_price");
}

TEST(Config, RejectsBadSymbols) {
  for (const char* symbol : {"", "SEVENTEEN_CHARS_X", "HAS SPACE", "comma,"}) {
    EngineConfig config;
    config.instrument.symbol = symbol;
    EXPECT_NE(validate(config), std::nullopt) << symbol;
  }
}

TEST(Config, RejectsConfigsWhoseFillNotionalCouldOverflow) {
  EngineConfig config;
  config.instrument.max_price = kMax / 2;
  config.instrument.max_order_qty = 3;
  EXPECT_EQ(problem(config), "max_price * max_order_qty * tick_value overflows int64");

  config.instrument.max_price = 1'000'000;
  config.instrument.max_order_qty = 1'000'000;
  config.instrument.tick_value = kMax / 1'000'000;  // the third factor overflows
  EXPECT_EQ(problem(config), "max_price * max_order_qty * tick_value overflows int64");
}

TEST(Config, RejectsConfigsWhoseLevelTotalCouldOverflow) {
  EngineConfig config;
  config.instrument.max_price = 1;
  config.instrument.max_order_qty = kMax / 1000;
  config.capacity.max_live_orders = 100'000;
  EXPECT_EQ(problem(config), "max_live_orders * max_order_qty overflows int64");
}

TEST(Config, RejectsZeroCapacities) {
  EngineConfig config;
  config.capacity.max_price_levels = 0;
  EXPECT_EQ(problem(config), "max_price_levels must be >= 1");
}

// Configurations also come from journal and snapshot headers, and engines size tables from them.
TEST(Config, CapacityHasHardUpperLimits) {
  EngineConfig config;
  config.capacity = kCapacityLimits;
  config.instrument.max_order_qty = 1000;
  EXPECT_EQ(problem(config), "<valid>") << "the limits themselves are allowed";

  config.capacity.max_live_orders = kCapacityLimits.max_live_orders + 1;
  EXPECT_EQ(problem(config), "max_live_orders must be <= 16777216");
  config.capacity = kCapacityLimits;
  config.capacity.max_price_levels = kCapacityLimits.max_price_levels + 1;
  EXPECT_EQ(problem(config), "max_price_levels must be <= 16777216");
  config.capacity = kCapacityLimits;
  config.capacity.max_participants = std::numeric_limits<std::uint32_t>::max();
  EXPECT_EQ(problem(config), "max_participants must be <= 65536");
}

TEST(Checked, DetectsOverflowAndPassesNormalValues) {
  EXPECT_EQ(checked_mul(kMax, 2), std::nullopt);
  EXPECT_EQ(checked_mul(kMin, -1), std::nullopt);
  EXPECT_EQ(checked_add(kMax, 1), std::nullopt);
  EXPECT_EQ(checked_sub(kMin, 1), std::nullopt);
  EXPECT_EQ(checked_mul(-7, 6), -42);
  EXPECT_EQ(checked_add(kMax - 1, 1), kMax);
  EXPECT_EQ(checked_sub(-5, 5), -10);
}

}  // namespace
}  // namespace lob
