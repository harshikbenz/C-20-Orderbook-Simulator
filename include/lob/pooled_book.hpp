#pragma once

// The pooled matching engine: the same contract as ReferenceBook (docs/semantics.md), with every
// byte of book memory allocated up front, so apply() never allocates (gate LOB-A11).
//
//   orders        OrderPool: one preallocated slot per possible live order; each price level's
//                 FIFO is a doubly-linked list through slot indices (intrusive, no nodes)
//   ID index      IdIndex: bounded open-addressed table (participant, cl_id) -> slot handle
//   price levels  a preallocated Level array plus, per side, a sorted array of (price, level)
//                 kept worst first, so the best price is at the back
//   events        one buffer reserved for the largest possible command (every resting order
//                 traded: max_live_orders + 3 events)
//
// Cost of the level arrays: the best level is at the back, so matching, removing an emptied best
// level, and adding a level at or near the touch are O(1) or close to it. Adding or removing a
// level d positions behind the best costs O(log L) to find plus O(d) to shift; a sorted array
// trades that for contiguous, allocation-free storage (docs/design.md).
//
// Ownership: the book owns the pool, index, level arrays and event buffer by value, and refers to
// orders and levels only by index, so it can be copied or moved like a value. Events are copies
// delivered after the command finishes; no pointer or index into the book escapes.
//
// Memory is proportional to the configured capacity, whether it is used or not. Per order slot:
// 56 bytes of slot, 112 of event buffer, and 48 to 96 of ID index (24-byte entries, a power-of-two
// table of at least two per slot). Per price level: 68 bytes. About 24 MB at the default capacity
// (docs/design.md).
//
// Exceptions: only the constructors throw (std::bad_alloc included). apply_command() is noexcept:
// it changes only containers whose room was reserved, holding trivially copyable elements.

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
#include "lob/pooled/order_pool.hpp"
#include "lob/snapshot.hpp"
#include "lob/types.hpp"

namespace lob {

class PooledBook {
 public:
  // An empty book with all memory allocated. Throws std::invalid_argument if validate(config)
  // reports a problem, or std::bad_alloc if the capacity does not fit in memory.
  explicit PooledBook(EngineConfig config);
  // The book a snapshot describes; snapshot() returns `snapshot` exactly. Throws
  // std::invalid_argument if validate(snapshot, config) reports a problem.
  PooledBook(EngineConfig config, const Snapshot& snapshot);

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
  [[nodiscard]] std::size_t price_levels() const noexcept { return bids_.size() + asks_.size(); }

  // Full structural self-check: FIFO links, level totals and counts, index, level order, free
  // lists' counts, crossing. Returns the first violation. O(live orders + levels); for tests.
  [[nodiscard]] std::optional<std::string> check_invariants() const;

 private:
  using SlotIndex = pooled::SlotIndex;
  using LevelIndex = std::uint32_t;

  struct Level {
    Price price{};
    Qty total{};  // sum of the leaves of its orders
    SlotIndex head = pooled::kNoSlot;
    SlotIndex tail = pooled::kNoSlot;
    std::uint32_t count = 0;  // orders in the FIFO
    Side side{};
    bool active = false;
  };
  struct LevelRef {
    Price price{};
    LevelIndex level{};
  };
  // One side's levels, ordered worst price first: the best is back().
  using Ladder = std::vector<LevelRef>;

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
  void append(LevelIndex level, SlotIndex slot);
  LevelIndex add_level(Side side, Price price, std::size_t position);
  void drop_level(LevelIndex index);
  void restore_side(Side side, const std::vector<LevelEntry>& levels);

  // The live order (participant, cl_id) names, or kNoSlot.
  [[nodiscard]] SlotIndex find_order(ParticipantId participant, ClientOrderId cl_id) const;
  // Position in `side`'s ladder of the first level that is not worse than `price`.
  [[nodiscard]] std::size_t position_of(Side side, Price price) const;
  [[nodiscard]] bool has_level(Side side, Price price) const;
  [[nodiscard]] Ladder& ladder(Side side) noexcept { return side == Side::Buy ? bids_ : asks_; }
  [[nodiscard]] const Ladder& ladder(Side side) const noexcept {
    return side == Side::Buy ? bids_ : asks_;
  }
  [[nodiscard]] bool would_cross(Side side, Price limit) const;
  [[nodiscard]] std::optional<std::string> check_side(Side side, std::size_t& orders_seen) const;
  [[nodiscard]] std::optional<std::string> check_queue(LevelIndex index) const;
  [[nodiscard]] std::optional<std::string> check_order(SlotIndex slot, LevelIndex index) const;
  [[nodiscard]] bool consume_client_id(ParticipantId participant, ClientOrderId id);

  Event& emit(EventType type);
  Event& emit_for(EventType type, const pooled::OrderSlot& order);

  EngineConfig config_;
  pooled::OrderPool pool_;
  pooled::IdIndex index_;
  std::vector<Level> levels_;                // max_price_levels entries
  std::vector<LevelIndex> free_levels_;      // stack of inactive level indices
  Ladder bids_;                              // ascending price: best (highest) at the back
  Ladder asks_;                              // descending price: best (lowest) at the back
  std::vector<ClientOrderId> client_marks_;  // indexed by participant ID

  Seq last_seq_{};
  EventSeq last_event_seq_{};
  OrderId last_order_id_{};

  // Per-command scratch.
  Seq current_seq_{};
  CommandKind current_kind_{};
  std::vector<Event> events_;  // capacity max_live_orders + 3, reserved at construction
};

static_assert(OrderBook<PooledBook>);

}  // namespace lob
