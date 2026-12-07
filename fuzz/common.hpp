#pragma once

// Shared by the fuzz targets. A target reports a bug by aborting: libFuzzer (and the standalone
// driver) treat an abort, a sanitizer report or an escaped exception as a crash.

#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace lob::fuzz {

// Larger inputs only slow the search down; every format's lines are at most 4096 bytes anyway.
inline constexpr std::size_t kMaxInput = 8192;

[[noreturn]] inline void bug(std::string_view what) {
  std::fprintf(stderr, "fuzz target found a bug: %.*s\n", static_cast<int>(what.size()),
               what.data());
  std::abort();
}

inline void require(bool condition, std::string_view what) {
  if (!condition) bug(what);
}

}  // namespace lob::fuzz
