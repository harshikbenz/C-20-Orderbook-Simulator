#pragma once

// Simulator configuration. Every value is an integer (times in virtual nanoseconds, prices in
// ticks, quantities in lots, probabilities in parts per thousand), so a seed produces the same run
// on every platform (gate A10). Defaults follow the spec: 50 us delays, a market maker with
// half-spread 2 ticks, skew 0.01 tick per lot, quote size 10, inventory cap 100, one update per
// millisecond.
//
// Participants are numbered in this order: the market maker is 1, then the background traders,
// then the informed traders, then the invalid-command sender.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "lob/config.hpp"
#include "lob/sim/risk.hpp"
#include "lob/types.hpp"

namespace lob::sim {

// One participant's delays. Orders travel over one ordered session: an order arrives at
// max(send + order_ns + jitter, previous arrival + 1 ns), so jitter delays messages but never
// reorders them. Deliveries back to the participant keep their order the same way.
struct Latency {
  TimeNs order_ns{50'000};        // send -> arrival at the exchange
  TimeNs market_data_ns{50'000};  // exchange -> feed delivery
  TimeNs report_ns{50'000};       // exchange -> execution report delivery
  TimeNs jitter_ns{0};            // 0: fixed delays; otherwise each delay adds [0, jitter_ns]
  friend bool operator==(const Latency&, const Latency&) = default;
};

// The hidden fair value: an integer random walk the market maker never observes.
struct FairValueConfig {
  Price initial{10'000};
  TimeNs step_ns{1'000'000};
  std::uint32_t move_per_mille{300};  // chance per step of a one-tick move (up or down)
  std::uint32_t jump_per_mille{2};    // chance per step of a jump of jump_ticks instead
  Price jump_ticks{8};
  friend bool operator==(const FairValueConfig&, const FairValueConfig&) = default;
};

// Uninformed flow: liquidity around a noisy view of fair value, cancels and replaces of its own
// resting orders (tracked from its own reports), and market orders on a random side.
struct BackgroundConfig {
  std::uint32_t participants{8};
  TimeNs mean_interval_ns{400'000};  // per participant, between actions
  std::uint64_t add_weight{55};
  std::uint64_t cancel_weight{20};
  std::uint64_t replace_weight{10};
  std::uint64_t take_weight{15};
  Price spread_ticks{1};  // a passive order rests at least this far from fair value...
  Price depth_ticks{8};   // ...plus up to this many ticks more
  Qty min_qty{1};
  Qty max_qty{20};
  std::uint32_t max_orders{16};  // resting orders per participant; at the cap an add cancels
  TimeNs burst_every_ns{0};      // bursts: every burst_every_ns, for burst_length_ns, actions come
  TimeNs burst_length_ns{0};     // burst_factor times as often; 0 disables bursts
  std::uint32_t burst_factor{4};
  Latency latency{};
  friend bool operator==(const BackgroundConfig&, const BackgroundConfig&) = default;
};

// Informed flow: sees the fair value, and takes liquidity priced at least threshold_ticks better
// than it. This is what makes a slow or stale quote lose money (adverse selection).
struct InformedConfig {
  std::uint32_t participants{1};
  Price threshold_ticks{2};
  TimeNs interval_ns{500'000};  // also reacts to every feed update, at most once per interval
  Qty max_qty{10};
  Latency latency{
      .order_ns = 20'000, .market_data_ns = 20'000, .report_ns = 20'000, .jitter_ns = 0};
  friend bool operator==(const InformedConfig&, const InformedConfig&) = default;
};

// A separate invalid-command workload: one participant sending commands the engine must reject.
struct InvalidConfig {
  TimeNs interval_ns{0};  // 0: off
  Latency latency{};
  friend bool operator==(const InvalidConfig&, const InvalidConfig&) = default;
};

struct MarketMakerConfig {
  Price half_spread_ticks{2};                // h
  std::int64_t skew_milliticks_per_lot{10};  // k = 0.01 tick per lot
  Qty quote_qty{10};
  Qty inventory_cap{100};         // no quote on a side that could take |inventory| past this
  TimeNs throttle_ns{1'000'000};  // at most one update per millisecond
  Latency latency{};
  friend bool operator==(const MarketMakerConfig&, const MarketMakerConfig&) = default;
};

// What happens to the market maker's inventory when the run ends: either it is kept and marked
// at the last mid (labelled as a mark, not a realized result), or the maker sends a market IOC
// order to close it and reports whatever is left.
enum class Terminal : std::uint8_t { MarkToMarket = 1, Flatten = 2 };

// A price band and capacity sized for the simulator; every engine, the ladder included, takes it.
[[nodiscard]] EngineConfig default_sim_engine();

struct SimConfig {
  std::uint64_t seed{1};
  TimeNs duration_ns{1'000'000'000};  // agents act until here...
  TimeNs drain_ns{100'000'000};       // ...then in-flight messages have this long to arrive
  EngineConfig engine{default_sim_engine()};
  FairValueConfig fair{};
  BackgroundConfig background{};
  InformedConfig informed{};
  InvalidConfig invalid{};
  MarketMakerConfig market_maker{};
  RiskLimits risk{};
  std::int64_t fee_per_fill{0};  // currency subunits charged to the market maker
  std::int64_t fee_per_lot{0};
  TimeNs emergency_stop_ns{0};  // 0: none; otherwise the market maker's gateway stops here
  Terminal terminal{Terminal::MarkToMarket};
  bool check_feed{true};        // gate A9 after every command (costs a snapshot per command)
  bool check_invariants{true};  // engine self-check, risk and ledger invariants
  friend bool operator==(const SimConfig&, const SimConfig&) = default;
};

inline constexpr ParticipantId kMarketMaker = 1;

// The participant count: the market maker, the background and informed traders, and the
// invalid-command sender if it is on.
[[nodiscard]] std::uint32_t participant_count(const SimConfig& config) noexcept;

// The range the fair value walks in: far enough inside the price band that every order placed
// around it (background depth, informed threshold) stays in the band.
struct FairBounds {
  Price floor{};
  Price ceiling{};
};
[[nodiscard]] FairBounds fair_bounds(const SimConfig& config) noexcept;

// Checks one participant's delays (`who` names them in the message).
[[nodiscard]] std::optional<std::string> validate(const Latency& latency, std::string_view who);

// Returns the first problem, or nullopt if the configuration can be simulated. Every bound here
// keeps the simulator's integer arithmetic (times, quote prices, skew) far from overflow.
[[nodiscard]] std::optional<std::string> validate(const SimConfig& config);

}  // namespace lob::sim
