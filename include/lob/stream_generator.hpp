#pragma once

// Seeded random command streams for property tests, allocation tests and the differential runner
// (gate LOB-A3). The mix includes deliberately bad commands so that every reject code is reached.
//
// Fed the events through observe(), the generator aims cancels, reduces and replaces mostly at
// live orders; without it most of them would name filled orders and end as UNKNOWN_ORDER. The
// stream is a pure function of the seed and the observed events, so a differential test generates
// it once (observing the reference engine) and replays the same commands into every engine.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "lob/commands.hpp"
#include "lob/config.hpp"
#include "lob/events.hpp"
#include "lob/rng.hpp"
#include "lob/types.hpp"

namespace lob {

struct StreamShape {
  std::uint32_t participants =
      6;           // valid IDs are 1..participants; 0 and participants+1 also appear
  Price low = 95;  // price band, inclusive
  Price high = 105;
  Qty max_qty = 20;
  // Relative weights: GTC, IOC, market, post-only, cancel, reduce, replace, malformed.
  std::array<std::uint64_t, 8> mix{36, 8, 5, 6, 14, 10, 13, 8};
};

inline EngineConfig stream_config(const StreamShape& shape, Capacity capacity) {
  InstrumentConfig instrument;
  instrument.symbol = "RAND";
  instrument.min_price = shape.low;
  instrument.max_price = shape.high;
  instrument.max_order_qty = shape.max_qty;
  capacity.max_participants = shape.participants;
  return EngineConfig{instrument, capacity};
}

class StreamGenerator {
 public:
  StreamGenerator(std::uint64_t seed, const StreamShape& shape)
      : rng_(seed),
        shape_(shape),
        next_id_(shape.participants + 1U, 0),
        issued_(next_id_.size()),
        live_(next_id_.size()) {}

  // Tracks which client order IDs rest on the book. Optional.
  void observe(const Event& e) {
    switch (e.type) {
      case EventType::Rested:
        live_.at(e.participant).push_back(e.cl_id);
        break;
      case EventType::Cancelled:
      case EventType::Replaced:
        forget(e.participant, e.cl_id);
        break;
      case EventType::Trade:
        if (e.other_leaves == 0) forget(e.other_participant, e.other_cl_id);
        break;
      default:
        break;
    }
  }

  Command next() {
    switch (weighted_index(rng_, shape_.mix)) {
      case 0:
        return new_order(OrderType::Limit, Tif::Gtc, false);
      case 1:
        return new_order(OrderType::Limit, Tif::Ioc, false);
      case 2:
        return new_order(OrderType::Market, Tif::Ioc, false);
      case 3:
        return new_order(OrderType::Limit, Tif::Gtc, true);
      case 4: {
        const ParticipantId p = participant();
        return Cancel{p, known_id(p)};
      }
      case 5: {
        const ParticipantId p = participant();
        return Reduce{p, known_id(p), uniform_int(rng_, -1, shape_.max_qty)};
      }
      case 6:
        return replace();
      default:
        return malformed();
    }
  }

 private:
  ParticipantId participant() {
    return static_cast<ParticipantId>(uniform_int(rng_, 1, shape_.participants));
  }
  Side side() { return bernoulli(rng_, 1, 2) ? Side::Buy : Side::Sell; }
  Price price() { return uniform_int(rng_, shape_.low, shape_.high); }
  Qty qty() { return uniform_int(rng_, 1, shape_.max_qty); }

  ClientOrderId fresh_id(ParticipantId p) {
    const ClientOrderId id = ++next_id_[p];
    std::vector<ClientOrderId>& recent = issued_[p];
    recent.push_back(id);
    if (recent.size() > kRemembered) recent.erase(recent.begin());
    return id;
  }
  void forget(ParticipantId p, ClientOrderId id) {
    std::vector<ClientOrderId>& ids = live_.at(p);
    const auto it = std::ranges::find(ids, id);
    if (it != ids.end()) ids.erase(it);
  }
  // Mostly a live order of this participant; otherwise a recent ID (often filled or cancelled by
  // now) or one it never used.
  ClientOrderId known_id(ParticipantId p) {
    const std::vector<ClientOrderId>& live = live_[p];
    if (!live.empty() && !bernoulli(rng_, 1, 6)) return live[uniform_below(rng_, live.size())];
    const std::vector<ClientOrderId>& recent = issued_[p];
    if (recent.empty() || bernoulli(rng_, 1, 3)) return next_id_[p] + 1000;
    return recent[uniform_below(rng_, recent.size())];
  }
  // An ID this participant already used, so at or below its mark: always a duplicate. (Never a
  // fresh far-ahead ID: the engine would consume it and every later fresh ID would be a duplicate.)
  ClientOrderId used_id(ParticipantId p) {
    const std::vector<ClientOrderId>& recent = issued_[p];
    if (recent.empty()) return 0;
    return recent[uniform_below(rng_, recent.size())];
  }

