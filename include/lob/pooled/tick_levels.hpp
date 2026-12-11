#pragma once

// The ladder engine's level store: one level record per tick of the instrument's price band,
// indexed by (price - min_price), and one TickBitmap per side marking the ticks that hold a level.
//
// A price never has levels on both sides at once (the book is never crossed after a command, and
// a taker consumes the crossing levels before it rests), so one record per tick serves both sides.
// find(), add() and remove() are O(1) plus a bitmap update; best() and next_worse() are a bitmap
// search, a few word reads. Nothing allocates after construction.
//
// Memory follows the width of the price band, not the number of levels: 24 bytes per tick plus
// two bits, about 24 MB for the default band of 1,000,000 ticks. A band wider than kMaxTicks is
// refused at construction (docs/design.md).

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "lob/config.hpp"
#include "lob/pooled/level.hpp"
#include "lob/pooled/tick_bitmap.hpp"
#include "lob/types.hpp"

namespace lob::pooled {

class TickLevels {
 public:
  static constexpr std::uint64_t kMaxTicks = std::uint64_t{1} << 22U;  // about 100 MB of levels

  // Why this store cannot represent `config`'s price band, if it cannot.
  [[nodiscard]] static std::optional<std::string> unsupported(const EngineConfig& config) {
    const InstrumentConfig& inst = config.instrument;
    if (inst.max_price < inst.min_price) return std::string("the price band is empty");
    const auto ticks =
        static_cast<std::uint64_t>(inst.max_price) - static_cast<std::uint64_t>(inst.min_price) + 1;
    if (ticks > kMaxTicks) {
      return "the price band has " + std::to_string(ticks) +
             " ticks; the ladder engine allocates one level per tick and allows at most " +
             std::to_string(kMaxTicks);
    }
    return std::nullopt;
  }

  // Throws std::invalid_argument if unsupported(config) reports a problem.
  explicit TickLevels(const EngineConfig& config)
      : min_price_(config.instrument.min_price),
        ticks_(checked_ticks(config)),
        bids_(ticks_.size()),
        asks_(ticks_.size()) {}

  [[nodiscard]] LevelId find(Side side, Price price) const noexcept {
    if (price < min_price_ || price - min_price_ >= static_cast<Price>(ticks_.size())) {
      return kNoLevel;
    }
    const auto id = static_cast<LevelId>(price - min_price_);
    return ticks_[id].side == side ? id : kNoLevel;
  }

  LevelId add(Side side, Price price) noexcept {
    const auto id = static_cast<LevelId>(price - min_price_);
    ticks_[id] = Level{.side = side};
    bitmap(side).set(id);
    ++count_;
    return id;
  }

  void remove(LevelId id) noexcept {
    bitmap(ticks_[id].side).clear(id);
    ticks_[id].side = Side{};
    --count_;
  }

  [[nodiscard]] LevelId best(Side side) const noexcept {
    return to_id(side == Side::Buy ? bids_.find_prev(ticks_.size() - 1) : asks_.find_next(0));
  }

  [[nodiscard]] LevelId next_worse(LevelId id) const noexcept {
    if (ticks_[id].side == Side::Buy) return id == 0 ? kNoLevel : to_id(bids_.find_prev(id - 1));
    return to_id(asks_.find_next(std::size_t{id} + 1));
  }

  [[nodiscard]] Price price(LevelId id) const noexcept { return min_price_ + Price{id}; }
  [[nodiscard]] Level& operator[](LevelId id) noexcept { return ticks_[id]; }
  [[nodiscard]] const Level& operator[](LevelId id) const noexcept { return ticks_[id]; }
  [[nodiscard]] std::size_t size() const noexcept { return count_; }

  // O(ticks); for tests.
  [[nodiscard]] std::optional<std::string> check() const {
    if (auto problem = bids_.check()) return "bid bitmap: " + *problem;
    if (auto problem = asks_.check()) return "ask bitmap: " + *problem;
    std::size_t in_book = 0;
    for (std::size_t t = 0; t < ticks_.size(); ++t) {
      const Side side = ticks_[t].side;
      if (side != Side{} && side != Side::Buy && side != Side::Sell) {
        return "tick " + std::to_string(price(static_cast<LevelId>(t))) + ": invalid side";
      }
      if ((side == Side::Buy) != bids_.test(t) || (side == Side::Sell) != asks_.test(t)) {
        return "tick " + std::to_string(price(static_cast<LevelId>(t))) +
               ": level and bitmaps disagree";
      }
      if (side != Side{}) ++in_book;
    }
    if (in_book != count_) return std::string("level count differs from the levels in the book");
    return std::nullopt;
  }

 private:
  static std::size_t checked_ticks(const EngineConfig& config) {
    if (auto problem = unsupported(config)) throw std::invalid_argument(*problem);
    return static_cast<std::size_t>(config.instrument.max_price - config.instrument.min_price) + 1;
  }
  static LevelId to_id(std::size_t tick) noexcept {
    return tick == TickBitmap::npos ? kNoLevel : static_cast<LevelId>(tick);
  }
  [[nodiscard]] TickBitmap& bitmap(Side side) noexcept { return side == Side::Buy ? bids_ : asks_; }

  Price min_price_;
  std::vector<Level> ticks_;  // indexed by price - min_price; side unset = no level
  TickBitmap bids_;
  TickBitmap asks_;
  std::size_t count_ = 0;
};

static_assert(LevelStore<TickLevels>);

}  // namespace lob::pooled
