#pragma once

// The core of the preallocated engines: the same contract as ReferenceBook (docs/semantics.md),
// with every byte of book memory allocated up front, so apply() never allocates (gate LOB-A11).
// It is parameterised by where price levels live (a LevelStore, pooled/level.hpp):
//
//   PooledBook = Engine<SortedLevels>  sorted arrays of levels, best price at the back
//   LadderBook = Engine<TickLevels>    one level per tick of the price band, bitmaps for the best
//
// Everything else is shared:
//
//   orders        OrderPool: one preallocated slot per possible live order; each price level's
//                 FIFO is a doubly-linked list through slot indices (intrusive, no nodes)
//   ID index      IdIndex: bounded open-addressed table (participant, cl_id) -> slot handle
//   events        one buffer reserved for the largest possible command (every resting order
//                 traded: max_live_orders + 3 events)
//
// Ownership: the book owns the pool, index, levels and event buffer by value, and refers to orders
// and levels only by index, so it can be copied or moved like a value. Events are copies delivered
// after the command finishes; no pointer or index into the book escapes.
//
// Memory is proportional to the configured capacity (and, for TickLevels, to the price band),
// whether it is used or not. Per order slot: 56 bytes of slot, 112 of event buffer, and 48 to 96
// of ID index (24-byte entries, a power-of-two table of at least two per slot). About 24 MB at the
// default capacity, plus the level store (docs/design.md).
//
// Exceptions: only the constructors throw (std::bad_alloc included). apply_command() is noexcept:
// it changes only containers whose room was reserved, holding trivially copyable elements.
//
// The member functions are defined in src/pooled/engine.cpp and instantiated there for both
// stores.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "lob/book.hpp"
#include "lob/commands.hpp"
#include "lob/config.hpp"
#include "lob/events.hpp"
#include "lob/pooled/id_index.hpp"
#include "lob/pooled/level.hpp"
#include "lob/pooled/order_pool.hpp"
#include "lob/snapshot.hpp"
#include "lob/types.hpp"

namespace lob::pooled {

template <LevelStore Levels>
class Engine {
 public:
  // An empty book with all memory allocated. Throws std::invalid_argument if validate(config)
  // reports a problem or the level store cannot represent the price band, or std::bad_alloc if
  // the capacity does not fit in memory.
  explicit Engine(EngineConfig config);
  // The book a snapshot describes; snapshot() returns `snapshot` exactly. Throws
  // std::invalid_argument if validate(snapshot, config) reports a problem.
  Engine(EngineConfig config, const Snapshot& snapshot);

  // Applies one command, then delivers all of its events to `sink` in order. Never allocates:
  // every container it touches was sized for the worst case at construction. Only the sink can
  // throw, and by then the command is complete.
  template <EventSink S>
  ApplyResult apply(const Envelope& envelope, S& sink) {
    events_.clear();
    const ApplyResult result = apply_command(envelope);
    for (const Event& event : events_) sink.on_event(event);
    return result;
  }

  [[nodiscard]] TopOfBook top() const;
  [[nodiscard]] Snapshot snapshot() const;
  [[nodiscard]] const EngineConfig& config() const noexcept { return config_; }
  [[nodiscard]] std::size_t live_orders() const noexcept { return pool_.live(); }
  [[nodiscard]] std::size_t price_levels() const noexcept { return levels_.size(); }

  // Full structural self-check: FIFO links, level totals and counts, index, level order, the
  // level store's own structures, crossing. Returns the first violation. For tests: O(live orders
  // + levels), plus O(ticks) for TickLevels.
  [[nodiscard]] std::optional<std::string> check_invariants() const;

 private:
  // An accepted incoming order while it is being matched.
  struct Taker {
    OrderId order_id{};
    ParticipantId participant{};
    ClientOrderId cl_id{};
    Side side{};
    Price limit{};  // 0 for market orders
    bool market{false};
    bool may_rest{false};  // GTC limit
    Qty leaves{};
  };

  // Returns `config` if validate() accepts it; throws std::invalid_argument otherwise.
  static EngineConfig checked(EngineConfig config);

  ApplyResult apply_command(const Envelope& envelope) noexcept;
  RejectCode on_new(const NewOrder& command);
  RejectCode on_cancel(const Cancel& command);
  RejectCode on_reduce(const Reduce& command);
  RejectCode on_replace(const Replace& command);

  void accept(Taker& taker);  // ACK, match, then rest or expire
  bool match(Taker& taker);   // returns true if self-trade prevention stopped the order
  void rest(const Taker& taker);
  void remove(SlotIndex slot);  // unlinks, unindexes and frees one resting order
  void unlink(Level& level, SlotIndex slot);
  void append(LevelId level, SlotIndex slot);
  void restore_side(Side side, const std::vector<LevelEntry>& levels);

  // The live order (participant, cl_id) names, or kNoSlot.
  [[nodiscard]] SlotIndex find_order(ParticipantId participant, ClientOrderId cl_id) const;
  [[nodiscard]] bool would_cross(Side side, Price limit) const;
  [[nodiscard]] std::optional<std::string> check_side(Side side, std::size_t& orders_seen,
                                                      std::size_t& levels_seen) const;
  [[nodiscard]] std::optional<std::string> check_queue(LevelId index) const;
  [[nodiscard]] std::optional<std::string> check_order(SlotIndex slot, LevelId index) const;
  [[nodiscard]] bool consume_client_id(ParticipantId participant, ClientOrderId id);

  Event& emit(EventType type);
  Event& emit_for(EventType type, const OrderSlot& order);

  EngineConfig config_;
  Levels levels_;  // before the pool: a price band the store refuses fails before big allocations
  OrderPool pool_;
  IdIndex index_;
  std::vector<ClientOrderId> client_marks_;  // indexed by participant ID

  Seq last_seq_{};
  EventSeq last_event_seq_{};
  OrderId last_order_id_{};

  // Per-command scratch.
  Seq current_seq_{};
  CommandKind current_kind_{};
  std::vector<Event> events_;  // capacity max_live_orders + 3, reserved at construction
};

}  // namespace lob::pooled
