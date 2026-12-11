#include "lob/sim/config.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "lob/config.hpp"

namespace lob::sim {

namespace {

// Times stay below about 11.5 days of virtual nanoseconds, so a time plus any delay plus the
// drain never overflows.
constexpr TimeNs kMaxTime = 1'000'000'000'000'000;
constexpr TimeNs kMaxDelay = 1'000'000'000'000;
constexpr std::int64_t kMaxCount = 1'000'000;
constexpr Price kMaxSimPrice = 1'000'000'000;  // quote arithmetic works in 1/2000 tick

}  // namespace

std::optional<std::string> validate(const Latency& latency, std::string_view who_view) {
  const std::string who(who_view);
  if (latency.order_ns < 1 || latency.order_ns > kMaxDelay) {
    return who + ".order_ns must be in 1.." + std::to_string(kMaxDelay);
  }
  if (latency.market_data_ns < 0 || latency.market_data_ns > kMaxDelay) {
    return who + ".market_data_ns must be in 0.." + std::to_string(kMaxDelay);
  }
  if (latency.report_ns < 0 || latency.report_ns > kMaxDelay) {
    return who + ".report_ns must be in 0.." + std::to_string(kMaxDelay);
  }
  if (latency.jitter_ns < 0 || latency.jitter_ns > kMaxDelay) {
    return who + ".jitter_ns must be in 0.." + std::to_string(kMaxDelay);
  }
  return std::nullopt;
}

namespace {

bool in(std::int64_t value, std::int64_t lo, std::int64_t hi) { return value >= lo && value <= hi; }

}  // namespace

EngineConfig default_sim_engine() {
  EngineConfig config;
  config.instrument.symbol = "SIM";
  config.instrument.min_price = 1;
  config.instrument.max_price = 20'000;
  config.instrument.max_order_qty = 1'000;
  config.capacity.max_live_orders = 10'000;
  config.capacity.max_price_levels = 10'000;
  config.capacity.max_participants = 64;
  return config;
}

std::uint32_t participant_count(const SimConfig& config) noexcept {
  return 1 + config.background.participants + config.informed.participants +
         (config.invalid.interval_ns > 0 ? 1U : 0U);
}

FairBounds fair_bounds(const SimConfig& config) noexcept {
  const Price margin = std::max(config.background.spread_ticks + config.background.depth_ticks,
                                config.informed.threshold_ticks) +
                       1;
  return FairBounds{.floor = config.engine.instrument.min_price + margin,
                    .ceiling = config.engine.instrument.max_price - margin};
}

namespace {

std::optional<std::string> validate_run(const SimConfig& config) {
  if (config.engine.instrument.max_price > kMaxSimPrice) {
    return "engine.max_price must be at most " + std::to_string(kMaxSimPrice) + " to simulate";
  }
  if (!in(config.duration_ns, 1, kMaxTime)) return "duration_ns must be in 1..10^15";
  if (!in(config.drain_ns, 0, kMaxTime)) return "drain_ns must be in 0..10^15";
  if (!in(config.emergency_stop_ns, 0, config.duration_ns)) {
    return "emergency_stop_ns must be in 0..duration_ns (0 disables it)";
  }
  if (config.terminal != Terminal::MarkToMarket && config.terminal != Terminal::Flatten) {
    return "terminal must be mark_to_market or flatten";
  }
  if (!in(config.fee_per_fill, 0, 1'000'000'000) || !in(config.fee_per_lot, 0, 1'000'000'000)) {
    return "fees must be in 0..10^9";
  }
  return std::nullopt;
}

std::optional<std::string> validate_fair(const FairValueConfig& fair) {
  if (!in(fair.step_ns, 1, kMaxDelay)) return "fair.step_ns must be in 1..10^12";
  if (fair.move_per_mille + fair.jump_per_mille > 1000) {
    return "fair.move_per_mille + fair.jump_per_mille must be at most 1000";
  }
  if (!in(fair.jump_ticks, 0, kMaxCount)) return "fair.jump_ticks must be in 0..10^6";
  return std::nullopt;
}

std::optional<std::string> validate_background(const BackgroundConfig& bg, Qty max_order_qty) {
  if (bg.participants > kMaxCount) return "background.participants must be at most 10^6";
  if (!in(bg.mean_interval_ns, 1, kMaxDelay)) return "background.mean_interval_ns must be >= 1";
  const auto weights = {bg.add_weight, bg.cancel_weight, bg.replace_weight, bg.take_weight};
  if (std::ranges::any_of(
          weights, [](std::uint64_t w) { return w > static_cast<std::uint64_t>(kMaxCount); })) {
    return "background weights must be at most 10^6";
  }
  if (bg.participants > 0 && std::ranges::all_of(weights, [](std::uint64_t w) { return w == 0; })) {
    return "background weights must not all be zero";
  }
  if (!in(bg.spread_ticks, 0, kMaxCount) || !in(bg.depth_ticks, 0, kMaxCount)) {
    return "background.spread_ticks and depth_ticks must be in 0..10^6";
  }
  if (bg.min_qty < 1 || bg.max_qty < bg.min_qty || bg.max_qty > max_order_qty) {
    return "background quantities need 1 <= min_qty <= max_qty <= engine.max_order_qty";
  }
  if (bg.max_orders < 1 || bg.max_orders > kMaxCount) {
    return "background.max_orders must be in 1..10^6";
  }
  if (!in(bg.burst_every_ns, 0, kMaxDelay) || !in(bg.burst_length_ns, 0, bg.burst_every_ns)) {
    return "background bursts need 0 <= burst_length_ns <= burst_every_ns";
  }
  if (bg.burst_factor < 1 || bg.burst_factor > 1000) {
    return "background.burst_factor must be in 1..1000";
  }
  return validate(bg.latency, "background.latency");
}

std::optional<std::string> validate_informed(const InformedConfig& informed, Qty max_order_qty) {
  if (informed.participants > kMaxCount) return "informed.participants must be at most 10^6";
  if (!in(informed.threshold_ticks, 0, kMaxCount)) {
    return "informed.threshold_ticks must be in 0..10^6";
  }
  if (!in(informed.interval_ns, 1, kMaxDelay)) return "informed.interval_ns must be >= 1";
  if (informed.max_qty < 1 || informed.max_qty > max_order_qty) {
    return "informed.max_qty must be in 1..engine.max_order_qty";
  }
  return validate(informed.latency, "informed.latency");
}

std::optional<std::string> validate_market_maker(const MarketMakerConfig& mm, Qty max_order_qty) {
  if (!in(mm.half_spread_ticks, 1, kMaxCount)) {
    return "market_maker.half_spread_ticks must be in 1..10^6";
  }
  if (!in(mm.skew_milliticks_per_lot, 0, kMaxCount)) {
    return "market_maker.skew_milliticks_per_lot must be in 0..10^6";
  }
  if (mm.quote_qty < 1 || mm.quote_qty > max_order_qty) {
    return "market_maker.quote_qty must be in 1..engine.max_order_qty";
  }
  if (!in(mm.inventory_cap, 0, kMaxCount)) return "market_maker.inventory_cap must be in 0..10^6";
  if (!in(mm.throttle_ns, 0, kMaxDelay)) return "market_maker.throttle_ns must be in 0..10^12";
  return validate(mm.latency, "market_maker.latency");
}

std::optional<std::string> validate_risk(const RiskLimits& risk, Qty max_order_qty) {
  if (risk.max_order_qty < 1 || risk.max_order_qty > max_order_qty) {
    return "risk.max_order_qty must be in 1..engine.max_order_qty";
  }
  if (risk.max_open_orders < 1 || risk.max_open_orders > kMaxCount) {
    return "risk.max_open_orders must be in 1..10^6";
  }
  if (!in(risk.collar_ticks, 0, kMaxSimPrice)) return "risk.collar_ticks must be in 0..10^9";
  if (!in(risk.max_position, 0, kMaxCount)) return "risk.max_position must be in 0..10^6";
  return std::nullopt;
}

}  // namespace

std::optional<std::string> validate(const SimConfig& config) {
  if (auto problem = lob::validate(config.engine)) return "engine: " + *problem;
  const Qty max_qty = config.engine.instrument.max_order_qty;
  for (const auto& problem :
       {validate_run(config), validate_fair(config.fair),
        validate_background(config.background, max_qty),
        validate_informed(config.informed, max_qty),
        validate_market_maker(config.market_maker, max_qty), validate_risk(config.risk, max_qty)}) {
    if (problem) return problem;
  }
  const std::uint64_t participants = 1ULL + config.background.participants +
                                     config.informed.participants +
                                     (config.invalid.interval_ns > 0 ? 1ULL : 0ULL);
  if (participants > config.engine.capacity.max_participants) {
    return std::to_string(participants) + " participants exceed engine.max_participants (" +
           std::to_string(config.engine.capacity.max_participants) + ")";
  }
  const FairBounds bounds = fair_bounds(config);
  if (config.fair.initial < bounds.floor || config.fair.initial > bounds.ceiling) {
    return "fair.initial must be in " + std::to_string(bounds.floor) + ".." +
           std::to_string(bounds.ceiling) +
           " so orders placed around it stay inside the price band";
  }
  return std::nullopt;
}

}  // namespace lob::sim
