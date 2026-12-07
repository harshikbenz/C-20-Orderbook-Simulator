#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

#include "lob/detail/overloaded.hpp"
#include "lob/reference_book.hpp"
#include "lob/validation.hpp"

namespace lob {

std::size_t ReferenceBook::OrderKeyHash::operator()(const OrderKey& key) const noexcept {
  // SplitMix64 finaliser over both fields; any decent mix works, iteration order is never observed.
  std::uint64_t z = key.cl_id ^ (static_cast<std::uint64_t>(key.participant) << 40U);
  z = (z ^ (z >> 30U)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27U)) * 0x94d049bb133111ebULL;
  return static_cast<std::size_t>(z ^ (z >> 31U));
}

ReferenceBook::ReferenceBook(EngineConfig config) : config_(std::move(config)) {
  if (const auto problem = validate(config_)) {
    throw std::invalid_argument("invalid engine config: " + *problem);
  }
  client_marks_.assign(static_cast<std::size_t>(config_.capacity.max_participants) + 1, 0);
}

ReferenceBook::ReferenceBook(EngineConfig config, const Snapshot& snapshot)
    : ReferenceBook(std::move(config)) {
  if (const auto problem = validate(snapshot, config_)) {
    throw std::invalid_argument("invalid snapshot: " + *problem);
  }
  last_seq_ = snapshot.last_seq;
  last_event_seq_ = snapshot.last_event_seq;
  last_order_id_ = snapshot.last_order_id;
  for (const ClientIdMark& mark : snapshot.client_id_marks) {
    client_marks_[mark.participant] = mark.high_water;
  }
  restore_side(Side::Buy, snapshot.bids);
  restore_side(Side::Sell, snapshot.asks);
}

void ReferenceBook::restore_side(Side side, const std::vector<LevelEntry>& levels) {
  LevelMap& book = levels_for(side);
  for (const LevelEntry& entry : levels) {
    // Snapshot levels are best first, which is the map's own order, so each insert is at the end.
    const auto level = book.emplace_hint(book.end(), entry.price, Level{});
    for (const OrderEntry& o : entry.orders) {
      auto& fifo = level->second.orders;
      fifo.push_back(Order{o.order_id, o.participant, o.cl_id, side, entry.price, o.leaves});
      level->second.total += o.leaves;
      index_.emplace(OrderKey{o.participant, o.cl_id}, Locator{level, std::prev(fifo.end())});
    }
  }
}

// ---- command dispatch ------------------------------------------------------------------------

ApplyResult ReferenceBook::apply_command(const Envelope& envelope) {
  if (envelope.seq != last_seq_ + 1) {
    return {ApplyStatus::SequenceError, RejectCode::None, 0};
  }
  last_seq_ = envelope.seq;
  current_seq_ = envelope.seq;
  current_kind_ = kind_of(envelope.command);

  const RejectCode code = std::visit(detail::Overloaded{
                                         [this](const NewOrder& c) { return on_new(c); },
                                         [this](const Cancel& c) { return on_cancel(c); },
                                         [this](const Reduce& c) { return on_reduce(c); },
                                         [this](const Replace& c) { return on_replace(c); },
                                     },
                                     envelope.command);

  if (code != RejectCode::None) {
    // Handlers return a reject before touching the book or emitting anything.
    assert(events_.empty());
    const auto [cl_id, other_cl_id] =
        std::visit(detail::Overloaded{
                       [](const NewOrder& c) { return std::pair{c.cl_id, ClientOrderId{0}}; },
                       [](const Cancel& c) { return std::pair{c.cl_id, ClientOrderId{0}}; },
                       [](const Reduce& c) { return std::pair{c.cl_id, ClientOrderId{0}}; },
                       [](const Replace& c) { return std::pair{c.new_cl_id, c.orig_cl_id}; },
                   },
                   envelope.command);
    Event& e = emit(EventType::Reject);
    e.participant = participant_of(envelope.command);
    e.cl_id = cl_id;
    e.other_cl_id = other_cl_id;
    e.reject = code;
    return {ApplyStatus::Rejected, code, 1};
  }
  return {ApplyStatus::Applied, RejectCode::None, static_cast<std::uint32_t>(events_.size())};
}

