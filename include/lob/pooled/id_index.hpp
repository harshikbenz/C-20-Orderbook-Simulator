#pragma once

// The pooled engine's ID index: (participant, client order ID) -> Handle of the resting order.
//
// A bounded open-addressed hash table (spec section 05: a reserved std::unordered_map still
// allocates a node per insert, so it cannot back a zero-allocation claim). The table is allocated
// once, at a power-of-two size of at least twice the maximum number of entries, so the load factor
// never exceeds 1/2 and every probe sequence ends at an empty slot.
//
// Collisions use linear probing: the slots after a key's home slot are tried in order, which keeps
// a lookup within one or two cache lines in the common case. Deletion uses backward shifting
// instead of tombstones: later entries of the same probe run are moved back into the hole, so the
// table never fills with dead markers and lookups never slow down as orders come and go.
//
// The hash is a fixed SplitMix64 mix: deterministic, but not keyed. A participant who chose client
// IDs to collide on purpose could lengthen its own probe runs (docs/limitations.md).

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "lob/pooled/order_pool.hpp"
#include "lob/types.hpp"

namespace lob::pooled {

class IdIndex {
 public:
  // Room for `max_entries` keys. Allocates the table here and nowhere else.
  explicit IdIndex(std::uint32_t max_entries)
      : table_(std::bit_ceil(std::max<std::size_t>(2 * std::size_t{max_entries}, 8))),
        mask_(table_.size() - 1),
        max_entries_(max_entries) {}

  [[nodiscard]] std::optional<Handle> find(ParticipantId participant,
                                           ClientOrderId cl_id) const noexcept {
    for (std::size_t i = home(participant, cl_id);; i = (i + 1) & mask_) {
      const Entry& e = table_[i];
      if (e.participant == kEmpty) return std::nullopt;
      if (e.participant == participant && e.cl_id == cl_id) return e.handle;
    }
  }

  // Adds a key that is not present. Precondition: size() < max_entries() and participant != 0.
  void insert(ParticipantId participant, ClientOrderId cl_id, Handle handle) noexcept {
    std::size_t i = home(participant, cl_id);
    while (table_[i].participant != kEmpty) i = (i + 1) & mask_;
    table_[i] = Entry{cl_id, participant, handle};
    ++size_;
  }

  // Removes the key; returns false if it was not present.
  bool erase(ParticipantId participant, ClientOrderId cl_id) noexcept {
    std::size_t hole = home(participant, cl_id);
    for (;; hole = (hole + 1) & mask_) {
      const Entry& e = table_[hole];
      if (e.participant == kEmpty) return false;
      if (e.participant == participant && e.cl_id == cl_id) break;
    }
    // Backward shift: an entry later in the run moves into the hole unless its home lies
    // cyclically in (hole, j], where moving it would put it before its own home.
    for (std::size_t j = (hole + 1) & mask_; table_[j].participant != kEmpty; j = (j + 1) & mask_) {
      const std::size_t k = home(table_[j].participant, table_[j].cl_id);
      const bool home_in_between = hole <= j ? (hole < k && k <= j) : (hole < k || k <= j);
      if (!home_in_between) {
        table_[hole] = table_[j];
        hole = j;
      }
    }
    table_[hole] = Entry{};
    --size_;
    return true;
  }

  [[nodiscard]] std::uint32_t size() const noexcept { return size_; }
  [[nodiscard]] std::uint32_t max_entries() const noexcept { return max_entries_; }
  [[nodiscard]] std::size_t table_size() const noexcept { return table_.size(); }

  // The longest distance of any entry from its home slot. O(table size); for tests.
  [[nodiscard]] std::size_t longest_probe() const noexcept {
    std::size_t longest = 0;
    for (std::size_t i = 0; i < table_.size(); ++i) {
      const Entry& e = table_[i];
      if (e.participant == kEmpty) continue;
      longest = std::max(longest, (i - home(e.participant, e.cl_id)) & mask_);
    }
    return longest;
  }

 private:
  static constexpr ParticipantId kEmpty = 0;  // valid participants start at 1

  struct Entry {
    ClientOrderId cl_id{};
    ParticipantId participant{kEmpty};
    Handle handle;
  };

  [[nodiscard]] std::size_t home(ParticipantId participant, ClientOrderId cl_id) const noexcept {
    std::uint64_t z = (cl_id * 0x9e3779b97f4a7c15ULL) ^ participant;  // SplitMix64 finaliser
    z = (z ^ (z >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27U)) * 0x94d049bb133111ebULL;
    return static_cast<std::size_t>(z ^ (z >> 31U)) & mask_;
  }

  std::vector<Entry> table_;
  std::size_t mask_;
  std::uint32_t size_ = 0;
  std::uint32_t max_entries_;
};

}  // namespace lob::pooled
