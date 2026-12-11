#pragma once

// The tick-ladder matching engine: the shared preallocated core (pooled/engine.hpp) with one level
// per tick of the instrument's price band and a bitmap per side to find the best price
// (pooled/tick_levels.hpp). Same contract as ReferenceBook (docs/semantics.md); apply() never
// allocates.
//
// Adding or removing a level anywhere is O(1) plus a bitmap update, and the best price is a few
// word reads away, however deep the book. The cost is memory that follows the width of the price
// band rather than the book: 24 bytes per tick, on top of the shared core. Constructing one
// throws std::invalid_argument for a band wider than pooled::TickLevels::kMaxTicks.

#include <string_view>

#include "lob/book.hpp"
#include "lob/pooled/engine.hpp"
#include "lob/pooled/tick_levels.hpp"

namespace lob {

extern template class pooled::Engine<pooled::TickLevels>;

class LadderBook final : public pooled::Engine<pooled::TickLevels> {
 public:
  static constexpr std::string_view kName = "ladder";
  using Engine::Engine;
};

static_assert(OrderBook<LadderBook>);

}  // namespace lob
