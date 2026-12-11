#pragma once

// The discrete-event simulator: one matching engine, a set of agents, and the latency between them.
//
//   agent --send--> [order channel] --arrival--> engine --events--> [report channel] --> agent
//                                                       \--feed---> [feed channel]   --> agent
//
// On each arrival the exchange stamps the command with the next sequence number and the arrival
// time, applies it, journals it, publishes the resulting L3 feed batch, and routes each report to
// its owner (a TRADE to both the taker and the maker). It also keeps the ground truth: every
// participant's position and cash at the moment of each fill, the quantity each one has resting,
// and the mid after every command.
//
// Checked while it runs (each failure throws SimulationError):
//   - gate A9: an exchange-side client book, fed the same batches, equals the engine after every
//     command (check_feed);
//   - the engine's own invariants, and the market maker's risk guarantee (check_exposure) after
//     every command and every callback (check_invariants);
//   - every participant's client book accepts every batch it is delivered.
// Checked after the drain: every participant's delivered ledger equals its exchange ground truth.
//
// The run is a pure function of the configuration: no wall clock, no floating point, and every
// tie broken by insertion order. The same seed gives the same hashes on every platform and with
// every engine (gate A10).

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "lob/book.hpp"
#include "lob/commands.hpp"
#include "lob/events.hpp"
#include "lob/ladder_book.hpp"
#include "lob/pooled_book.hpp"
#include "lob/reference_book.hpp"
#include "lob/sim/agent.hpp"
#include "lob/sim/config.hpp"
#include "lob/sim/ledger.hpp"
#include "lob/sim/risk.hpp"
#include "lob/sim/strategy.hpp"
#include "lob/snapshot.hpp"

namespace lob::sim {

class SimulationError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// One delivery to a participant, for tests that check causality.
struct Delivery {
  TimeNs time{};  // when it reached the participant
  ParticipantId participant{};
  bool feed{};             // a market-data batch (else an execution report)
  Seq cmd_seq{};           // the command that produced it
  TimeNs exchange_time{};  // when the exchange applied that command
  EventSeq event_seq{};    // reports only
};

struct SimOptions {
  // The strategy for participant 1; the default is MarketMaker(config.market_maker).
  std::function<std::unique_ptr<Strategy>()> strategy;
  // More participants after the configured ones (scripted counterparties for tests).
  std::vector<std::unique_ptr<Agent>> agents;
  Latency agent_latency{};
  std::function<void(const Delivery&)> on_delivery;
  bool keep_events = true;  // keep every event in the result (for the CSV artifact)
};

inline constexpr std::array<TimeNs, 3> kMarkoutHorizons{1'000'000, 10'000'000, 100'000'000};

struct ParticipantResult {
  ParticipantId id{};
  std::string role;
  std::uint64_t commands{};  // arrived at the exchange
  std::uint64_t rejects{};
  Qty position{};  // exchange ground truth, equal to the delivered ledger after the drain
  std::int64_t cash{};
  std::int64_t fees{};
  Qty volume{};
  std::uint64_t fills{};
};

struct MarketMakerResult {
  // The strategy's own books: its delivered fills, marked at the last mid it observed.
  Qty position{};
  std::int64_t cash{};
  std::int64_t fees{};
  std::int64_t realized{};  // FIFO, before fees
  Qty volume{};
  std::uint64_t fills{};
  std::uint64_t maker_fills{};
  std::uint64_t taker_fills{};
  std::optional<std::int64_t> mark_mid_x2 = std::nullopt;
  bool mark_stale{};  // the book lacked a side at the end, so the mark is the last valid mid
  std::optional<Money> equity =
      std::nullopt;  // cash + position at the mark (a mark, not a realized result)
  Money max_drawdown{};
  // Delayed observation: at each of its fills, what the market maker's client book showed.
  std::uint64_t stale_view_fills{};  // its mid differed from the exchange's just before the fill
  Seq max_view_lag{};                // commands already applied that it had not yet seen
  // Execution quality, from the exchange's ground truth.
  Money spread_capture{};               // each fill against the true mid just before it
  std::array<Money, 3> markout_mid{};   // against the true mid kMarkoutHorizons later
  std::array<Money, 3> markout_fair{};  // against the hidden fair value kMarkoutHorizons later
  std::array<std::uint64_t, 3> markout_fills{};  // fills whose horizon ended before the run did
  // Activity.
  std::uint64_t commands{};
  std::uint64_t new_orders{};
  std::uint64_t replaces{};
  std::uint64_t cancels{};
  std::optional<MarketMaker::Stats> quoter = std::nullopt;  // when the strategy is the MarketMaker
  std::array<std::uint64_t, kRiskRejectCount> risk_rejects{};
  std::uint64_t cancel_fill_races{};  // fills on an order whose cancel or replace was in flight
  std::uint64_t too_late_rejects{};   // cancels and replaces that arrived after the order filled
  Qty max_abs_position{};             // ground truth, over the whole run
  // Emergency stop.
  bool stopped{};
  TimeNs stop_time{};
  Qty position_at_stop{};  // ground truth when the stop fired
  std::uint64_t fills_after_stop{};
  Qty max_abs_position_after_stop{};
  // End of run.
  Terminal terminal{};
  bool flattened{};
  std::uint64_t flatten_orders{};
  Qty residual{};  // inventory left at the end (after flattening, if that was asked for)
};

struct SimResult {
  std::string engine;
  std::uint64_t commands{};
  std::uint64_t events{};
  std::uint64_t feed_messages{};
  std::uint64_t deliveries{};
  std::array<std::uint64_t, 17> rejects{};  // by RejectCode
  TimeNs end_time{};
  bool drained{};  // every in-flight message arrived before the drain limit
  std::uint64_t undrained{};
  std::uint64_t command_hash{};  // hash_commands(journal)
  std::uint64_t event_hash{};    // hash_events(all events)
  std::uint64_t state_hash{};    // hash_state(final snapshot)
  std::uint64_t feed_hash{};
  std::uint64_t ledger_hash{};  // every participant's ground-truth ledger
  std::uint64_t sim_hash{};     // all of the above and the market maker's results
  Price final_fair{};
  std::optional<std::int64_t> final_mid_x2 = std::nullopt;  // the exchange's, at the end
  std::vector<Envelope> journal;
  std::vector<Event> event_log;  // empty unless SimOptions::keep_events
  Snapshot final_snapshot{};
  std::vector<ParticipantResult> participants;
  MarketMakerResult market_maker{};
};

template <OrderBook Book>
[[nodiscard]] SimResult simulate(const SimConfig& config, SimOptions options = {});

// By engine name: "reference", "pooled" or "ladder". Throws std::invalid_argument otherwise.
[[nodiscard]] SimResult simulate(std::string_view engine, const SimConfig& config,
                                 SimOptions options = {});

extern template SimResult simulate<ReferenceBook>(const SimConfig&, SimOptions);
extern template SimResult simulate<PooledBook>(const SimConfig&, SimOptions);
extern template SimResult simulate<LadderBook>(const SimConfig&, SimOptions);

}  // namespace lob::sim
