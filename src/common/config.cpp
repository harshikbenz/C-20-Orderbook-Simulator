#include "lob/config.hpp"

#include <algorithm>
#include <optional>
#include <string>

#include "lob/checked.hpp"

namespace lob {
namespace {

bool valid_symbol(const std::string& symbol) {
  if (symbol.empty() || symbol.size() > 16) return false;
  return std::ranges::all_of(symbol, [](char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '.' || c == '-';
  });
}

}  // namespace

std::optional<std::string> validate(const EngineConfig& config) {
  const InstrumentConfig& inst = config.instrument;
  const Capacity& cap = config.capacity;

  if (!valid_symbol(inst.symbol)) return "symbol must be 1-16 characters of [A-Za-z0-9_.-]";
  if (inst.min_price < 1) return "min_price must be >= 1";
  if (inst.max_price < inst.min_price) return "max_price must be >= min_price";
  if (inst.max_order_qty < 1) return "max_order_qty must be >= 1";
  if (inst.tick_value < 1) return "tick_value must be >= 1";
  if (inst.lot_multiplier < 1) return "lot_multiplier must be >= 1";
  if (cap.max_live_orders < 1) return "max_live_orders must be >= 1";
  if (cap.max_price_levels < 1) return "max_price_levels must be >= 1";
  if (cap.max_participants < 1) return "max_participants must be >= 1";
  if (cap.max_live_orders > kCapacityLimits.max_live_orders) {
    return "max_live_orders must be <= " + std::to_string(kCapacityLimits.max_live_orders);
  }
  if (cap.max_price_levels > kCapacityLimits.max_price_levels) {
    return "max_price_levels must be <= " + std::to_string(kCapacityLimits.max_price_levels);
  }
  if (cap.max_participants > kCapacityLimits.max_participants) {
    return "max_participants must be <= " + std::to_string(kCapacityLimits.max_participants);
  }

  // Largest possible fill notional: price <= max_price and fill qty <= max_order_qty.
  const auto price_qty = checked_mul(inst.max_price, inst.max_order_qty);
  if (!price_qty || !checked_mul(*price_qty, inst.tick_value)) {
    return "max_price * max_order_qty * tick_value overflows int64";
  }
  // Largest possible level (or side) total: every live order at one price, each at max size.
  if (!checked_mul(static_cast<std::int64_t>(cap.max_live_orders), inst.max_order_qty)) {
    return "max_live_orders * max_order_qty overflows int64";
  }
  return std::nullopt;
}

}  // namespace lob
