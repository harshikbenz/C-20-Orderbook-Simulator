#pragma once

// FNV-1a 64-bit over an explicit little-endian byte encoding (docs/semantics.md section 10).
//
// Why not std::hash: its results are implementation-defined and differ between libc++ (macOS) and
// libstdc++ (Linux). State and workload hashes must be identical on every platform, so the
// algorithm and the byte layout are both fixed here.

#include <cstdint>
#include <string_view>

namespace lob {

class Fnv1a64 {
 public:
  static constexpr std::uint64_t kOffsetBasis = 0xcbf29ce484222325ULL;
  static constexpr std::uint64_t kPrime = 0x00000100000001b3ULL;

  constexpr void byte(std::uint8_t value) noexcept {
    state_ ^= value;
    state_ *= kPrime;
  }
  constexpr void u8(std::uint8_t value) noexcept { byte(value); }
  constexpr void u32(std::uint32_t value) noexcept {
    for (unsigned shift = 0; shift < 32U; shift += 8U) {
      byte(static_cast<std::uint8_t>(value >> shift));
    }
  }
  constexpr void u64(std::uint64_t value) noexcept {
    for (unsigned shift = 0; shift < 64U; shift += 8U) {
      byte(static_cast<std::uint8_t>(value >> shift));
    }
  }
  // Two's complement bit pattern (guaranteed by C++20).
  constexpr void i64(std::int64_t value) noexcept { u64(static_cast<std::uint64_t>(value)); }
  constexpr void boolean(bool value) noexcept { byte(value ? 1U : 0U); }
  constexpr void text(std::string_view value) noexcept {
    for (const char c : value) byte(static_cast<std::uint8_t>(c));
  }

  [[nodiscard]] constexpr std::uint64_t value() const noexcept { return state_; }

 private:
  std::uint64_t state_{kOffsetBasis};
};

[[nodiscard]] constexpr std::uint64_t fnv1a64(std::string_view bytes) noexcept {
  Fnv1a64 hasher;
  hasher.text(bytes);
  return hasher.value();
}

}  // namespace lob
