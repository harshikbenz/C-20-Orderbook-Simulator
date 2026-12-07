#pragma once

// Stateless command checks shared by every engine (docs/semantics.md section 5). Each function
// returns the first failing check in the documented order, or RejectCode::None. Checks that need
// book state (duplicate client ID, unknown order, post-only crossing, capacity) live in the
// engines, which call these at the documented point in the sequence.

#include "lob/commands.hpp"
#include "lob/config.hpp"
#include "lob/events.hpp"
#include "lob/types.hpp"

namespace lob {

[[nodiscard]] constexpr bool is_valid_participant(ParticipantId participant,
                                                  const Capacity& capacity) noexcept {
  return participant >= 1 && participant <= capacity.max_participants;
}

// True if a limit price on `side` would trade against `opposite_best` (an existing price).
[[nodiscard]] constexpr bool crosses(Side side, Price limit, Price opposite_best) noexcept {
  return side == Side::Buy ? limit >= opposite_best : limit <= opposite_best;
}

// NewOrder steps 3-10: side, type, tif, market rules, price, band, qty, post-only eligibility.
[[nodiscard]] RejectCode check_new_order_fields(const NewOrder& order,
                                                const InstrumentConfig& instrument) noexcept;

// Replace steps 4-5: price, band, qty. (The new order is always a GTC limit on the old side.)
[[nodiscard]] RejectCode check_replace_fields(const Replace& replace,
                                              const InstrumentConfig& instrument) noexcept;

}  // namespace lob