bool ReferenceBook::consume_client_id(ParticipantId participant, ClientOrderId id) {
  ClientOrderId& mark = client_marks_[participant];
  if (id <= mark) return false;
  mark = id;
  return true;
}

// ---- NewOrder --------------------------------------------------------------------------------

RejectCode ReferenceBook::on_new(const NewOrder& c) {
  if (!is_valid_participant(c.participant, config_.capacity)) {
    return RejectCode::InvalidParticipant;
  }
  if (!consume_client_id(c.participant, c.cl_id)) return RejectCode::DuplicateClientOrderId;
  if (const RejectCode code = check_new_order_fields(c, config_.instrument);
      code != RejectCode::None) {
    return code;
  }
  if (c.post_only && would_cross(c.side, c.price)) return RejectCode::PostOnlyWouldCross;

  const bool may_rest = c.type == OrderType::Limit && c.tif == Tif::Gtc;
  if (may_rest) {
    // Conservative preflight: guarantee room for a remainder before the first fill.
    if (live_orders() >= config_.capacity.max_live_orders) {
      return RejectCode::OrderCapacityExhausted;
    }
    if (!levels_for(c.side).contains(c.price) &&
        price_levels() >= config_.capacity.max_price_levels) {
      return RejectCode::LevelCapacityExhausted;
    }
  }

  Taker taker{.order_id = ++last_order_id_,
              .participant = c.participant,
              .cl_id = c.cl_id,
              .side = c.side,
              .limit = c.price,
              .market = c.type == OrderType::Market,
              .may_rest = may_rest,
              .leaves = c.qty};
  accept(taker);
  return RejectCode::None;
}

// ---- Cancel / Reduce -------------------------------------------------------------------------

RejectCode ReferenceBook::on_cancel(const Cancel& c) {
  if (!is_valid_participant(c.participant, config_.capacity)) {
    return RejectCode::InvalidParticipant;
  }
  const auto entry = index_.find(OrderKey{c.participant, c.cl_id});
  if (entry == index_.end()) return RejectCode::UnknownOrder;

  const Order order = *entry->second.order;
  remove(entry);
  Event& e = emit_for(EventType::Cancelled, order);
  e.qty = order.leaves;
  e.reason = Reason::UserCancel;
  return RejectCode::None;
}

RejectCode ReferenceBook::on_reduce(const Reduce& c) {
  if (!is_valid_participant(c.participant, config_.capacity)) {
    return RejectCode::InvalidParticipant;
  }
  const auto entry = index_.find(OrderKey{c.participant, c.cl_id});
  if (entry == index_.end()) return RejectCode::UnknownOrder;
  if (c.new_leaves < 0) return RejectCode::InvalidQty;
  Order& order = *entry->second.order;
  if (c.new_leaves >= order.leaves) return RejectCode::ReduceNotSmaller;

  if (c.new_leaves == 0) {
    const Order removed = order;
    remove(entry);
    Event& e = emit_for(EventType::Cancelled, removed);
    e.qty = removed.leaves;
    e.reason = Reason::ReducedToZero;
    return RejectCode::None;
  }
  const Qty removed_qty = order.leaves - c.new_leaves;
  order.leaves = c.new_leaves;  // stays where it is in the FIFO: priority is kept
  entry->second.level->second.total -= removed_qty;
  Event& e = emit_for(EventType::Reduced, order);
  e.qty = removed_qty;
  e.leaves = order.leaves;
  return RejectCode::None;
}

// ---- Replace ---------------------------------------------------------------------------------

