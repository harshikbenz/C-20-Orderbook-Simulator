#pragma once

// The interface every matching engine implements (reference, pooled, ladder). It is a C++20
// concept rather than a virtual base class: benchmarks and differential tests are templates over
// the engine and the sink, so the timed loop has no virtual dispatch and every engine is measured
// on equal terms. Tools pick an engine by name and call a template, so there is no virtual adapter.

#include <concepts>
#include <cstdint>

#include "lob/commands.hpp"
#include "lob/config.hpp"
#include "lob/events.hpp"
#include "lob/snapshot.hpp"
#include "lob/types.hpp"

namespace lob {

enum class ApplyStatus : std::uint8_t {
  Applied = 1,        // command accepted; events emitted
  Rejected = 2,       // one REJECT event emitted; book liquidity unchanged
  SequenceError = 3,  // envelope.seq != last_seq + 1; nothing emitted, state unchanged; fatal
};

struct ApplyResult {
  ApplyStatus status{};
  RejectCode reject{};
  std::uint32_t events{};  // number of events emitted for this command
  friend bool operator==(const ApplyResult&, const ApplyResult&) = default;
};

struct TopOfBook {
  Price bid_price{};  // 0 = no bids
  Qty bid_qty{};      // total quantity at the best bid
  Price ask_price{};  // 0 = no asks
  Qty ask_qty{};
  friend bool operator==(const TopOfBook&, const TopOfBook&) = default;
};

// Receives events by const reference; must copy what it keeps (no pointers into the book escape).
template <class S>
concept EventSink = requires(S& sink, const Event& event) { sink.on_event(event); };

// Minimal sink: used to state the OrderBook concept and as the throughput-benchmark sink.
struct CountingSink {
  std::uint64_t count = 0;
  void on_event(const Event& /*event*/) noexcept { ++count; }
};
static_assert(EventSink<CountingSink>);

// Every engine starts either empty or from a snapshot (crash recovery, docs/semantics.md
// section 14), and the restored book must return that same snapshot.
template <class B>
concept OrderBook =
    std::constructible_from<B, EngineConfig> &&
    std::constructible_from<B, EngineConfig, const Snapshot&> &&
    requires(B& book, const B& const_book, const Envelope& envelope, CountingSink& sink) {
      { book.apply(envelope, sink) } -> std::same_as<ApplyResult>;
      { const_book.top() } -> std::same_as<TopOfBook>;
      { const_book.snapshot() } -> std::same_as<Snapshot>;
    };

}  // namespace lob
