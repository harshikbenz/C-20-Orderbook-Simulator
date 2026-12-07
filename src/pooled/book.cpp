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
#include "lob/pooled_book.hpp"
#include "lob/validation.hpp"

namespace lob {

namespace {

// True if `a` is a strictly better price than `b` for an order on `side`.
constexpr bool better(Side side, Price a, Price b) noexcept {
  return side == Side::Buy ? a > b : a < b;
}

}  // namespace

PooledBook::PooledBook(EngineConfig config)
    : config_(checked(std::move(config))),  // before anything is sized from it
      pool_(config_.capacity.max_live_orders),
      index_(config_.capacity.max_live_orders),
      levels_(config_.capacity.max_price_levels) {
  const std::uint32_t max_levels = config_.capacity.max_price_levels;
  free_levels_.reserve(max_levels);
  for (LevelIndex i = max_levels; i > 0; --i) free_levels_.push_back(i - 1);  // hands out 0 first
  // Either side may hold every level.
  bids_.reserve(max_levels);
  asks_.reserve(max_levels);
  client_marks_.assign(static_cast<std::size_t>(config_.capacity.max_participants) + 1, 0);
  // The largest command: REPLACED, ACK, one TRADE per resting order, then RESTED or EXPIRED.
  events_.reserve(static_cast<std::size_t>(config_.capacity.max_live_orders) + 3);
}

PooledBook::PooledBook(EngineConfig config, const Snapshot& snapshot)
    : PooledBook(std::move(config)) {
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

EngineConfig PooledBook::checked(EngineConfig config) {
  if (const auto problem = validate(config)) {
    throw std::invalid_argument("invalid engine config: " + *problem);
  }
  return config;
}

void PooledBook::restore_side(Side side, const std::vector<LevelEntry>& levels) {
  // Snapshot levels are best first; the ladder is worst first, so walk them backwards and every
  // level goes on the back.
  for (const LevelEntry& entry : std::views::reverse(levels)) {
    const LevelIndex level = add_level(side, entry.price, ladder(side).size());
    for (const OrderEntry& o : entry.orders) {
      const std::optional<pooled::Handle> handle = pool_.acquire();
      assert(handle.has_value());  // validate() checked the order count against capacity
      pooled::OrderSlot& slot = pool_[handle->slot];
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
// NOLINTNEXTLINE(bugprone-exception-escape): the growth paths tidy sees are unreachable
ApplyResult PooledBook::apply_command(const Envelope& envelope) noexcept {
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

bool PooledBook::consume_client_id(ParticipantId participant, ClientOrderId id) {
  ClientOrderId& mark = client_marks_[participant];
  if (id <= mark) return false;
  mark = id;
  return true;
}

PooledBook::SlotIndex PooledBook::find_order(ParticipantId participant, ClientOrderId cl_id) const {
  const std::optional<pooled::Handle> handle = index_.find(participant, cl_id);
  if (!handle) return pooled::kNoSlot;
  // The index only ever holds handles of live orders, so this cannot be stale; if it were, the
  // order is treated as unknown rather than acting on whatever reuses the slot.
  assert(pool_.get(*handle) != nullptr);
  return pool_.get(*handle) != nullptr ? handle->slot : pooled::kNoSlot;
}

// ---- NewOrder --------------------------------------------------------------------------------

RejectCode PooledBook::on_new(const NewOrder& c) {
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
    if (!has_level(c.side, c.price) && price_levels() >= config_.capacity.max_price_levels) {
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

RejectCode PooledBook::on_cancel(const Cancel& c) {
  if (!is_valid_participant(c.participant, config_.capacity)) {
    return RejectCode::InvalidParticipant;
  }
  const SlotIndex slot = find_order(c.participant, c.cl_id);
  if (slot == pooled::kNoSlot) return RejectCode::UnknownOrder;

  const pooled::OrderSlot order = pool_[slot];
  remove(slot);
  Event& e = emit_for(EventType::Cancelled, order);
  e.qty = order.leaves;
  e.reason = Reason::UserCancel;
  return RejectCode::None;
}

RejectCode PooledBook::on_reduce(const Reduce& c) {
  if (!is_valid_participant(c.participant, config_.capacity)) {
    return RejectCode::InvalidParticipant;
  }
  const SlotIndex slot = find_order(c.participant, c.cl_id);
  if (slot == pooled::kNoSlot) return RejectCode::UnknownOrder;
  if (c.new_leaves < 0) return RejectCode::InvalidQty;
  pooled::OrderSlot& order = pool_[slot];
  if (c.new_leaves >= order.leaves) return RejectCode::ReduceNotSmaller;

  if (c.new_leaves == 0) {
    const pooled::OrderSlot removed = order;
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

RejectCode PooledBook::on_replace(const Replace& c) {
  if (!is_valid_participant(c.participant, config_.capacity)) {
    return RejectCode::InvalidParticipant;
  }
  if (!consume_client_id(c.participant, c.new_cl_id)) return RejectCode::DuplicateClientOrderId;
  const SlotIndex slot = find_order(c.participant, c.orig_cl_id);
  if (slot == pooled::kNoSlot) return RejectCode::UnknownOrder;
  if (const RejectCode code = check_replace_fields(c, config_.instrument);
      code != RejectCode::None) {
    return code;
  }
  const pooled::OrderSlot old = pool_[slot];
  if (c.post_only && would_cross(old.side, c.price)) return RejectCode::PostOnlyWouldCross;

  // Level capacity, counted as if the old order were already gone. (A slot is always free: the
  // old order's is released first.)
  const bool old_level_vanishes = levels_[old.level].count == 1;
  const std::size_t levels_after_removal = price_levels() - (old_level_vanishes ? 1U : 0U);
  const bool level_exists_after =
      c.price == old.price ? !old_level_vanishes : has_level(old.side, c.price);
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

void PooledBook::accept(Taker& taker) {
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

bool PooledBook::match(Taker& taker) {
  Ladder& book = ladder(opposite(taker.side));
  while (taker.leaves > 0 && !book.empty()) {
    const LevelRef best = book.back();
    if (!taker.market && !crosses(taker.side, taker.limit, best.price)) break;
    Level& level = levels_[best.level];
    const SlotIndex maker_slot = level.head;
    pooled::OrderSlot& maker = pool_[maker_slot];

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
    e.price = best.price;  // the maker's resting price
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
      if (level.count == 0) {
        // The emptied level is the best one: the back of the ladder.
        level.active = false;
        free_levels_.push_back(best.level);
        book.pop_back();
      }
    }
  }
  return false;
}

void PooledBook::rest(const Taker& taker) {
  const std::size_t position = position_of(taker.side, taker.limit);
  const Ladder& own = ladder(taker.side);
  const LevelIndex level = position < own.size() && own[position].price == taker.limit
                               ? own[position].level
                               : add_level(taker.side, taker.limit, position);

  const std::optional<pooled::Handle> handle = pool_.acquire();
  assert(handle.has_value());  // the preflight in on_new / on_replace guaranteed a free slot
  pooled::OrderSlot& slot = pool_[handle->slot];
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

void PooledBook::remove(SlotIndex slot) {
  const pooled::OrderSlot& order = pool_[slot];
  const LevelIndex level_index = order.level;
  Level& level = levels_[level_index];
  index_.erase(order.participant, order.cl_id);
  unlink(level, slot);
  pool_.release(slot);
  if (level.count == 0) drop_level(level_index);
}

// ---- FIFO and level maintenance --------------------------------------------------------------

void PooledBook::append(LevelIndex level_index, SlotIndex slot) {
  Level& level = levels_[level_index];
  pooled::OrderSlot& order = pool_[slot];
  order.level = level_index;
  order.prev = level.tail;
  order.next = pooled::kNoSlot;
  if (level.tail == pooled::kNoSlot) {
    level.head = slot;
  } else {
    pool_[level.tail].next = slot;
  }
  level.tail = slot;
  level.total += order.leaves;
  ++level.count;
}

void PooledBook::unlink(Level& level, SlotIndex slot) {
  const pooled::OrderSlot& order = pool_[slot];
  if (order.prev == pooled::kNoSlot) {
    level.head = order.next;
  } else {
    pool_[order.prev].next = order.next;
  }
  if (order.next == pooled::kNoSlot) {
    level.tail = order.prev;
  } else {
    pool_[order.next].prev = order.prev;
  }
  level.total -= order.leaves;
  --level.count;
}

PooledBook::LevelIndex PooledBook::add_level(Side side, Price price, std::size_t position) {
  assert(!free_levels_.empty());  // the preflight guaranteed a free level
  const LevelIndex index = free_levels_.back();
  free_levels_.pop_back();
  levels_[index] = Level{.price = price, .side = side, .active = true};
  Ladder& own = ladder(side);
  own.insert(own.begin() + static_cast<std::ptrdiff_t>(position), LevelRef{price, index});
  return index;
}

void PooledBook::drop_level(LevelIndex index) {
  Level& level = levels_[index];
  Ladder& own = ladder(level.side);
  const std::size_t position = position_of(level.side, level.price);
  assert(position < own.size() && own[position].level == index);
  own.erase(own.begin() + static_cast<std::ptrdiff_t>(position));
  level.active = false;
  free_levels_.push_back(index);
}

std::size_t PooledBook::position_of(Side side, Price price) const {
  const Ladder& own = ladder(side);
  // Worst first: the first level whose price is not worse than `price`.
  const auto it = std::ranges::lower_bound(
      own, price, [side](Price level, Price p) { return better(side, p, level); },
      &LevelRef::price);
  return static_cast<std::size_t>(it - own.begin());
}

bool PooledBook::has_level(Side side, Price price) const {
  const std::size_t position = position_of(side, price);
  const Ladder& own = ladder(side);
  return position < own.size() && own[position].price == price;
}

bool PooledBook::would_cross(Side side, Price limit) const {
  const Ladder& opposite_levels = ladder(opposite(side));
  return !opposite_levels.empty() && crosses(side, limit, opposite_levels.back().price);
}

// ---- events ----------------------------------------------------------------------------------

Event& PooledBook::emit(EventType type) {
  assert(events_.size() < events_.capacity());  // reserved for the largest possible command
  Event& e = events_.emplace_back();
  e.event_seq = ++last_event_seq_;
  e.cmd_seq = current_seq_;
  e.type = type;
  e.cmd = current_kind_;
  return e;
}

Event& PooledBook::emit_for(EventType type, const pooled::OrderSlot& order) {
  Event& e = emit(type);
  e.participant = order.participant;
  e.cl_id = order.cl_id;
  e.order_id = order.order_id;
  e.side = order.side;
  e.price = order.price;
  return e;
}

// ---- views -----------------------------------------------------------------------------------

TopOfBook PooledBook::top() const {
  TopOfBook top;
  if (!bids_.empty()) {
    top.bid_price = bids_.back().price;
    top.bid_qty = levels_[bids_.back().level].total;
  }
  if (!asks_.empty()) {
    top.ask_price = asks_.back().price;
    top.ask_qty = levels_[asks_.back().level].total;
  }
  return top;
}

Snapshot PooledBook::snapshot() const {
  Snapshot s;
  s.last_seq = last_seq_;
  s.last_event_seq = last_event_seq_;
  s.last_order_id = last_order_id_;
  for (std::size_t p = 1; p < client_marks_.size(); ++p) {
    if (client_marks_[p] != 0) {
      s.client_id_marks.push_back({static_cast<ParticipantId>(p), client_marks_[p]});
    }
  }
  const auto copy_levels = [this](const Ladder& own) {
    std::vector<LevelEntry> levels;
    levels.reserve(own.size());
    for (const LevelRef& ref : std::views::reverse(own)) {  // best first
      const Level& level = levels_[ref.level];
      LevelEntry entry{level.price, {}};
      entry.orders.reserve(level.count);
      for (SlotIndex i = level.head; i != pooled::kNoSlot; i = pool_[i].next) {
        const pooled::OrderSlot& o = pool_[i];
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

std::optional<std::string> PooledBook::check_side(Side side, std::size_t& orders_seen) const {
  const Ladder& own = ladder(side);
  for (std::size_t i = 0; i < own.size(); ++i) {
    const LevelRef ref = own[i];
    const std::string where = "level " + std::to_string(ref.price) + ": ";
    if (i > 0 && !better(side, ref.price, own[i - 1].price)) {
      return where + "ladder not in strict worst-to-best price order";
    }
    if (ref.level >= levels_.size()) return where + "level index out of range";
    const Level& level = levels_[ref.level];
    if (!level.active || level.side != side || level.price != ref.price) {
      return where + "ladder entry does not match its level";
    }
    if (auto problem = check_queue(ref.level)) return where + *problem;
    orders_seen += level.count;
  }
  return std::nullopt;
}

// The FIFO of one level: its links, arrival order, count, tail and total.
std::optional<std::string> PooledBook::check_queue(LevelIndex index) const {
  const Level& level = levels_[index];
  if (level.count == 0 || level.head == pooled::kNoSlot) return "empty level left in the book";
  Qty sum = 0;
  OrderId previous_id = 0;
  std::uint32_t count = 0;
  SlotIndex previous = pooled::kNoSlot;
  for (SlotIndex s = level.head; s != pooled::kNoSlot; s = pool_[s].next) {
    if (s >= pool_.capacity() || count > level.count) return "FIFO links are broken";
    const pooled::OrderSlot& o = pool_[s];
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
std::optional<std::string> PooledBook::check_order(SlotIndex slot, LevelIndex index) const {
  const pooled::OrderSlot& o = pool_[slot];
  const Level& level = levels_[index];
  if (!o.live) return "free slot linked into a FIFO";
  if (o.level != index) return "order points at a different level";
  if (o.leaves <= 0) return "order with non-positive leaves";
  if (o.side != level.side || o.price != level.price) return "order on the wrong side or price";
  const std::optional<pooled::Handle> handle = index_.find(o.participant, o.cl_id);
  if (!handle) return "order missing from the ID index";
  if (handle->slot != slot || pool_.get(*handle) != &o) {
    return "ID index points at a different or stale slot";
  }
  return std::nullopt;
}

std::optional<std::string> PooledBook::check_invariants() const {
  std::size_t orders_seen = 0;
  for (const Side side : {Side::Buy, Side::Sell}) {
    if (auto problem = check_side(side, orders_seen)) return problem;
  }
  if (orders_seen != pool_.live()) return std::string("live slots that are in no FIFO");
  if (orders_seen != index_.size()) return std::string("ID index has entries not in any FIFO");
  if (price_levels() + free_levels_.size() != levels_.size()) {
    return std::string("level free list does not account for every level");
  }
  if (!bids_.empty() && !asks_.empty() && bids_.back().price >= asks_.back().price) {
    return std::string("book is crossed");
  }
  if (live_orders() > config_.capacity.max_live_orders) return std::string("too many orders");
  if (price_levels() > config_.capacity.max_price_levels) return std::string("too many levels");
  return std::nullopt;
}

}  // namespace lob