RejectCode ReferenceBook::on_replace(const Replace& c) {
  if (!is_valid_participant(c.participant, config_.capacity)) {
    return RejectCode::InvalidParticipant;
  }
  if (!consume_client_id(c.participant, c.new_cl_id)) return RejectCode::DuplicateClientOrderId;
  const auto entry = index_.find(OrderKey{c.participant, c.orig_cl_id});
  if (entry == index_.end()) return RejectCode::UnknownOrder;
  if (const RejectCode code = check_replace_fields(c, config_.instrument);
      code != RejectCode::None) {
    return code;
  }
  const Order old = *entry->second.order;
  if (c.post_only && would_cross(old.side, c.price)) return RejectCode::PostOnlyWouldCross;

  // Level capacity, counted as if the old order were already gone. (An order slot is always free:
  // the old order's is released first.)
  const bool old_level_vanishes = entry->second.level->second.orders.size() == 1;
  const std::size_t levels_after_removal = price_levels() - (old_level_vanishes ? 1U : 0U);
  const bool level_exists_after =
      c.price == old.price ? !old_level_vanishes : levels_for(old.side).contains(c.price);
  if (!level_exists_after && levels_after_removal >= config_.capacity.max_price_levels) {
    return RejectCode::LevelCapacityExhausted;
  }

  // Every check passed: only now is the old order touched.
  const OrderId new_order_id = ++last_order_id_;
  remove(entry);
  Event& e = emit_for(EventType::Replaced, old);
  e.qty = old.leaves;
  e.other_participant = old.participant;
  e.other_cl_id = c.new_cl_id;
  e.other_order_id = new_order_id;

  Taker taker{.order_id = new_order_id,
              .participant = c.participant,
              .cl_id = c.new_cl_id,
              .side = old.side,
              .limit = c.price,
              .market = false,
              .may_rest = true,
              .leaves = c.qty};
  accept(taker);
  return RejectCode::None;
}

// ---- matching --------------------------------------------------------------------------------

void ReferenceBook::accept(Taker& taker) {
  Event& ack = emit(EventType::Ack);
  ack.participant = taker.participant;
  ack.cl_id = taker.cl_id;
  ack.order_id = taker.order_id;
  ack.side = taker.side;
  ack.price = taker.limit;
  ack.qty = taker.leaves;
  ack.leaves = taker.leaves;

  if (match(taker) || taker.leaves == 0) return;
  if (taker.may_rest) {
    rest(taker);
    return;
  }
  Event& e = emit(EventType::Expired);
  e.participant = taker.participant;
  e.cl_id = taker.cl_id;
  e.order_id = taker.order_id;
  e.side = taker.side;
  e.price = taker.limit;
  e.qty = taker.leaves;
  e.reason = Reason::IocRemainder;
  taker.leaves = 0;
}

bool ReferenceBook::match(Taker& taker) {
  LevelMap& book = levels_for(opposite(taker.side));
  while (taker.leaves > 0 && !book.empty()) {
    const auto level_it = book.begin();  // best opposite price
    if (!taker.market && !crosses(taker.side, taker.limit, level_it->first)) break;
    Level& level = level_it->second;
    Order& maker = level.orders.front();

    if (maker.participant == taker.participant) {
      // Self-trade prevention, cancel-aggressor: stop here; earlier fills stand.
      Event& e = emit(EventType::Expired);
      e.participant = taker.participant;
      e.cl_id = taker.cl_id;
      e.order_id = taker.order_id;
      e.side = taker.side;
      e.price = taker.limit;
      e.qty = taker.leaves;
      e.reason = Reason::SelfTradePrevention;
      taker.leaves = 0;
      return true;
    }

    const Qty fill = std::min(taker.leaves, maker.leaves);
    taker.leaves -= fill;
    maker.leaves -= fill;
    level.total -= fill;

    Event& e = emit(EventType::Trade);
    e.participant = taker.participant;
    e.cl_id = taker.cl_id;
    e.order_id = taker.order_id;
    e.side = taker.side;
    e.price = level_it->first;  // the maker's resting price
    e.qty = fill;
    e.leaves = taker.leaves;
    e.other_participant = maker.participant;
    e.other_cl_id = maker.cl_id;
    e.other_order_id = maker.order_id;
    e.other_leaves = maker.leaves;

    if (maker.leaves == 0) {
      index_.erase(OrderKey{maker.participant, maker.cl_id});
      level.orders.pop_front();
      if (level.orders.empty()) book.erase(level_it);
    }
  }
  return false;
}

void ReferenceBook::rest(const Taker& taker) {
  const auto level_it = levels_for(taker.side).try_emplace(taker.limit).first;
  Level& level = level_it->second;
  level.orders.push_back(
      Order{taker.order_id, taker.participant, taker.cl_id, taker.side, taker.limit, taker.leaves});
  level.total += taker.leaves;
  index_.emplace(OrderKey{taker.participant, taker.cl_id},
                 Locator{level_it, std::prev(level.orders.end())});

  Event& e = emit_for(EventType::Rested, level.orders.back());
  e.qty = taker.leaves;
  e.leaves = taker.leaves;
}

