#include "lob/sim/scheduler.hpp"

#include <algorithm>
#include <cassert>
#include <utility>
#include <variant>

#include "lob/detail/overloaded.hpp"

namespace lob::sim {

namespace {

// std::push_heap keeps the largest element first, so "later" sorts as smaller.
bool later(const Scheduled& a, const Scheduled& b) noexcept {
  if (a.time != b.time) return a.time > b.time;
  if (a.phase != b.phase) return a.phase > b.phase;
  return a.order > b.order;
}

}  // namespace

Phase phase_of(const Payload& payload) {
  return std::visit(detail::Overloaded{
                        [](const ArrivalItem&) { return Phase::Arrival; },
                        [](const ReportItem&) { return Phase::Delivery; },
                        [](const FeedItem&) { return Phase::Delivery; },
                        [](const TimerItem&) { return Phase::Callback; },
                        [](const ControlItem&) { return Phase::Callback; },
                    },
                    payload);
}

void Scheduler::push(TimeNs time, Payload payload) {
  const Phase phase = phase_of(payload);
  heap_.push_back(Scheduled{
      .time = time, .phase = phase, .order = next_order_++, .payload = std::move(payload)});
  std::ranges::push_heap(heap_, later);
}

Scheduled Scheduler::pop() {
  assert(!heap_.empty());
  std::ranges::pop_heap(heap_, later);
  Scheduled next = std::move(heap_.back());
  heap_.pop_back();
  return next;
}

TimeNs Channel::schedule(TimeNs now, Xoshiro256ss& rng) noexcept {
  TimeNs at = now + delay_;
  if (jitter_ > 0) at += uniform_int(rng, 0, jitter_);
  at = std::max(at, strict_ ? last_ + 1 : last_);
  last_ = at;
  return at;
}

}  // namespace lob::sim
