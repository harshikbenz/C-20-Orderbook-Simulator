#pragma once

// Counts heap allocations (gate LOB-A11). alloc_counter.cpp replaces the global operator new and
// delete for the whole program, so it is linked only into the lob_alloc_tests executable: every
// allocation made through operator new (standard containers included) is counted, from any code.
//
// Typical use: take counts() before and after a call and compare.

#include <cstdint>

namespace lob::alloc {

struct Counts {
  std::uint64_t allocations = 0;    // calls to any operator new
  std::uint64_t deallocations = 0;  // calls to any operator delete with a non-null pointer
  std::uint64_t bytes = 0;          // bytes requested from operator new
  friend bool operator==(const Counts&, const Counts&) = default;
};

// Totals since the program started.
[[nodiscard]] Counts counts() noexcept;

// The allocations made between construction and since(); for one scope.
class Scope {
 public:
  Scope() noexcept : start_(counts()) {}
  [[nodiscard]] Counts since() const noexcept {
    const Counts now = counts();
    return {now.allocations - start_.allocations, now.deallocations - start_.deallocations,
            now.bytes - start_.bytes};
  }

 private:
  Counts start_;
};

}  // namespace lob::alloc
