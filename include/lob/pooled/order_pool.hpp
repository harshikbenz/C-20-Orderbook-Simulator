#pragma once

// Fixed-capacity storage for resting orders (spec section 05, "Optimized implementation").
//
// Every slot is allocated when the pool is built; acquire() and release() never allocate. Free
// slots form an intrusive singly-linked list through their `next` field, so reuse is LIFO and O(1).
// Live slots are linked by the engine into per-level FIFOs through `prev` / `next`: slot indices,
// not pointers, so the whole book can be copied or moved without fixing anything up.
//
// A Handle names a slot *and* the generation it had when acquired. release() bumps the
// generation, so a handle kept past the release of its order no longer resolves (get() returns
// nullptr), even after the slot is reused for a different order. The engine never keeps such a
// handle (an order leaves the ID index before its slot is released); the check makes a stale
// handle detectable rather than silently aliasing a new order. The generation is 32 bits and
// wraps after 2^32 reuses of one slot.

#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include "lob/types.hpp"

namespace lob::pooled {

using SlotIndex = std::uint32_t;
inline constexpr SlotIndex kNoSlot = std::numeric_limits<SlotIndex>::max();

struct Handle {
  SlotIndex slot = kNoSlot;
  std::uint32_t generation = 0;
  friend bool operator==(const Handle&, const Handle&) = default;
};

// One resting order. `level` and the FIFO links are owned by the engine.
struct OrderSlot {
  OrderId order_id{};
  ClientOrderId cl_id{};
  Price price{};
  Qty leaves{};
  ParticipantId participant{};
  std::uint32_t level{};     // the engine's index of this order's price level
  SlotIndex prev = kNoSlot;  // FIFO neighbours while live
  SlotIndex next = kNoSlot;  // FIFO neighbour while live; next free slot while free
  std::uint32_t generation = 0;
  Side side{};
  bool live = false;
};

class OrderPool {
 public:
  // Allocates `capacity` slots; nothing allocates afterwards. Slots are handed out 0, 1, 2, ...
  explicit OrderPool(std::uint32_t capacity) : slots_(capacity) {
    for (SlotIndex i = 0; i < capacity; ++i) slots_[i].next = i + 1 < capacity ? i + 1 : kNoSlot;
    free_head_ = capacity > 0 ? 0 : kNoSlot;
  }

  // A free slot, reset and marked live, or nullopt if every slot is in use.
  [[nodiscard]] std::optional<Handle> acquire() noexcept {
    if (free_head_ == kNoSlot) return std::nullopt;
    const SlotIndex index = free_head_;
    OrderSlot& slot = slots_[index];
    free_head_ = slot.next;
    const std::uint32_t generation = slot.generation;
    slot = OrderSlot{};
    slot.generation = generation;
    slot.live = true;
    ++live_;
    return Handle{index, generation};
  }

  // Returns a live slot to the free list; every handle to it becomes stale.
  void release(SlotIndex index) noexcept {
    OrderSlot& slot = slots_[index];
    slot.live = false;
    ++slot.generation;
    slot.prev = kNoSlot;
    slot.next = free_head_;
    free_head_ = index;
    --live_;
  }

  // The slot `handle` names, or nullptr if the handle is stale or out of range.
  [[nodiscard]] OrderSlot* get(Handle handle) noexcept {
    return resolves(handle) ? &slots_[handle.slot] : nullptr;
  }
  [[nodiscard]] const OrderSlot* get(Handle handle) const noexcept {
    return resolves(handle) ? &slots_[handle.slot] : nullptr;
  }

  // Unchecked access by index, for links the engine itself maintains.
  [[nodiscard]] OrderSlot& operator[](SlotIndex index) noexcept { return slots_[index]; }
  [[nodiscard]] const OrderSlot& operator[](SlotIndex index) const noexcept {
    return slots_[index];
  }

  [[nodiscard]] std::uint32_t capacity() const noexcept {
    return static_cast<std::uint32_t>(slots_.size());
  }
  [[nodiscard]] std::uint32_t live() const noexcept { return live_; }

  // Walks the free list: true if it holds exactly the non-live slots, each once. O(capacity);
  // for tests.
  [[nodiscard]] bool free_list_consistent() const {
    std::vector<bool> seen(slots_.size(), false);
    std::uint64_t free = 0;
    for (SlotIndex i = free_head_; i != kNoSlot; i = slots_[i].next) {
      if (i >= slots_.size() || seen[i] || slots_[i].live) return false;
      seen[i] = true;
      ++free;
    }
    return free + live_ == slots_.size();
  }

 private:
  [[nodiscard]] bool resolves(Handle handle) const noexcept {
    return handle.slot < slots_.size() && slots_[handle.slot].live &&
           slots_[handle.slot].generation == handle.generation;
  }

  std::vector<OrderSlot> slots_;
  SlotIndex free_head_ = kNoSlot;
  std::uint32_t live_ = 0;
};

}  // namespace lob::pooled
