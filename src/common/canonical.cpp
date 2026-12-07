#include "lob/canonical.hpp"

#include <cstdint>
#include <span>
#include <type_traits>
#include <variant>

namespace lob {
namespace {

template <class... Ts>
struct Overloaded : Ts... {
  using Ts::operator()...;
};
template <class... Ts>
Overloaded(Ts...) -> Overloaded<Ts...>;

template <class E>
void put_enum(Fnv1a64& h, E value) noexcept {
  static_assert(sizeof(std::underlying_type_t<E>) == 1);
  h.u8(static_cast<std::uint8_t>(value));
}

// Container sizes are bounded by Capacity (uint32), so a u32 length prefix is exact.
void put_size(Fnv1a64& h, std::size_t size) noexcept { h.u32(static_cast<std::uint32_t>(size)); }

void put_levels(Fnv1a64& h, std::span<const LevelEntry> levels) noexcept {
  put_size(h, levels.size());
  for (const LevelEntry& level : levels) {
    h.i64(level.price);
    put_size(h, level.orders.size());
    for (const OrderEntry& order : level.orders) {
      h.u64(order.order_id);
      h.u32(order.participant);
      h.u64(order.cl_id);
      h.i64(order.leaves);
    }
  }
}

}  // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): a Command is never valueless (commands.hpp)
void encode(Fnv1a64& h, const Envelope& envelope) noexcept {
  h.u64(envelope.seq);
  h.i64(envelope.exchange_time);
  put_enum(h, kind_of(envelope.command));
  std::visit(Overloaded{
                 [&h](const NewOrder& c) {
                   h.u32(c.participant);
                   h.u64(c.cl_id);
                   put_enum(h, c.side);
                   put_enum(h, c.type);
                   put_enum(h, c.tif);
                   h.boolean(c.post_only);
                   h.i64(c.price);
                   h.i64(c.qty);
                 },
                 [&h](const Cancel& c) {
                   h.u32(c.participant);
                   h.u64(c.cl_id);
                 },
                 [&h](const Reduce& c) {
                   h.u32(c.participant);
                   h.u64(c.cl_id);
                   h.i64(c.new_leaves);
                 },
                 [&h](const Replace& c) {
                   h.u32(c.participant);
                   h.u64(c.orig_cl_id);
                   h.u64(c.new_cl_id);
                   h.boolean(c.post_only);
                   h.i64(c.price);
                   h.i64(c.qty);
                 },
             },
             envelope.command);
}

void encode(Fnv1a64& h, const Event& e) noexcept {
  h.u64(e.event_seq);
  h.u64(e.cmd_seq);
  put_enum(h, e.type);
  put_enum(h, e.cmd);
  h.u32(e.participant);
  h.u64(e.cl_id);
  h.u64(e.order_id);
  put_enum(h, e.side);
  h.i64(e.price);
  h.i64(e.qty);
  h.i64(e.leaves);
  h.u32(e.other_participant);
  h.u64(e.other_cl_id);
  h.u64(e.other_order_id);
  h.i64(e.other_leaves);
  put_enum(h, e.reason);
  put_enum(h, e.reject);
}

void encode(Fnv1a64& h, const Snapshot& s) noexcept {
  h.u32(s.format_version);
  h.u64(s.last_seq);
  h.u64(s.last_event_seq);
  h.u64(s.last_order_id);
  put_size(h, s.client_id_marks.size());
  for (const ClientIdMark& mark : s.client_id_marks) {
    h.u32(mark.participant);
    h.u64(mark.high_water);
  }
  put_levels(h, s.bids);
  put_levels(h, s.asks);
}

std::uint64_t hash_commands(std::span<const Envelope> envelopes) noexcept {
  Fnv1a64 h;
  for (const Envelope& envelope : envelopes) encode(h, envelope);
  return h.value();
}

std::uint64_t hash_events(std::span<const Event> events) noexcept {
  Fnv1a64 h;
  for (const Event& event : events) encode(h, event);
  return h.value();
}

std::uint64_t hash_state(const Snapshot& snapshot) noexcept {
  Fnv1a64 h;
  encode(h, snapshot);
  return h.value();
}

}  // namespace lob
