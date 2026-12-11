#pragma once

// Price levels for the preallocated engines, and what pooled::Engine needs from a level store.
//
// A level is one price on one side with a FIFO of resting orders, linked through the order slots'
// prev / next fields. The engine owns the FIFO; the store owns where levels live and how the best
// price is found. Two stores implement LevelStore:
//
//   SortedLevels  per side, a sorted array of (price, level), best price at the back  (PooledBook)
//   TickLevels    one level per tick of the price band, plus a bitmap per side         (LadderBook)
//
// Neither allocates after construction.

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>

#include "lob/config.hpp"
#include "lob/pooled/order_pool.hpp"
#include "lob/types.hpp"

namespace lob::pooled {

using LevelId = std::uint32_t;
inline constexpr LevelId kNoLevel = std::numeric_limits<LevelId>::max();

struct Level {
  Qty total{};               // sum of the leaves of its orders
  SlotIndex head = kNoSlot;  // first in time priority
  SlotIndex tail = kNoSlot;
  std::uint32_t count = 0;  // orders in the FIFO
  Side side{};              // unset: the level is not in the book
};

// True if `a` is a strictly better price than `b` for an order on `side`.
constexpr bool better(Side side, Price a, Price b) noexcept {
  return side == Side::Buy ? a > b : a < b;
}

template <class L>
concept LevelStore = std::constructible_from<L, const EngineConfig&> &&
                     requires(L& store, const L& view, Side side, Price price, LevelId id) {
                       // The level at (side, price) if it is in the book, else kNoLevel.
                       { view.find(side, price) } noexcept -> std::same_as<LevelId>;
                       // A new, empty level. Precondition: find() is kNoLevel and size() is
                       // below the configured max_price_levels.
                       { store.add(side, price) } -> std::same_as<LevelId>;
                       // Takes an empty level out of the book.
                       store.remove(id);
                       // The best level on `side`, and the next worse one after `id`; kNoLevel
                       // past the end. Iterating best() then next_worse() visits a side in order.
                       { view.best(side) } noexcept -> std::same_as<LevelId>;
                       { view.next_worse(id) } noexcept -> std::same_as<LevelId>;
                       { view.price(id) } noexcept -> std::same_as<Price>;
                       { store[id] } noexcept -> std::same_as<Level&>;
                       { view[id] } noexcept -> std::same_as<const Level&>;
                       { view.size() } noexcept -> std::same_as<std::size_t>;  // both sides
                       // The store's own structural self-check (not the FIFOs).
                       { view.check() } -> std::same_as<std::optional<std::string>>;
                     };

}  // namespace lob::pooled
