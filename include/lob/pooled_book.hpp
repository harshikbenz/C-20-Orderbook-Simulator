#pragma once

// The pooled matching engine: the shared preallocated core (pooled/engine.hpp) with levels in
// sorted arrays, best price at the back (pooled/sorted_levels.hpp). Same contract as ReferenceBook
// (docs/semantics.md); apply() never allocates. Memory is proportional to the configured capacity:
// about 24 MB at the default, plus 68 bytes per price level (docs/design.md).

#include <string_view>

#include "lob/book.hpp"
#include "lob/pooled/engine.hpp"
#include "lob/pooled/sorted_levels.hpp"

namespace lob {

extern template class pooled::Engine<pooled::SortedLevels>;

class PooledBook final : public pooled::Engine<pooled::SortedLevels> {
 public:
  static constexpr std::string_view kName = "pooled";
  using Engine::Engine;
};

static_assert(OrderBook<PooledBook>);

}  // namespace lob
