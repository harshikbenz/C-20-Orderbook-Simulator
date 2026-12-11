#pragma once

// A fixed-size bitset with summary layers, for finding the nearest set bit in a few word reads.
//
// Layer 0 has one bit per position. Each higher layer has one bit per word of the layer below,
// set while that word is non-zero; the top layer is a single word. Finding the highest set bit at
// or below a position (or the lowest at or above it) checks the rest of one word per layer going
// up, then takes the extreme bit of one word per layer coming down: O(log64 n) word operations,
// 4 layers for 2^22 positions. set() and clear() update the summaries on the way up and stop as
// soon as a word's emptiness does not change. Nothing allocates after construction.

#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace lob::pooled {

class TickBitmap {
 public:
  static constexpr std::size_t npos = static_cast<std::size_t>(-1);

  explicit TickBitmap(std::size_t size) : size_(size) {
    std::size_t words = words_for(size);
    layers_.emplace_back(words, 0);
    while (words > 1) {
      words = words_for(words);
      layers_.emplace_back(words, 0);
    }
  }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }

  [[nodiscard]] bool test(std::size_t i) const noexcept {
    return (layers_[0][i / kBits] & bit(i % kBits)) != 0;
  }

  void set(std::size_t i) noexcept {
    for (std::vector<std::uint64_t>& layer : layers_) {
      std::uint64_t& word = layer[i / kBits];
      const bool was_empty = word == 0;
      word |= bit(i % kBits);
      if (!was_empty) return;  // the summaries above already say "non-empty"
      i /= kBits;
    }
  }

  void clear(std::size_t i) noexcept {
    for (std::vector<std::uint64_t>& layer : layers_) {
      std::uint64_t& word = layer[i / kBits];
      word &= ~bit(i % kBits);
      if (word != 0) return;  // still non-empty: the summaries above stay set
      i /= kBits;
    }
  }

  // The highest set position <= i, or npos. Precondition: i < size().
  [[nodiscard]] std::size_t find_prev(std::size_t i) const noexcept {
    std::size_t layer = 0;
    while (true) {
      const std::size_t word = i / kBits;
      const std::uint64_t below =
          layers_[layer][word] & (~std::uint64_t{0} >> (kBits - 1 - (i % kBits)));
      if (below != 0) {
        i = (word * kBits) + highest(below);
        break;
      }
      if (word == 0 || ++layer == layers_.size()) return npos;
      i = word - 1;  // the words to the left, as positions in the layer above
    }
    while (layer > 0) {
      --layer;
      i = (i * kBits) + highest(layers_[layer][i]);
    }
    return i;
  }

  // The lowest set position >= i, or npos. Any i is allowed.
  [[nodiscard]] std::size_t find_next(std::size_t i) const noexcept {
    if (i >= size_) return npos;
    std::size_t layer = 0;
    while (true) {
      const std::size_t word = i / kBits;
      if (word >= layers_[layer].size()) return npos;
      const std::uint64_t above = layers_[layer][word] & (~std::uint64_t{0} << (i % kBits));
      if (above != 0) {
        i = (word * kBits) + lowest(above);
        break;
      }
      if (++layer == layers_.size()) return npos;
      i = word + 1;  // the words to the right, as positions in the layer above
    }
    while (layer > 0) {
      --layer;
      i = (i * kBits) + lowest(layers_[layer][i]);
    }
    return i;
  }

  // Every summary bit matches the emptiness of the word it summarises, and no bit past size() is
  // set. O(size / 64); for tests.
  [[nodiscard]] std::optional<std::string> check() const {
    if (size_ % kBits != 0 && (layers_[0].back() >> (size_ % kBits)) != 0) {
      return std::string("bit set past the end");
    }
    for (std::size_t layer = 0; layer + 1 < layers_.size(); ++layer) {
      const std::vector<std::uint64_t>& words = layers_[layer];
      const std::vector<std::uint64_t>& summary = layers_[layer + 1];
      for (std::size_t w = 0; w < summary.size() * kBits; ++w) {
        const bool non_empty = w < words.size() && words[w] != 0;
        const bool marked = (summary[w / kBits] & bit(w % kBits)) != 0;
        if (non_empty != marked) {
          return "summary layer " + std::to_string(layer + 1) + " disagrees about word " +
                 std::to_string(w);
        }
      }
    }
    return std::nullopt;
  }

 private:
  static constexpr std::size_t kBits = 64;

  static constexpr std::size_t words_for(std::size_t bits) noexcept {
    return bits == 0 ? 1 : (bits + kBits - 1) / kBits;
  }
  static constexpr std::uint64_t bit(std::size_t i) noexcept { return std::uint64_t{1} << i; }
  static constexpr std::size_t highest(std::uint64_t word) noexcept {
    return kBits - 1 - static_cast<std::size_t>(std::countl_zero(word));
  }
  static constexpr std::size_t lowest(std::uint64_t word) noexcept {
    return static_cast<std::size_t>(std::countr_zero(word));
  }

  std::size_t size_;
  std::vector<std::vector<std::uint64_t>> layers_;  // layers_[0]: one bit per position
};

}  // namespace lob::pooled
