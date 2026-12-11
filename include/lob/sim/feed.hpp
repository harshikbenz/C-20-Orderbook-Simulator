#pragma once

// The public market-data feed (gate LOB-A9) and the client-side book rebuilt from it.
//
// The feed is order by order ("L3"): every resting order is visible with its exchange order ID,
// price and remaining quantity, but never its owner. It carries no participant or client order
// ID, so a subscriber learns the queue but not who is in it.
//
//   engine event   feed message                   client book
//   RESTED         ADD     order_id side price qty    append to the level's FIFO
//   TRADE          EXECUTE maker id, maker side,      maker leaves -> leaves (removed at 0)
//                          price, qty, leaves
//   REDUCED        REDUCE  order_id, qty, leaves      leaves -> leaves
//   CANCELLED      DELETE  order_id, qty              removed
//   REPLACED       DELETE  old order_id, qty          removed (the new order follows as ADD)
//   ACK, REJECT, EXPIRED   nothing: those orders never rested, or nothing changed
//
// Every message has a feed sequence number, contiguous from 1, and the command sequence and
// exchange time it came from. The messages of one command are published, and delivered, as one
// batch, so a subscriber never sees a command half applied. Gate A9: the book a client rebuilds
// from the feed equals the engine's book (levels, FIFO order, leaves) after every command.

#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "lob/book.hpp"
#include "lob/events.hpp"
#include "lob/snapshot.hpp"
#include "lob/types.hpp"

namespace lob::sim {

using FeedSeq = std::uint64_t;

enum class FeedType : std::uint8_t { Add = 1, Execute = 2, Reduce = 3, Delete = 4 };

struct FeedMessage {
  FeedSeq feed_seq{};
  Seq cmd_seq{};
  TimeNs time{};
  FeedType type{};
  OrderId order_id{};  // the resting order (the maker, for EXECUTE)
  Side side{};         // that order's side
  Price price{};       // its price; the execution price for EXECUTE
  Qty qty{};           // ADD: resting qty; EXECUTE: fill qty; REDUCE, DELETE: qty removed
  Qty leaves{};        // the order's remaining qty after the message (0 for DELETE)
  friend bool operator==(const FeedMessage&, const FeedMessage&) = default;
};

// The messages one command produced, in event order.
struct FeedBatch {
  Seq cmd_seq{};
  TimeNs time{};
  std::vector<FeedMessage> messages;
};

// Turns one command's engine events into its feed batch. Keeps only the feed sequence.
class FeedPublisher {
 public:
  [[nodiscard]] FeedBatch publish(Seq cmd_seq, TimeNs time, std::span<const Event> events);
  [[nodiscard]] FeedSeq last_seq() const noexcept { return last_seq_; }

 private:
  FeedSeq last_seq_ = 0;
};

// One price level as a client sees it: price, then the orders in time priority.
struct FeedLevel {
  Price price{};
  Qty total{};
  std::vector<OrderId> orders;
};

// The book a subscriber rebuilds from the feed. Built on standard containers: it runs on the
// client side, outside the matching core, so it may allocate.
class FeedBook {
 public:
  // Applies one message. Returns a description of the problem if the message does not fit the
  // book (a sequence gap, an unknown order, a side, price or quantity that disagrees), in which
  // case the book is unchanged. A correct feed never produces one.
  std::optional<std::string> apply(const FeedMessage& message);
  std::optional<std::string> apply(const FeedBatch& batch);

  [[nodiscard]] TopOfBook top() const;
  // The best price on `side` among levels holding some order other than `exclude`: the market
  // without our own quote. 0 if there is none.
  [[nodiscard]] Price best(Side side, OrderId exclude) const;
  // Levels on one side, best first.
  [[nodiscard]] std::vector<FeedLevel> levels(Side side) const;
  [[nodiscard]] std::size_t orders() const noexcept { return orders_.size(); }
  [[nodiscard]] FeedSeq last_feed_seq() const noexcept { return last_feed_seq_; }
  [[nodiscard]] Seq last_cmd_seq() const noexcept { return last_cmd_seq_; }

  // Where this book differs from the engine's snapshot (prices, FIFO order, order IDs, leaves;
  // participants and client IDs are not on the feed), or nullopt if it is the same book.
  [[nodiscard]] std::optional<std::string> compare(const Snapshot& engine) const;

 private:
  struct Level {
    Qty total{};
    std::list<OrderId> fifo;
  };
  struct Resting {
    Side side{};
    Price price{};
    Qty leaves{};
    std::list<OrderId>::iterator position;
  };
  using Bids = std::map<Price, Level, std::greater<>>;
  using Asks = std::map<Price, Level, std::less<>>;

  std::optional<std::string> add(const FeedMessage& m);
  std::optional<std::string> take(const FeedMessage& m, Qty removed, Qty leaves_after);
  Level* level(Side side, Price price);
  void erase_if_empty(Side side, Price price);

  Bids bids_;
  Asks asks_;
  std::unordered_map<OrderId, Resting> orders_;
  FeedSeq last_feed_seq_ = 0;
  Seq last_cmd_seq_ = 0;
};

}  // namespace lob::sim