void ReferenceBook::remove(Index::iterator entry) {
  const Locator locator = entry->second;
  const Side side = locator.order->side;
  Level& level = locator.level->second;
  level.total -= locator.order->leaves;
  level.orders.erase(locator.order);
  if (level.orders.empty()) levels_for(side).erase(locator.level);
  index_.erase(entry);
}

bool ReferenceBook::would_cross(Side side, Price limit) const {
  const LevelMap& opposite_levels = levels_for(opposite(side));
  return !opposite_levels.empty() && crosses(side, limit, opposite_levels.begin()->first);
}

// ---- events ----------------------------------------------------------------------------------

Event& ReferenceBook::emit(EventType type) {
  Event& e = events_.emplace_back();
  e.event_seq = ++last_event_seq_;
  e.cmd_seq = current_seq_;
  e.type = type;
  e.cmd = current_kind_;
  return e;
}

Event& ReferenceBook::emit_for(EventType type, const Order& order) {
  Event& e = emit(type);
  e.participant = order.participant;
  e.cl_id = order.cl_id;
  e.order_id = order.order_id;
  e.side = order.side;
  e.price = order.price;
  return e;
}

// ---- views -----------------------------------------------------------------------------------

TopOfBook ReferenceBook::top() const {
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

Snapshot ReferenceBook::snapshot() const {
  Snapshot s;
  s.last_seq = last_seq_;
  s.last_event_seq = last_event_seq_;
  s.last_order_id = last_order_id_;
  for (std::size_t p = 1; p < client_marks_.size(); ++p) {
    if (client_marks_[p] != 0) {
      s.client_id_marks.push_back({static_cast<ParticipantId>(p), client_marks_[p]});
    }
  }
  const auto copy_levels = [](const LevelMap& book) {
    std::vector<LevelEntry> levels;
    levels.reserve(book.size());
    for (const auto& [price, level] : book) {
      LevelEntry entry{price, {}};
      entry.orders.reserve(level.orders.size());
      for (const Order& o : level.orders) {
        entry.orders.push_back({o.order_id, o.participant, o.cl_id, o.leaves});
      }
      levels.push_back(std::move(entry));
    }
    return levels;
  };
  s.bids = copy_levels(bids_);
  s.asks = copy_levels(asks_);
  return s;
}

std::optional<std::string> ReferenceBook::check_side(Side side, std::size_t& orders_seen) const {
  const LevelMap& book = levels_for(side);
  for (auto level_it = book.begin(); level_it != book.end(); ++level_it) {
    const auto& [price, level] = *level_it;
    const std::string where = "level " + std::to_string(price) + ": ";
    if (level.orders.empty()) return where + "empty level left in the book";
    Qty sum = 0;
    OrderId previous_id = 0;
    for (auto it = level.orders.begin(); it != level.orders.end(); ++it) {
      if (it->leaves <= 0) return where + "order with non-positive leaves";
      if (it->side != side || it->price != price) return where + "order on the wrong side or price";
      if (it->order_id <= previous_id) return where + "FIFO not in arrival (order ID) order";
      previous_id = it->order_id;
      const auto entry = index_.find(OrderKey{it->participant, it->cl_id});
      if (entry == index_.end()) return where + "order missing from the ID index";
      if (entry->second.order != it || entry->second.level != level_it) {
        return where + "ID index points at a different order";
      }
      sum += it->leaves;
      ++orders_seen;
    }
    if (sum != level.total) return where + "level total differs from the sum of leaves";
  }
  return std::nullopt;
}

std::optional<std::string> ReferenceBook::check_invariants() const {
  std::size_t orders_seen = 0;
  for (const Side side : {Side::Buy, Side::Sell}) {
    if (auto problem = check_side(side, orders_seen)) return problem;
  }
  if (orders_seen != index_.size()) return std::string("ID index has entries not in any FIFO");
  if (!bids_.empty() && !asks_.empty() && bids_.begin()->first >= asks_.begin()->first) {
    return std::string("book is crossed");
  }
  if (live_orders() > config_.capacity.max_live_orders) return std::string("too many orders");
  if (price_levels() > config_.capacity.max_price_levels) return std::string("too many levels");
  return std::nullopt;
}

}  // namespace lob
