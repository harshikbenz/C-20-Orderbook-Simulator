#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <limits>

#include "lob/rng.hpp"

// The pinned sequences below are the cross-platform contract (gate LOB-A10). They were computed by
// an independent Python implementation. If one ever fails on some compiler, OS, or CPU, workloads
// generated there would silently differ from everywhere else.

namespace lob {
namespace {

// Evaluated at compile time: the generator is fully constexpr.
static_assert([] {
  Xoshiro256ss rng(42);
  return rng.next();
}() == 0x15780b2e0c2ec716ULL);

TEST(SplitMix64, MatchesPublishedReferenceForSeedZero) {
  SplitMix64 sm(0);
  EXPECT_EQ(sm.next(), 0xe220a8397b1dcdafULL);
  EXPECT_EQ(sm.next(), 0x6e789e6aa1b965f4ULL);
  EXPECT_EQ(sm.next(), 0x06c45d188009454fULL);
}

TEST(Xoshiro256ss, PinnedStreamForSeed42) {
  Xoshiro256ss rng(42);
  EXPECT_EQ(rng.next(), 0x15780b2e0c2ec716ULL);
  EXPECT_EQ(rng.next(), 0x6104d9866d113a7eULL);
  EXPECT_EQ(rng.next(), 0xae17533239e499a1ULL);
  EXPECT_EQ(rng.next(), 0xecb8ad4703b360a1ULL);
}

TEST(Xoshiro256ss, SameSeedSameStreamDifferentSeedDifferentStream) {
  Xoshiro256ss a(123);
  Xoshiro256ss b(123);
  Xoshiro256ss c(124);
  for (int i = 0; i < 1000; ++i) {
    const auto x = a.next();
    EXPECT_EQ(x, b.next());
    EXPECT_NE(x, c.next());
  }
}

TEST(Distributions, UniformBelowPinned) {
  constexpr std::array<std::uint64_t, 12> kExpected{4, 4, 8, 4, 4, 1, 6, 6, 8, 9, 3, 6};
  Xoshiro256ss rng(7);
  for (const std::uint64_t expected : kExpected) EXPECT_EQ(uniform_below(rng, 10), expected);
}

TEST(Distributions, UniformIntPinned) {
  Xoshiro256ss rng(7);
  for (const std::int64_t expected : {1, -3, 5, 3, -2, -4, -4, 4, 5, -3, 4, 0}) {
    EXPECT_EQ(uniform_int(rng, -5, 5), expected);
  }
}

TEST(Distributions, UniformIntFullRangePinned) {
  Xoshiro256ss rng(9);
  constexpr auto lo = std::numeric_limits<std::int64_t>::min();
  constexpr auto hi = std::numeric_limits<std::int64_t>::max();
  EXPECT_EQ(uniform_int(rng, lo, hi), -9175715986142551968LL);
  EXPECT_EQ(uniform_int(rng, lo, hi), -4584211946641622023LL);
}

TEST(Distributions, UniformIntSinglePoint) {
  Xoshiro256ss rng(1);
  for (int i = 0; i < 100; ++i) EXPECT_EQ(uniform_int(rng, 17, 17), 17);
}

TEST(Distributions, UniformBelowStaysInRangeIncludingHugeBounds) {
  Xoshiro256ss rng(5);
  // 2^63 + 1 rejects almost half of all raw draws: exercises the rejection loop.
  constexpr std::uint64_t huge = (std::uint64_t{1} << 63) + 1;
  for (int i = 0; i < 10'000; ++i) {
    EXPECT_LT(uniform_below(rng, 3), 3U);
    EXPECT_LT(uniform_below(rng, huge), huge);
    EXPECT_EQ(uniform_below(rng, 1), 0U);
  }
}

TEST(Distributions, UniformBelowIsRoughlyFlat) {
  // Deterministic (fixed seed), so this cannot flake; it only guards against gross bias.
  Xoshiro256ss rng(2026);
  std::array<int, 10> counts{};
  constexpr int kDraws = 100'000;
  for (int i = 0; i < kDraws; ++i) ++counts.at(uniform_below(rng, 10));
  for (const int count : counts) {
    EXPECT_GT(count, kDraws / 10 * 95 / 100);
    EXPECT_LT(count, kDraws / 10 * 105 / 100);
  }
}

TEST(Distributions, BernoulliExtremes) {
  Xoshiro256ss rng(3);
  for (int i = 0; i < 1000; ++i) {
    EXPECT_FALSE(bernoulli(rng, 0, 7));
    EXPECT_TRUE(bernoulli(rng, 7, 7));
  }
}

TEST(Distributions, WeightedIndexPinnedAndNeverPicksZeroWeight) {
  constexpr std::array<std::uint64_t, 4> weights{1, 0, 3, 6};
  constexpr std::array<std::size_t, 12> kExpected{3, 2, 3, 0, 0, 3, 3, 3, 3, 2, 3, 3};
  Xoshiro256ss rng(11);
  for (const std::size_t expected : kExpected) EXPECT_EQ(weighted_index(rng, weights), expected);
  for (int i = 0; i < 10'000; ++i) EXPECT_NE(weighted_index(rng, weights), 1U);
}

}  // namespace
}  // namespace lob
