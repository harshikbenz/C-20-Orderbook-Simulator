#pragma once

// The pooled engine's level store: a preallocated array of levels with a free stack, and per side
// a sorted array of (price, level) ordered worst price first, so the best level is at the back.
//
// Matching only touches the best level, so the operations it needs are O(1): best() is back(), and
// removing the best level (the one matching empties) is pop_back(). A level `d` positions behind
// the best costs a binary search plus a shift of `d` 16-byte entries to add or remove. A tree
// would make that O(log L) but needs nodes or a custom allocator; docs/design.md has the
// trade-off. Both sides are reserved for every level, since either may hold all of them.

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "lob/config.hpp"
#include "lob/pooled/level.hpp"
#include "lob/types.hpp"

namespace lob::pooled {

class SortedLevels {
 public:
  explicit SortedLevels(const EngineConfig& config) : entries_(config.capacity.max_price_levels) {
    const LevelId max_levels = config.capacity.max_price_levels;
    free_.reserve(max_levels);
    for (LevelId i = max_levels; i > 0; --i) free_.push_back(i - 1);  // hands out 0 first
    bids_.reserve(max_levels);
    asks_.reserve(max_levels);
  }

  [[nodiscard]] LevelId find(Side side, Price price) const noexcept {
    const Ladder& own = ladder(side);
    const std::size_t position = position_of(side, price);
    return position < own.size() && own[position].price == price ? own[position].level : kNoLevel;
  }

  LevelId add(Side side, Price price) {
    assert(!free_.empty());  // the engine's preflight guaranteed a free level
    const LevelId id = free_.back();
    free_.pop_back();
    entries_[id] = Entry{.level = Level{.side = side}, .price = price};
    Ladder& own = ladder(side);
    own.insert(own.begin() + static_cast<std::ptrdiff_t>(position_of(side, price)),
               Ref{.price = price, .level = id});
    return id;
  }

  void remove(LevelId id) {
    Entry& entry = entries_[id];
    Ladder& own = ladder(entry.level.side);
    if (own.back().level == id) {
      own.pop_back();  // the best level: the one matching empties
    } else {
      const std::size_t position = position_of(entry.level.side, entry.price);
      assert(position < own.size() && own[position].level == id);
      own.erase(own.begin() + static_cast<std::ptrdiff_t>(position));
    }
    entry.level.side = Side{};
    free_.push_back(id);
  }

  [[nodiscard]] LevelId best(Side side) const noexcept {
    const Ladder& own = ladder(side);
    return own.empty() ? kNoLevel : own.back().level;
  }

  [[nodiscard]] LevelId next_worse(LevelId id) const noexcept {
    const Entry& entry = entries_[id];
    const std::size_t position = position_of(entry.level.side, entry.price);
    return position == 0 ? kNoLevel : ladder(entry.level.side)[position - 1].level;
  }

  [[nodiscard]] Price price(LevelId id) const noexcept { return entries_[id].price; }
  [[nodiscard]] Level& operator[](LevelId id) noexcept { return entries_[id].level; }
  [[nodiscard]] const Level& operator[](LevelId id) const noexcept { return entries_[id].level; }
  [[nodiscard]] std::size_t size() const noexcept { return bids_.size() + asks_.size(); }

  [[nodiscard]] std::optional<std::string> check() const {
    for (const Side side : {Side::Buy, Side::Sell}) {
      const Ladder& own = ladder(side);
      for (std::size_t i = 0; i < own.size(); ++i) {
        const Ref ref = own[i];
        const std::string where = "level " + std::to_string(ref.price) + ": ";
        if (i > 0 && !better(side, ref.price, own[i - 1].price)) {
          return where + "ladder not in strict worst-to-best price order";
        }
        if (ref.level >= entries_.size()) return where + "level index out of range";
        const Entry& entry = entries_[ref.level];
        if (entry.level.side != side || entry.price != ref.price) {
          return where + "ladder entry does not match its level";
        }
      }
    }
    if (size() + free_.size() != entries_.size()) {
      return std::string("level free list does not account for every level");
    }
    return std::nullopt;
  }

 private:
  struct Entry {
    Level level;
    Price price{};
  };
  struct Ref {
    Price price{};
    LevelId level{};
  };
  using Ladder = std::vector<Ref>;  // worst price first: the best is back()

  [[nodiscard]] const Ladder& ladder(Side side) const noexcept {
    return side == Side::Buy ? bids_ : asks_;
  }
  [[nodiscard]] Ladder& ladder(Side side) noexcept { return side == Side::Buy ? bids_ : asks_; }

  // The first position whose price is not worse than `price`.
  [[nodiscard]] std::size_t position_of(Side side, Price price) const noexcept {
    const Ladder& own = ladder(side);
    const auto it = std::ranges::lower_bound(
        own, price, [side](Price level, Price p) { return better(side, p, level); }, &Ref::price);
    return static_cast<std::size_t>(it - own.begin());
  }

  std::vector<Entry> entries_;  // max_price_levels, indexed by LevelId
  std::vector<LevelId> free_;   // stack of levels not in the book
  Ladder bids_;                 // ascending price: best (highest) at the back
  Ladder asks_;                 // descending price: best (lowest) at the back
};

static_assert(LevelStore<SortedLevels>);

}  // namespace lob::pooled