  NewOrder new_order(OrderType type, Tif tif, bool post_only) {
    const ParticipantId p = participant();
    return NewOrder{.participant = p,
                    .cl_id = fresh_id(p),
                    .side = side(),
                    .type = type,
                    .tif = tif,
                    .post_only = post_only,
                    .price = type == OrderType::Market ? 0 : price(),
                    .qty = qty()};
  }

  Replace replace() {
    const ParticipantId p = participant();
    Replace r{.participant = p,
              .orig_cl_id = known_id(p),
              .new_cl_id = fresh_id(p),
              .post_only = bernoulli(rng_, 1, 8),
              .price = price(),
              .qty = qty()};
    switch (uniform_below(rng_, 25)) {
      case 0:
        r.price = shape_.high + 1;
        break;
      case 1:
        r.qty = 0;
        break;
      case 2:
        r.qty = shape_.max_qty + 1;
        break;
      case 3:
        r.new_cl_id = used_id(p);
        break;  // duplicate
      default:
        break;
    }
    return r;
  }

  // A new order with exactly one defect.
  NewOrder malformed() {
    NewOrder o = new_order(OrderType::Limit, Tif::Gtc, false);
    const auto bad = [&](std::uint64_t a, std::uint64_t b) {
      return bernoulli(rng_, 1, 2) ? a : b;
    };
    switch (uniform_below(rng_, 13)) {
      case 0:
        o.participant = 0;
        break;
      case 1:
        o.participant = shape_.participants + 1;
        break;
      case 2:
        o.cl_id = bernoulli(rng_, 1, 4) ? 0 : used_id(o.participant);
        break;
      case 3:
        o.side = static_cast<Side>(bad(0, 3));
        break;
      case 4:
        o.type = static_cast<OrderType>(bad(0, 3));
        break;
      case 5:
        o.tif = static_cast<Tif>(bad(0, 3));
        break;
      case 6:
        o.type = OrderType::Market;
        o.price = 0;
        break;  // market GTC
      case 7:
        o.type = OrderType::Market;
        o.tif = Tif::Ioc;
        break;  // market with a price
      case 8:
        o.price = bernoulli(rng_, 1, 2) ? 0 : -o.price;
        break;
      case 9:
        o.price = bernoulli(rng_, 1, 2) ? shape_.low - 1 : shape_.high + 1;
        break;
      case 10:
        o.qty = bernoulli(rng_, 1, 2) ? 0 : -o.qty;
        break;
      case 11:
        o.qty = shape_.max_qty + 1;
        break;
      default:
        o.tif = Tif::Ioc;
        o.post_only = true;
        break;
    }
    return o;
  }

  static constexpr std::size_t kRemembered = 32;
  Xoshiro256ss rng_;
  StreamShape shape_;
  std::vector<ClientOrderId> next_id_;              // last fresh ID per participant
  std::vector<std::vector<ClientOrderId>> issued_;  // recent IDs per participant
  std::vector<std::vector<ClientOrderId>> live_;    // resting IDs per participant, if observed
};

// A named stream shape plus capacity: the workloads the differential runner cycles through.
struct Workload {
  std::string_view name;
  StreamShape shape;
  Capacity capacity;
};

// tight: small limits, so capacity rejects are frequent. roomy: the same flow with the default
// capacity. deep: mostly resting orders from 50 participants over a 201-tick band, hundreds of
// live orders on many levels.
[[nodiscard]] inline std::span<const Workload> standard_workloads() noexcept {
  static constexpr std::array<Workload, 3> kWorkloads{{
      {"tight", StreamShape{}, Capacity{.max_live_orders = 20, .max_price_levels = 8}},
      {"roomy", StreamShape{}, Capacity{}},
      {"deep",
       StreamShape{.participants = 50,
                   .low = 400,
                   .high = 600,
                   .max_qty = 100,
                   .mix = {60, 4, 2, 6, 6, 6, 8, 4}},
       Capacity{}},
  }};
  return kWorkloads;
}

}  // namespace lob
