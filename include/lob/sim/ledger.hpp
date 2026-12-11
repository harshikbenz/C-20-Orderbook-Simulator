#pragma once

// A participant's inventory and cash ledger, fed only by the fills in its own delivered reports.
//
// All amounts are integers in currency subunits: a fill of q lots at p ticks moves cash by
// p * q * tick_value, checked for overflow. A declared fee (per fill and per lot) is charged on
// every fill. Realized P&L closes positions first in, first out, so it is exact. Marking to a mid
// price can land on half a tick, so marked values are kept in half subunits (Money), which stays
// exact and prints as "12" or "12.5".
//
// A TRADE names the taker and the maker in one event, and the simulator delivers it to both. Each
// participant books it once, on its own side of the trade (our_fill), so a fill can never be
// counted twice.

#include <cstdint>
#include <deque>
#include <optional>
#include <string>

#include "lob/events.hpp"
#include "lob/types.hpp"

namespace lob::sim {

// An amount in half currency subunits: exact for marks at a half-tick mid.
struct Money {
  std::int64_t halves{};

  [[nodiscard]] static Money units(std::int64_t subunits);  // throws std::overflow_error
  [[nodiscard]] std::string to_string() const;              // "-12.5"
  friend Money operator+(Money a, Money b);                 // throws std::overflow_error
  friend Money operator-(Money a, Money b);                 // throws std::overflow_error
  friend bool operator==(Money, Money) = default;
  friend auto operator<=>(Money, Money) = default;
};

struct LedgerConfig {
  std::int64_t tick_value{1};    // subunits per tick per lot (the instrument's tick_value)
  std::int64_t fee_per_fill{0};  // subunits charged on every fill
  std::int64_t fee_per_lot{0};   // subunits charged per lot filled
  friend bool operator==(const LedgerConfig&, const LedgerConfig&) = default;
};

// One fill from our point of view.
struct Fill {
  EventSeq event_seq{};
  ClientOrderId cl_id{};  // our order
  OrderId order_id{};
  Side side{};  // our side
  Price price{};
  Qty qty{};
  Qty leaves{};  // our order's remaining quantity after the fill
  bool maker{};  // we were the resting order
};

// Our fill in a TRADE event, if `participant` is its taker or its maker.
[[nodiscard]] std::optional<Fill> our_fill(const Event& event, ParticipantId participant);

class Ledger {
 public:
  explicit Ledger(LedgerConfig config);

  // Books one fill. Throws std::overflow_error if any amount leaves the int64 range.
  void apply(const Fill& fill);

  [[nodiscard]] Qty position() const noexcept { return position_; }   // signed lots
  [[nodiscard]] std::int64_t cash() const noexcept { return cash_; }  // subunits, after fees
  [[nodiscard]] std::int64_t fees() const noexcept { return fees_; }
  [[nodiscard]] std::int64_t realized() const noexcept { return realized_; }  // FIFO, before fees
  [[nodiscard]] Qty volume() const noexcept { return volume_; }
  [[nodiscard]] std::uint64_t fills() const noexcept { return fills_; }
  // Cash plus the position marked at a mid given as twice the mid price (bid + ask).
  [[nodiscard]] Money equity(std::int64_t mid_x2) const;

 private:
  struct Lot {
    Price price{};
    Qty qty{};  // signed: positive long, negative short
  };

  LedgerConfig config_;
  Qty position_{};
  std::int64_t cash_{};
  std::int64_t fees_{};
  std::int64_t realized_{};
  Qty volume_{};
  std::uint64_t fills_{};
  std::deque<Lot> lots_;  // open position, oldest first, all on the position's side
};

}  // namespace lob::sim
