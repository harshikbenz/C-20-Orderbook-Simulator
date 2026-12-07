#pragma once

// Portable deterministic random numbers (docs/semantics.md section 10).
//
// The std:: distributions (uniform_int_distribution, exponential_distribution, ...) are not
// specified bit-for-bit, so libc++ on macOS and libstdc++ on Linux turn the same seed into
// different workloads. Everything here is integer arithmetic with a fixed algorithm, so a seed
// produces the same stream on every compiler, standard library, and CPU.

#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

namespace lob {

// SplitMix64 (Steele, Lea, Flood 2014). Used to expand one 64-bit seed into generator state.
class SplitMix64 {
 public:
  explicit constexpr SplitMix64(std::uint64_t seed) noexcept : state_(seed) {}

  constexpr std::uint64_t next() noexcept {
    std::uint64_t z = (state_ += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27U)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31U);
  }

 private:
  std::uint64_t state_;
};

// xoshiro256** 1.0 (Blackman, Vigna 2018): fast, 256-bit state, passes BigCrush.
class Xoshiro256ss {
 public:
  using result_type = std::uint64_t;
  using State = std::array<std::uint64_t, 4>;

  explicit constexpr Xoshiro256ss(std::uint64_t seed) noexcept {
    SplitMix64 expander(seed);
    for (auto& word : state_) word = expander.next();
  }

  constexpr result_type next() noexcept {
    const std::uint64_t result = std::rotl(state_[1] * 5U, 7) * 9U;
    const std::uint64_t t = state_[1] << 17U;
    state_[2] ^= state_[0];
    state_[3] ^= state_[1];
    state_[1] ^= state_[2];
    state_[0] ^= state_[3];
    state_[2] ^= t;
    state_[3] = std::rotl(state_[3], 45);
    return result;
  }

  // Full state, for checkpointing a generator inside a simulation snapshot.
  [[nodiscard]] constexpr const State& state() const noexcept { return state_; }

 private:
  State state_{};
};

// Uniform integer in [0, bound), bound > 0. Rejection sampling removes modulo bias: values below
// 2^64 mod bound are discarded, so the accepted range is an exact multiple of bound.
[[nodiscard]] constexpr std::uint64_t uniform_below(Xoshiro256ss& rng,
                                                    std::uint64_t bound) noexcept {
  assert(bound > 0);
  const std::uint64_t threshold = (0 - bound) % bound;  // == 2^64 mod bound
  for (;;) {
    const std::uint64_t r = rng.next();
    if (r >= threshold) return r % bound;
  }
}

// Uniform integer in [lo, hi], lo <= hi. Handles the full int64 range.
[[nodiscard]] constexpr std::int64_t uniform_int(Xoshiro256ss& rng, std::int64_t lo,
                                                 std::int64_t hi) noexcept {
  const std::uint64_t span =
      static_cast<std::uint64_t>(hi) - static_cast<std::uint64_t>(lo) + 1U;  // wraps to 0 if full
  const std::uint64_t offset = span == 0 ? rng.next() : uniform_below(rng, span);
  return static_cast<std::int64_t>(static_cast<std::uint64_t>(lo) + offset);
}

// True with probability numerator / denominator (0 < denominator, numerator <= denominator).
[[nodiscard]] constexpr bool bernoulli(Xoshiro256ss& rng, std::uint64_t numerator,
                                       std::uint64_t denominator) noexcept {
  return uniform_below(rng, denominator) < numerator;
}

// Index i chosen with probability weights[i] / sum(weights). Requires a positive sum that does not
// overflow; zero weights are never chosen.
[[nodiscard]] constexpr std::size_t weighted_index(
    Xoshiro256ss& rng, std::span<const std::uint64_t> weights) noexcept {
  std::uint64_t total = 0;
  for (const std::uint64_t w : weights) total += w;
  std::uint64_t r = uniform_below(rng, total);
  for (std::size_t i = 0; i < weights.size(); ++i) {
    if (r < weights[i]) return i;
    r -= weights[i];
  }
  return weights.size() - 1;  // unreachable when the preconditions hold
}

}  // namespace lob
