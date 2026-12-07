#include "lob/differential.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "lob/book.hpp"
#include "lob/codec.hpp"
#include "lob/enum_tokens.hpp"
#include "lob/events.hpp"
#include "lob/snapshot.hpp"

namespace lob {

namespace {

std::string status_name(ApplyStatus status) {
  switch (status) {
    case ApplyStatus::Applied:
      return "applied";
    case ApplyStatus::Rejected:
      return "rejected";
    case ApplyStatus::SequenceError:
      return "sequence error";
  }
  return "status " + std::to_string(static_cast<int>(status));
}

std::string describe(const ApplyResult& r) {
  std::string out = status_name(r.status);
  if (r.reject != RejectCode::None) {
    out += " (" + std::string(to_token(r.reject).value_or("?")) + ")";
  }
  return out + ", " + std::to_string(r.events) + " events";
}

// "101{1/1x5,2/2x4}": price{participant/cl_id x leaves, ...} in FIFO order, with order IDs.
std::string render(const LevelEntry& level) {
  std::string out = std::to_string(level.price) + '{';
  for (std::size_t i = 0; i < level.orders.size(); ++i) {
    const OrderEntry& o = level.orders[i];
    if (i > 0) out += ',';
    out += '#' + std::to_string(o.order_id) + ' ' + std::to_string(o.participant) + '/' +
           std::to_string(o.cl_id) + 'x' + std::to_string(o.leaves);
  }
  return out + '}';
}

std::optional<std::string> describe_side(const char* side, const std::vector<LevelEntry>& reference,
                                         const std::vector<LevelEntry>& candidate,
                                         const std::string& name) {
  const std::size_t n = std::max(reference.size(), candidate.size());
  for (std::size_t i = 0; i < n; ++i) {
    const bool has_ref = i < reference.size();
    const bool has_cand = i < candidate.size();
    if (has_ref && has_cand && reference[i] == candidate[i]) continue;
    return std::string(side) + " level " + std::to_string(i + 1) + " (best = 1) differs:\n" +
           "  reference " + (has_ref ? render(reference[i]) : "(none)") + "\n  " + name + ' ' +
           (has_cand ? render(candidate[i]) : "(none)");
  }
  return std::nullopt;
}

}  // namespace

std::optional<std::string> describe_result_difference(const ApplyResult& reference,
                                                      const ApplyResult& candidate,
                                                      const std::string& name) {
  if (reference == candidate) return std::nullopt;
  return "apply result differs: reference " + describe(reference) + "; " + name + ' ' +
         describe(candidate);
}

std::optional<std::string> describe_event_difference(std::span<const Event> reference,
                                                     std::span<const Event> candidate,
                                                     const std::string& name) {
  const std::size_t common = std::min(reference.size(), candidate.size());
  for (std::size_t i = 0; i < common; ++i) {
    if (reference[i] == candidate[i]) continue;
    return "event " + std::to_string(i + 1) + " of the command differs:\n  reference " +
           format_event_row(reference[i]) + "\n  " + name + ' ' + format_event_row(candidate[i]);
  }
  if (reference.size() == candidate.size()) return std::nullopt;
  const bool reference_longer = reference.size() > candidate.size();
  const Event& extra = reference_longer ? reference[common] : candidate[common];
  return "the reference emitted " + std::to_string(reference.size()) + " events, " + name + ' ' +
         std::to_string(candidate.size()) + "; first extra (" +
         (reference_longer ? std::string("reference") : name) + "): " + format_event_row(extra);
}

std::optional<std::string> describe_snapshot_difference(const Snapshot& reference,
                                                        const Snapshot& candidate,
                                                        const std::string& name) {
  if (reference == candidate) return std::nullopt;
  const auto counter = [&](const char* field, std::uint64_t a,
                           std::uint64_t b) -> std::optional<std::string> {
    if (a == b) return std::nullopt;
    return std::string("snapshot ") + field + " differs: reference " + std::to_string(a) + ", " +
           name + ' ' + std::to_string(b);
  };
  if (auto d = counter("last_seq", reference.last_seq, candidate.last_seq)) return d;
  if (auto d = counter("last_event_seq", reference.last_event_seq, candidate.last_event_seq)) {
    return d;
  }
  if (auto d = counter("last_order_id", reference.last_order_id, candidate.last_order_id)) {
    return d;
  }
  if (reference.client_id_marks != candidate.client_id_marks) {
    return "snapshot client-ID marks differ (" + std::to_string(reference.client_id_marks.size()) +
           " in the reference, " + std::to_string(candidate.client_id_marks.size()) + " in " +
           name + ")";
  }
  if (auto d = describe_side("bid", reference.bids, candidate.bids, name)) return "snapshot " + *d;
  if (auto d = describe_side("ask", reference.asks, candidate.asks, name)) return "snapshot " + *d;
  return "snapshots differ";  // format_version
}

std::vector<Envelope> renumbered(std::vector<Envelope> commands) {
  Seq seq = 0;
  for (Envelope& e : commands) e.seq = ++seq;
  return commands;
}

}  // namespace lob
