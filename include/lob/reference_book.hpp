#pragma once

// The reference matching engine: the readable implementation and the oracle that every faster
// engine is differential-tested against (spec section 05). It favours clarity over speed:
//
//   price levels  std::map<Price, Level> per side; bids iterate highest first, asks lowest first
//   time priority std::list<Order> per level (stable iterators, O(1) removal anywhere)
//   ID index      std::unordered_map<(participant, cl_id), {level iterator, order iterator}>
//
// Ownership: the book owns every level, order and index entry. Events are value copies delivered
// after the command finishes; no pointer or iterator into the book ever escapes.
//
// Memory: logical capacity (max live orders, max price levels) is enforced exactly as the contract
// says, before any trade. Physical allocation failure is NOT handled here: the standard containers
// allocate per order, and std::bad_alloc would leave the book unspecified. The pooled engine is the
// one with preallocated, bounded memory.

#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "lob/book.hpp"
#include "lob/commands.hpp"
#include "lob/config.hpp"
#include "lob/events.hpp"
#include "lob/snapshot.hpp"
#include "lob/types.hpp"

namespace lob {

class ReferenceBook {
 public:
  static constexpr std::string_view kName = "reference";

  // An empty book. Throws std::invalid_argument if validate(config) reports a problem.
  explicit ReferenceBook(EngineConfig config);
  // The book a snapshot describes, rebuilt in its canonical order (the ID index has no observable
  // order), so snapshot() returns `snapshot` exactly. Throws std::invalid_argument if
  // validate(snapshot, config) reports a problem; nothing is partially restored.
  ReferenceBook(EngineConfig config, const Snapshot& snapshot);

  // Applies one command, then delivers all of its events to `sink` in order. The sink never
  // observes a half-applied command, so a callback cannot run in the middle of matching.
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
  [[nodiscard]] std::size_t live_orders() const noexcept { return index_.size(); }
  [[nodiscard]] std::size_t price_levels() const noexcept { return bids_.size() + asks_.size(); }

  // Full structural self-check (docs/semantics.md section 9); returns the first violation found.
  // O(live orders): for tests and debugging, never on a measured path.
  [[nodiscard]] std::optional<std::string> check_invariants() const;

 private:
  struct Order {
    OrderId order_id{};
    ParticipantId participant{};
    ClientOrderId cl_id{};
    Side side{};
    Price price{};
    Qty leaves{};
  };
  struct Level {
    Qty total{};              // sum of the leaves of `orders`
    std::list<Order> orders;  // FIFO: front has time priority
  };
  // One map type for both sides, so the index can hold a single iterator type.
  struct PriceOrder {
    bool descending{false};
    bool operator()(Price a, Price b) const noexcept { return descending ? a > b : a < b; }
  };
  using LevelMap = std::map<Price, Level, PriceOrder>;

  struct OrderKey {
    ParticipantId participant{};
    ClientOrderId cl_id{};
    friend bool operator==(const OrderKey&, const OrderKey&) = default;
  };
  struct OrderKeyHash {
    std::size_t operator()(const OrderKey& key) const noexcept;
  };
  struct Locator {
    LevelMap::iterator level;
    std::list<Order>::iterator order;
  };
  using Index = std::unordered_map<OrderKey, Locator, OrderKeyHash>;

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

  ApplyResult apply_command(const Envelope& envelope);
  RejectCode on_new(const NewOrder& command);
  RejectCode on_cancel(const Cancel& command);
  RejectCode on_reduce(const Reduce& command);
  RejectCode on_replace(const Replace& command);

  void accept(Taker& taker);  // ACK, match, then rest or expire
  bool match(Taker& taker);   // returns true if self-trade prevention stopped the order
  void rest(const Taker& taker);
  void remove(Index::iterator entry);
  void restore_side(Side side, const std::vector<LevelEntry>& levels);

  [[nodiscard]] LevelMap& levels_for(Side side) noexcept {
    return side == Side::Buy ? bids_ : asks_;
  }
  [[nodiscard]] const LevelMap& levels_for(Side side) const noexcept {
    return side == Side::Buy ? bids_ : asks_;
  }
  [[nodiscard]] bool would_cross(Side side, Price limit) const;
  // One side of check_invariants(); counts the orders it walks.
  [[nodiscard]] std::optional<std::string> check_side(Side side, std::size_t& orders_seen) const;
  // Returns `true` if `id` is a fresh client ID for `participant` and consumes it.
  [[nodiscard]] bool consume_client_id(ParticipantId participant, ClientOrderId id);

  Event& emit(EventType type);
  Event& emit_for(EventType type, const Order& order);

  EngineConfig config_;
  LevelMap bids_{PriceOrder{true}};
  LevelMap asks_{PriceOrder{false}};
  Index index_;
  std::vector<ClientOrderId> client_marks_;  // indexed by participant ID

  Seq last_seq_{};
  EventSeq last_event_seq_{};
  OrderId last_order_id_{};

  // Per-command scratch.
  Seq current_seq_{};
  CommandKind current_kind_{};
  std::vector<Event> events_;
};

static_assert(OrderBook<ReferenceBook>);

}  // namespace lob
