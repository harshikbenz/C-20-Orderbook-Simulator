#include "lob/pooled/engine.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

#include "lob/detail/overloaded.hpp"
#include "lob/pooled/sorted_levels.hpp"
#include "lob/pooled/tick_levels.hpp"
#include "lob/validation.hpp"

namespace lob::pooled {

template <LevelStore Levels>
Engine<Levels>::Engine(EngineConfig config)
    : config_(checked(std::move(config))),  // before anything is sized from it
      levels_(config_),
      pool_(config_.capacity.max_live_orders),
      index_(config_.capacity.max_live_orders) {
  client_marks_.assign(static_cast<std::size_t>(config_.capacity.max_participants) + 1, 0);
  // The largest command: REPLACED, ACK, one TRADE per resting order, then RESTED or EXPIRED.
  events_.reserve(static_cast<std::size_t>(config_.capacity.max_live_orders) + 3);
}

template <LevelStore Levels>
Engine<Levels>::Engine(EngineConfig config, const Snapshot& snapshot) : Engine(std::move(config)) {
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

template <LevelStore Levels>
EngineConfig Engine<Levels>::checked(EngineConfig config) {
  if (const auto problem = validate(config)) {
    throw std::invalid_argument("invalid engine config: " + *problem);
  }
  return config;
}

template <LevelStore Levels>
void Engine<Levels>::restore_side(Side side, const std::vector<LevelEntry>& levels) {
  // Snapshot levels are best first. Adding them worst first means each new level is the best so
  // far, which SortedLevels appends at the back without shifting anything.
  for (const LevelEntry& entry : std::views::reverse(levels)) {
    const LevelId level = levels_.add(side, entry.price);
    for (const OrderEntry& o : entry.orders) {
      const std::optional<Handle> handle = pool_.acquire();
      assert(handle.has_value());  // validate() checked the order count against capacity
      OrderSlot& slot = pool_[handle->slot];
      slot.order_id = o.order_id;
      slot.cl_id = o.cl_id;
      slot.price = entry.price;
      slot.leaves = o.leaves;
      slot.participant = o.participant;
      slot.side = side;
      append(level, handle->slot);
      index_.insert(o.participant, o.cl_id, *handle);
    }
  }
}

// ---- command dispatch ------------------------------------------------------------------------

// noexcept on purpose: the vectors this changes can only throw while growing, and their room was
// reserved for the worst case (the allocation test checks every command). If that reasoning were
// ever wrong, stopping is better than continuing with a half-changed book.
template <LevelStore Levels>
// NOLINTNEXTLINE(bugprone-exception-escape): the growth paths tidy sees are unreachable
ApplyResult Engine<Levels>::apply_command(const Envelope& envelope) noexcept {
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
    assert(events_.empty());  // handlers reject before touching the book or emitting anything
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

template <LevelStore Levels>
bool Engine<Levels>::consume_client_id(ParticipantId participant, ClientOrderId id) {
  ClientOrderId& mark = client_marks_[participant];
  if (id <= mark) return false;
  mark = id;
  return true;
}

template <LevelStore Levels>
SlotIndex Engine<Levels>::find_order(ParticipantId participant, ClientOrderId cl_id) const {
  const std::optional<Handle> handle = index_.find(participant, cl_id);
  if (!handle) return kNoSlot;
  // The index only ever holds handles of live orders, so this cannot be stale; if it were, the
  // order is treated as unknown rather than acting on whatever reuses the slot.
  assert(pool_.get(*handle) != nullptr);
  return pool_.get(*handle) != nullptr ? handle->slot : kNoSlot;
}

// ---- NewOrder --------------------------------------------------------------------------------

template <LevelStore Levels>
RejectCode Engine<Levels>::on_new(const NewOrder& c) {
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
    // Preflight: a slot and, if needed, a level are guaranteed before the first fill.
    if (live_orders() >= config_.capacity.max_live_orders) {
      return RejectCode::OrderCapacityExhausted;
    }
    if (levels_.find(c.side, c.price) == kNoLevel &&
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

template <LevelStore Levels>
RejectCode Engine<Levels>::on_cancel(const Cancel& c) {
  if (!is_valid_participant(c.participant, config_.capacity)) {
    return RejectCode::InvalidParticipant;
  }
  const SlotIndex slot = find_order(c.participant, c.cl_id);
  if (slot == kNoSlot) return RejectCode::UnknownOrder;

  const OrderSlot order = pool_[slot];
  remove(slot);
  Event& e = emit_for(EventType::Cancelled, order);
  e.qty = order.leaves;
  e.reason = Reason::UserCancel;
  return RejectCode::None;
}

template <LevelStore Levels>
RejectCode Engine<Levels>::on_reduce(const Reduce& c) {
  if (!is_valid_participant(c.participant, config_.capacity)) {
    return RejectCode::InvalidParticipant;
  }
  const SlotIndex slot = find_order(c.participant, c.cl_id);
  if (slot == kNoSlot) return RejectCode::UnknownOrder;
  if (c.new_leaves < 0) return RejectCode::InvalidQty;
  OrderSlot& order = pool_[slot];
  if (c.new_leaves >= order.leaves) return RejectCode::ReduceNotSmaller;

  if (c.new_leaves == 0) {
    const OrderSlot removed = order;
    remove(slot);
    Event& e = emit_for(EventType::Cancelled, removed);
    e.qty = removed.leaves;
    e.reason = Reason::ReducedToZero;
    return RejectCode::None;
  }
  const Qty removed_qty = order.leaves - c.new_leaves;
  order.leaves = c.new_leaves;  // stays where it is in the FIFO: priority is kept
  levels_[order.level].total -= removed_qty;
  Event& e = emit_for(EventType::Reduced, order);
  e.qty = removed_qty;
  e.leaves = order.leaves;
  return RejectCode::None;
}

// ---- Replace ---------------------------------------------------------------------------------

template <LevelStore Levels>
RejectCode Engine<Levels>::on_replace(const Replace& c) {
  if (!is_valid_participant(c.participant, config_.capacity)) {
    return RejectCode::InvalidParticipant;
  }
  if (!consume_client_id(c.participant, c.new_cl_id)) return RejectCode::DuplicateClientOrderId;
  const SlotIndex slot = find_order(c.participant, c.orig_cl_id);
  if (slot == kNoSlot) return RejectCode::UnknownOrder;
  if (const RejectCode code = check_replace_fields(c, config_.instrument);
      code != RejectCode::None) {
    return code;
  }
  const OrderSlot old = pool_[slot];
  if (c.post_only && would_cross(old.side, c.price)) return RejectCode::PostOnlyWouldCross;

  // Level capacity, counted as if the old order were already gone. (A slot is always free: the
  // old order's is released first.)
  const bool old_level_vanishes = levels_[old.level].count == 1;
  const std::size_t levels_after_removal = price_levels() - (old_level_vanishes ? 1U : 0U);
  const bool level_exists_after =
      c.price == old.price ? !old_level_vanishes : levels_.find(old.side, c.price) != kNoLevel;
  if (!level_exists_after && levels_after_removal >= config_.capacity.max_price_levels) {
    return RejectCode::LevelCapacityExhausted;
  }

  // Every check passed: only now is the old order touched.
  const OrderId new_order_id = ++last_order_id_;
  remove(slot);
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

template <LevelStore Levels>
void Engine<Levels>::accept(Taker& taker) {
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

template <LevelStore Levels>
bool Engine<Levels>::match(Taker& taker) {
  const Side book = opposite(taker.side);
  while (taker.leaves > 0) {
    const LevelId best = levels_.best(book);
    if (best == kNoLevel) break;
    const Price best_price = levels_.price(best);
    if (!taker.market && !crosses(taker.side, taker.limit, best_price)) break;
    Level& level = levels_[best];
    const SlotIndex maker_slot = level.head;
    OrderSlot& maker = pool_[maker_slot];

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
    e.price = best_price;  // the maker's resting price
    e.qty = fill;
    e.leaves = taker.leaves;
    e.other_participant = maker.participant;
    e.other_cl_id = maker.cl_id;
    e.other_order_id = maker.order_id;
    e.other_leaves = maker.leaves;

    if (maker.leaves == 0) {
      index_.erase(maker.participant, maker.cl_id);
      unlink(level, maker_slot);
      pool_.release(maker_slot);
      if (level.count == 0) levels_.remove(best);
    }
  }
  return false;
}

template <LevelStore Levels>
void Engine<Levels>::rest(const Taker& taker) {
  LevelId level = levels_.find(taker.side, taker.limit);
  if (level == kNoLevel) level = levels_.add(taker.side, taker.limit);  // the preflight left room

  const std::optional<Handle> handle = pool_.acquire();
  assert(handle.has_value());  // the preflight in on_new / on_replace guaranteed a free slot
  OrderSlot& slot = pool_[handle->slot];
  slot.order_id = taker.order_id;
  slot.cl_id = taker.cl_id;
  slot.price = taker.limit;
  slot.leaves = taker.leaves;
  slot.participant = taker.participant;
  slot.side = taker.side;
  append(level, handle->slot);
  index_.insert(taker.participant, taker.cl_id, *handle);

  Event& e = emit_for(EventType::Rested, slot);
  e.qty = taker.leaves;
  e.leaves = taker.leaves;
}

template <LevelStore Levels>
void Engine<Levels>::remove(SlotIndex slot) {
  const OrderSlot& order = pool_[slot];
  const LevelId level_index = order.level;
  Level& level = levels_[level_index];
  index_.erase(order.participant, order.cl_id);
  unlink(level, slot);
  pool_.release(slot);
  if (level.count == 0) levels_.remove(level_index);
}

// ---- FIFO and level maintenance --------------------------------------------------------------

template <LevelStore Levels>
void Engine<Levels>::append(LevelId level_index, SlotIndex slot) {
  Level& level = levels_[level_index];
  OrderSlot& order = pool_[slot];
  order.level = level_index;
  order.prev = level.tail;
  order.next = kNoSlot;
  if (level.tail == kNoSlot) {
    level.head = slot;
  } else {
    pool_[level.tail].next = slot;
  }
  level.tail = slot;
  level.total += order.leaves;
  ++level.count;
}

template <LevelStore Levels>
void Engine<Levels>::unlink(Level& level, SlotIndex slot) {
  const OrderSlot& order = pool_[slot];
  if (order.prev == kNoSlot) {
    level.head = order.next;
  } else {
    pool_[order.prev].next = order.next;
  }
  if (order.next == kNoSlot) {
    level.tail = order.prev;
  } else {
    pool_[order.next].prev = order.prev;
  }
  level.total -= order.leaves;
  --level.count;
}

template <LevelStore Levels>
bool Engine<Levels>::would_cross(Side side, Price limit) const {
  const LevelId best = levels_.best(opposite(side));
  return best != kNoLevel && crosses(side, limit, levels_.price(best));
}

// ---- events ----------------------------------------------------------------------------------

template <LevelStore Levels>
Event& Engine<Levels>::emit(EventType type) {
  assert(events_.size() < events_.capacity());  // reserved for the largest possible command
  Event& e = events_.emplace_back();
  e.event_seq = ++last_event_seq_;
  e.cmd_seq = current_seq_;
  e.type = type;
  e.cmd = current_kind_;
  return e;
}

template <LevelStore Levels>
Event& Engine<Levels>::emit_for(EventType type, const OrderSlot& order) {
  Event& e = emit(type);
  e.participant = order.participant;
  e.cl_id = order.cl_id;
  e.order_id = order.order_id;
  e.side = order.side;
  e.price = order.price;
  return e;
}

// ---- views -----------------------------------------------------------------------------------

template <LevelStore Levels>
TopOfBook Engine<Levels>::top() const {
  TopOfBook top;
  if (const LevelId bid = levels_.best(Side::Buy); bid != kNoLevel) {
    top.bid_price = levels_.price(bid);
    top.bid_qty = levels_[bid].total;
  }
  if (const LevelId ask = levels_.best(Side::Sell); ask != kNoLevel) {
    top.ask_price = levels_.price(ask);
    top.ask_qty = levels_[ask].total;
  }
  return top;
}

template <LevelStore Levels>
Snapshot Engine<Levels>::snapshot() const {
  Snapshot s;
  s.last_seq = last_seq_;
  s.last_event_seq = last_event_seq_;
  s.last_order_id = last_order_id_;
  for (std::size_t p = 1; p < client_marks_.size(); ++p) {
    if (client_marks_[p] != 0) {
      s.client_id_marks.push_back({static_cast<ParticipantId>(p), client_marks_[p]});
    }
  }
  const auto copy_levels = [this](Side side) {
    std::vector<LevelEntry> levels;
    for (LevelId id = levels_.best(side); id != kNoLevel; id = levels_.next_worse(id)) {
      const Level& level = levels_[id];
      LevelEntry entry{levels_.price(id), {}};
      entry.orders.reserve(level.count);
      for (SlotIndex i = level.head; i != kNoSlot; i = pool_[i].next) {
        const OrderSlot& o = pool_[i];
        entry.orders.push_back({o.order_id, o.participant, o.cl_id, o.leaves});
      }
      levels.push_back(std::move(entry));
    }
    return levels;
  };
  s.bids = copy_levels(Side::Buy);
  s.asks = copy_levels(Side::Sell);
  return s;
}

template <LevelStore Levels>
std::optional<std::string> Engine<Levels>::check_side(Side side, std::size_t& orders_seen,
                                                      std::size_t& levels_seen) const {
  Price previous = 0;
  for (LevelId id = levels_.best(side); id != kNoLevel; id = levels_.next_worse(id)) {
    const Price price = levels_.price(id);
    const std::string where = "level " + std::to_string(price) + ": ";
    if (++levels_seen > levels_.size()) return where + "more levels than the store counts";
    if (previous != 0 && !better(side, previous, price)) {
      return where + "levels not visited in strict best-to-worst price order";
    }
    previous = price;
    if (levels_[id].side != side) return where + "level on the wrong side";
    if (auto problem = check_queue(id)) return where + *problem;
    orders_seen += levels_[id].count;
  }
  return std::nullopt;
}

// The FIFO of one level: its links, arrival order, count, tail and total.
template <LevelStore Levels>
std::optional<std::string> Engine<Levels>::check_queue(LevelId index) const {
  const Level& level = levels_[index];
  if (level.count == 0 || level.head == kNoSlot) return "empty level left in the book";
  Qty sum = 0;
  OrderId previous_id = 0;
  std::uint32_t count = 0;
  SlotIndex previous = kNoSlot;
  for (SlotIndex s = level.head; s != kNoSlot; s = pool_[s].next) {
    if (s >= pool_.capacity() || count > level.count) return "FIFO links are broken";
    const OrderSlot& o = pool_[s];
    if (o.prev != previous) return "FIFO prev link does not match";
    if (auto problem = check_order(s, index)) return problem;
    if (o.order_id <= previous_id) return "FIFO not in arrival (order ID) order";
    previous_id = o.order_id;
    sum += o.leaves;
    ++count;
    previous = s;
  }
  if (previous != level.tail) return "level tail is not the last order";
  if (count != level.count) return "level count differs from its FIFO";
  if (sum != level.total) return "level total differs from the sum of leaves";
  return std::nullopt;
}

// One order linked into the FIFO of level `index`, and its ID index entry.
template <LevelStore Levels>
std::optional<std::string> Engine<Levels>::check_order(SlotIndex slot, LevelId index) const {
  const OrderSlot& o = pool_[slot];
  const Level& level = levels_[index];
  if (!o.live) return "free slot linked into a FIFO";
  if (o.level != index) return "order points at a different level";
  if (o.leaves <= 0) return "order with non-positive leaves";
  if (o.side != level.side || o.price != levels_.price(index)) {
    return "order on the wrong side or price";
  }
  const std::optional<Handle> handle = index_.find(o.participant, o.cl_id);
  if (!handle) return "order missing from the ID index";
  if (handle->slot != slot || pool_.get(*handle) != &o) {
    return "ID index points at a different or stale slot";
  }
  return std::nullopt;
}

template <LevelStore Levels>
std::optional<std::string> Engine<Levels>::check_invariants() const {
  if (auto problem = levels_.check()) return problem;
  std::size_t orders_seen = 0;
  std::size_t levels_seen = 0;
  for (const Side side : {Side::Buy, Side::Sell}) {
    if (auto problem = check_side(side, orders_seen, levels_seen)) return problem;
  }
  if (levels_seen != levels_.size()) return std::string("levels the store counts but never visits");
  if (orders_seen != pool_.live()) return std::string("live slots that are in no FIFO");
  if (orders_seen != index_.size()) return std::string("ID index has entries not in any FIFO");
  const LevelId bid = levels_.best(Side::Buy);
  const LevelId ask = levels_.best(Side::Sell);
  if (bid != kNoLevel && ask != kNoLevel && levels_.price(bid) >= levels_.price(ask)) {
    return std::string("book is crossed");
  }
  if (live_orders() > config_.capacity.max_live_orders) return std::string("too many orders");
  if (price_levels() > config_.capacity.max_price_levels) return std::string("too many levels");
  return std::nullopt;
}

template class Engine<SortedLevels>;
template class Engine<TickLevels>;

}  // namespace lob::pooled
