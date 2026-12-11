#include "lob/sim/feed.hpp"

#include <cstddef>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "lob/events.hpp"
#include "lob/types.hpp"

namespace lob::sim {

namespace {

std::string id_text(OrderId id) { return "order " + std::to_string(id); }

}  // namespace

FeedBatch FeedPublisher::publish(Seq cmd_seq, TimeNs time, std::span<const Event> events) {
  FeedBatch batch{.cmd_seq = cmd_seq, .time = time, .messages = {}};
  const auto push = [&](FeedType type, OrderId id, Side side, Price price, Qty qty, Qty leaves) {
    batch.messages.push_back(FeedMessage{.feed_seq = ++last_seq_,
                                         .cmd_seq = cmd_seq,
                                         .time = time,
                                         .type = type,
                                         .order_id = id,
                                         .side = side,
                                         .price = price,
                                         .qty = qty,
                                         .leaves = leaves});
  };
  for (const Event& e : events) {
    switch (e.type) {
      case EventType::Rested:
        push(FeedType::Add, e.order_id, e.side, e.price, e.qty, e.qty);
        break;
      case EventType::Trade:  // the maker's side of the fill; the taker stays anonymous
        push(FeedType::Execute, e.other_order_id, opposite(e.side), e.price, e.qty, e.other_leaves);
        break;
      case EventType::Reduced:
        push(FeedType::Reduce, e.order_id, e.side, e.price, e.qty, e.leaves);
        break;
      case EventType::Cancelled:
      case EventType::Replaced:
        push(FeedType::Delete, e.order_id, e.side, e.price, e.qty, 0);
        break;
      case EventType::Ack:
      case EventType::Reject:
      case EventType::Expired:
        break;
    }
  }
  return batch;
}

std::optional<std::string> FeedBook::apply(const FeedMessage& m) {
  if (m.feed_seq != last_feed_seq_ + 1) {
    return "feed sequence gap: expected " + std::to_string(last_feed_seq_ + 1) + ", got " +
           std::to_string(m.feed_seq);
  }
  std::optional<std::string> problem;
  switch (m.type) {
    case FeedType::Add:
      problem = add(m);
      break;
    case FeedType::Execute:
    case FeedType::Reduce:
      problem = take(m, m.qty, m.leaves);
      break;
    case FeedType::Delete:
      problem =
          m.leaves != 0
              ? std::optional<std::string>(id_text(m.order_id) + ": DELETE with non-zero leaves")
              : take(m, m.qty, 0);
      break;
    default:
      problem = "unknown feed message type " + std::to_string(static_cast<int>(m.type));
  }
  if (problem) return "feed seq " + std::to_string(m.feed_seq) + ": " + *problem;
  last_feed_seq_ = m.feed_seq;
  last_cmd_seq_ = m.cmd_seq;
  return std::nullopt;
}

std::optional<std::string> FeedBook::apply(const FeedBatch& batch) {
  for (const FeedMessage& m : batch.messages) {
    if (auto problem = apply(m)) return problem;
  }
  last_cmd_seq_ = std::max(last_cmd_seq_, batch.cmd_seq);
  return std::nullopt;
}

std::optional<std::string> FeedBook::add(const FeedMessage& m) {
  if (m.side != Side::Buy && m.side != Side::Sell) return id_text(m.order_id) + ": invalid side";
  if (m.price <= 0 || m.qty <= 0 || m.leaves != m.qty) {
    return id_text(m.order_id) + ": ADD needs a positive price and qty, with leaves = qty";
  }
  if (orders_.contains(m.order_id)) return id_text(m.order_id) + ": added twice";
  Level& lvl = m.side == Side::Buy ? bids_[m.price] : asks_[m.price];
  lvl.fifo.push_back(m.order_id);
  lvl.total += m.qty;
  orders_.emplace(m.order_id, Resting{.side = m.side,
                                      .price = m.price,
                                      .leaves = m.qty,
                                      .position = std::prev(lvl.fifo.end())});
  return std::nullopt;
}

std::optional<std::string> FeedBook::take(const FeedMessage& m, Qty removed, Qty leaves_after) {
  const auto it = orders_.find(m.order_id);
  if (it == orders_.end()) return id_text(m.order_id) + ": not on the book";
  Resting& order = it->second;
  if (order.side != m.side || order.price != m.price) {
    return id_text(m.order_id) + ": side or price differs from the book";
  }
  if (removed <= 0 || leaves_after < 0 || order.leaves - removed != leaves_after) {
    return id_text(m.order_id) + ": leaves " + std::to_string(order.leaves) + " minus " +
           std::to_string(removed) + " is not " + std::to_string(leaves_after);
  }
  Level* lvl = level(order.side, order.price);
  lvl->total -= removed;
  order.leaves = leaves_after;
  if (leaves_after == 0) {
    lvl->fifo.erase(order.position);
    const Side side = order.side;
    const Price price = order.price;
    orders_.erase(it);
    erase_if_empty(side, price);
  }
  return std::nullopt;
}

FeedBook::Level* FeedBook::level(Side side, Price price) {
  if (side == Side::Buy) {
    const auto it = bids_.find(price);
    return it == bids_.end() ? nullptr : &it->second;
  }
  const auto it = asks_.find(price);
  return it == asks_.end() ? nullptr : &it->second;
}

void FeedBook::erase_if_empty(Side side, Price price) {
  if (side == Side::Buy) {
    if (const auto it = bids_.find(price); it != bids_.end() && it->second.fifo.empty()) {
      bids_.erase(it);
    }
  } else if (const auto it = asks_.find(price); it != asks_.end() && it->second.fifo.empty()) {
    asks_.erase(it);
  }
}

TopOfBook FeedBook::top() const {
  TopOfBook top;
  if (!bids_.empty()) {
    top.bid_price = bids_.begin()->first;
    top.bid_qty = bids_.begin()->second.total;
  }
  if (!asks_.empty()) {
    top.ask_price = asks_.begin()->first;
    top.ask_qty = asks_.begin()->second.total;
  }
  return top;
}

Price FeedBook::best(Side side, OrderId exclude) const {
  const auto first = [exclude](const auto& levels) -> Price {
    for (const auto& [price, level] : levels) {
      if (level.fifo.size() > 1 || level.fifo.front() != exclude) return price;
    }
    return 0;
  };
  return side == Side::Buy ? first(bids_) : first(asks_);
}

std::vector<FeedLevel> FeedBook::levels(Side side) const {
  std::vector<FeedLevel> out;
  const auto copy = [&out](const auto& ladder) {
    for (const auto& [price, lvl] : ladder) {
      out.push_back(FeedLevel{.price = price,
                              .total = lvl.total,
                              .orders = std::vector<OrderId>(lvl.fifo.begin(), lvl.fifo.end())});
    }
  };
  if (side == Side::Buy) {
    copy(bids_);
  } else {
    copy(asks_);
  }
  return out;
}

std::optional<std::string> FeedBook::compare(const Snapshot& engine) const {
  const auto compare_side = [this](const auto& mine, const std::vector<LevelEntry>& theirs,
                                   const std::string& name) -> std::optional<std::string> {
    if (mine.size() != theirs.size()) {
      return name + ": the feed book has " + std::to_string(mine.size()) + " levels, the engine " +
             std::to_string(theirs.size());
    }
    auto it = mine.begin();
    for (const LevelEntry& expected : theirs) {
      const auto& [price, lvl] = *it++;
      const std::string where = name + " level " + std::to_string(expected.price) + ": ";
      if (price != expected.price)
        return where + "the feed book has price " + std::to_string(price);
      if (lvl.fifo.size() != expected.orders.size()) {
        return where + "the feed book has " + std::to_string(lvl.fifo.size()) +
               " orders, the engine " + std::to_string(expected.orders.size());
      }
      std::size_t i = 0;
      for (const OrderId id : lvl.fifo) {
        const OrderEntry& order = expected.orders[i++];
        if (id != order.order_id) {
          return where + "FIFO position " + std::to_string(i) + " is " + id_text(id) +
                 " on the feed, " + id_text(order.order_id) + " in the engine";
        }
        if (orders_.at(id).leaves != order.leaves) {
          return where + id_text(id) + " has leaves " + std::to_string(orders_.at(id).leaves) +
                 " on the feed, " + std::to_string(order.leaves) + " in the engine";
        }
      }
    }
    return std::nullopt;
  };
  if (auto d = compare_side(bids_, engine.bids, "bids")) return d;
  return compare_side(asks_, engine.asks, "asks");
}

}  // namespace lob::sim
