#pragma once

// Instrument rules and capacity bounds. validate() proves, once at startup, that no fill notional
// or level total can overflow int64, so the matching path only needs per-order range checks, and
// that capacity stays within kCapacityLimits, so no configuration can demand unbounded memory.

#include <cstdint>
#include <optional>
#include <string>

#include "lob/types.hpp"

namespace lob {

struct InstrumentConfig {
  std::string symbol{"SYNTH"};
  Price min_price{1};  // price band, inclusive; limit prices outside it are rejected
  Price max_price{1'000'000};
  Qty max_order_qty{1'000'000};
  std::int64_t tick_value{1};      // currency subunits per (1 tick x 1 lot); used for notional
  std::int64_t lot_multiplier{1};  // units per lot; metadata only, not used in arithmetic
  friend bool operator==(const InstrumentConfig&, const InstrumentConfig&) = default;
};

struct Capacity {
  std::uint32_t max_live_orders{100'000};  // resting orders, both sides
  std::uint32_t max_price_levels{10'000};  // non-empty price levels, both sides
  std::uint32_t max_participants{1'024};   // valid participant IDs are 1..max_participants
  friend bool operator==(const Capacity&, const Capacity&) = default;
};

// Hard upper bounds on every Capacity field. Configurations also arrive inside journal and
// snapshot files, and engines size their tables from them, so without a ceiling a hostile header
// could ask for terabytes. The limits are far above any workload this project runs (the largest
// benchmark book holds 100,000 orders).
inline constexpr Capacity kCapacityLimits{
    .max_live_orders = 1U << 24U, .max_price_levels = 1U << 24U, .max_participants = 1U << 16U};

struct EngineConfig {
  InstrumentConfig instrument;
  Capacity capacity;
  friend bool operator==(const EngineConfig&, const EngineConfig&) = default;
};

// Returns a description of the first problem, or nullopt if the config is usable.
[[nodiscard]] std::optional<std::string> validate(const EngineConfig& config);

}  // namespace lob
