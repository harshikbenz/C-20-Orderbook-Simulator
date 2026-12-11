#include "lob/sim/ledger.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>

#include "lob/checked.hpp"
#include "lob/events.hpp"

namespace lob::sim {

namespace {

std::int64_t need(std::optional<std::int64_t> value, const char* what) {
  if (!value) throw std::overflow_error(std::string("ledger overflow: ") + what);
  return *value;
}

std::int64_t mul(std::int64_t a, std::int64_t b, const char* what) {
  return need(checked_mul(a, b), what);
}
std::int64_t add(std::int64_t a, std::int64_t b, const char* what) {
  return need(checked_add(a, b), what);
}
std::int64_t sub(std::int64_t a, std::int64_t b, const char* what) {
  return need(checked_sub(a, b), what);
}

}  // namespace

Money Money::units(std::int64_t subunits) { return Money{mul(subunits, 2, "money")}; }

std::string Money::to_string() const {
  const bool negative = halves < 0;
  const std::uint64_t magnitude =
      negative ? 0 - static_cast<std::uint64_t>(halves) : static_cast<std::uint64_t>(halves);
  std::string text = (negative ? "-" : "") + std::to_string(magnitude / 2);
  if (magnitude % 2 != 0) text += ".5";
  return text;
}

Money operator+(Money a, Money b) { return Money{add(a.halves, b.halves, "money")}; }
Money operator-(Money a, Money b) { return Money{sub(a.halves, b.halves, "money")}; }

std::optional<Fill> our_fill(const Event& e, ParticipantId participant) {
  if (e.type != EventType::Trade) return std::nullopt;
  if (e.participant == participant) {
    return Fill{.event_seq = e.event_seq,
                .cl_id = e.cl_id,
                .order_id = e.order_id,
                .side = e.side,
                .price = e.price,
                .qty = e.qty,
                .leaves = e.leaves,
                .maker = false};
  }
  if (e.other_participant == participant) {
    return Fill{.event_seq = e.event_seq,
                .cl_id = e.other_cl_id,
                .order_id = e.other_order_id,
                .side = opposite(e.side),
                .price = e.price,
                .qty = e.qty,
                .leaves = e.other_leaves,
                .maker = true};
  }
  return std::nullopt;
}

Ledger::Ledger(LedgerConfig config) : config_(config) {}

void Ledger::apply(const Fill& fill) {
  const std::int64_t notional =
      mul(mul(fill.price, fill.qty, "notional"), config_.tick_value, "notional");
  const std::int64_t fee =
      add(config_.fee_per_fill, mul(config_.fee_per_lot, fill.qty, "fee"), "fee");
  const Qty signed_qty = fill.side == Side::Buy ? fill.qty : -fill.qty;

  // Close existing lots on the other side first, oldest first.
  Qty open = signed_qty;
  while (open != 0 && !lots_.empty() && (lots_.front().qty > 0) != (open > 0)) {
    Lot& lot = lots_.front();
    const Qty closed = std::min(lot.qty > 0 ? lot.qty : -lot.qty, open > 0 ? open : -open);
    // A long lot closed by a sale gains (sale price - lot price); a short lot closed by a
    // purchase gains (lot price - purchase price).
    const std::int64_t per_lot = lot.qty > 0 ? sub(fill.price, lot.price, "realized")
                                             : sub(lot.price, fill.price, "realized");
    realized_ =
        add(realized_, mul(mul(per_lot, closed, "realized"), config_.tick_value, "realized"),
            "realized");
    lot.qty += lot.qty > 0 ? -closed : closed;
    open += open > 0 ? -closed : closed;
    if (lot.qty == 0) lots_.pop_front();
  }
  if (open != 0) lots_.push_back(Lot{.price = fill.price, .qty = open});

  cash_ = fill.side == Side::Buy ? sub(cash_, notional, "cash") : add(cash_, notional, "cash");
  cash_ = sub(cash_, fee, "cash");
  fees_ = add(fees_, fee, "fees");
  position_ = add(position_, signed_qty, "position");
  volume_ = add(volume_, fill.qty, "volume");
  ++fills_;
}

Money Ledger::equity(std::int64_t mid_x2) const {
  // cash + position * (mid_x2 / 2) * tick_value, in halves: 2 * cash + position * mid_x2 * tv.
  const std::int64_t marked = mul(mul(position_, mid_x2, "equity"), config_.tick_value, "equity");
  return Money{add(mul(cash_, 2, "equity"), marked, "equity")};
}

}  // namespace lob::sim
