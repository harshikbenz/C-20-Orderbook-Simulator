#pragma once

// The differential runner (gate LOB-A3) and its shrinker.
//
// The reference engine is the oracle. One or more candidate engines are fed the same commands in
// lockstep, and after every command each must agree with the reference on the ApplyResult, every
// field of every event, and the complete snapshot (levels, FIFO order, leaves, counters, client-ID
// marks); every engine must also pass its own structural self-check. With several candidates
// (lob_diff --engine all) that makes all engines agree with each other. The commands come from the
// seeded StreamGenerator, which watches the reference engine's events to aim cancels and replaces
// at live orders, or from a fixed list.
//
// On a divergence, shrink_commands() cuts the commands up to it down to a 1-minimal list that
// still diverges (delta debugging: removing any single remaining command makes the engines agree),
// renumbered from seq 1. That list is the bug report: small enough to read and to turn into a test.
//
// The runner is a template over the candidates, so a test can pass a deliberately broken engine.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "lob/book.hpp"
#include "lob/canonical.hpp"
#include "lob/commands.hpp"
#include "lob/config.hpp"
#include "lob/events.hpp"
#include "lob/hash.hpp"
#include "lob/reference_book.hpp"
#include "lob/snapshot.hpp"
#include "lob/stream_generator.hpp"

namespace lob {

struct DiffOptions {
  bool check_invariants = true;  // run every engine's self-check after every command
  // Compare full snapshots after every command (the A3 condition). Off, they are compared only
  // after the last command, which still catches every divergence that persists.
  bool snapshot_every_command = true;
};

// The name an engine goes by in reports: its kName, or "candidate".
template <class Book>
[[nodiscard]] constexpr std::string_view engine_name() noexcept {
  if constexpr (requires { Book::kName; }) {
    return Book::kName;
  } else {
    return "candidate";
  }
}

struct DiffStats {
  std::uint64_t commands = 0;
  std::uint64_t events = 0;
  std::uint64_t rejects = 0;
  std::uint64_t trades = 0;
  std::size_t peak_orders = 0;
  std::uint64_t events_hash = 0;  // over the reference engine's events
  std::uint64_t state_hash = 0;   // the reference engine's final state
};

struct Divergence {
  Seq seq = 0;         // the command after which the engines first differ
  std::string engine;  // the candidate that differs from the reference (empty: the reference)
  std::string what;    // what differs, with both engines' values
};

struct DiffResult {
  DiffStats stats;
  std::optional<Divergence> divergence;
  std::vector<Envelope> commands;  // every command applied, through the divergent one
};

// ---- descriptions (differential.cpp) ---------------------------------------------------------

// Each returns nullopt when the two sides are equal.
[[nodiscard]] std::optional<std::string> describe_result_difference(const ApplyResult& reference,
                                                                    const ApplyResult& candidate,
                                                                    const std::string& name);
[[nodiscard]] std::optional<std::string> describe_event_difference(std::span<const Event> reference,
                                                                   std::span<const Event> candidate,
                                                                   const std::string& name);
[[nodiscard]] std::optional<std::string> describe_snapshot_difference(const Snapshot& reference,
                                                                      const Snapshot& candidate,
                                                                      const std::string& name);

// The same commands with seq renumbered 1..n (exchange times are kept).
[[nodiscard]] std::vector<Envelope> renumbered(std::vector<Envelope> commands);

// ---- the runner ------------------------------------------------------------------------------

namespace detail {

struct CollectingSink {
  std::vector<Event> events;
  void on_event(const Event& event) { events.push_back(event); }
};

// The reference engine and the candidates, stepped together on the same commands. Every
// candidate must match the reference after every command, so all of them agree with each other.
template <OrderBook... Candidates>
class Lockstep {
 public:
  Lockstep(const EngineConfig& config, const DiffOptions& options)
      : options_(&options), reference_(config), candidates_(config_for<Candidates>(config)...) {}

  // Applies one command to every engine; returns the first difference, if any.
  std::optional<std::string> step(const Envelope& envelope, DiffStats& stats) {
    reference_events_.events.clear();
    reference_result_ = ApplyResult{};
    diverged_.clear();
    try {
      reference_result_ = reference_.apply(envelope, reference_events_);
    } catch (const std::exception& error) {
      return std::string("the reference engine threw: ") + error.what();
    }
    if (options_->check_invariants) {
      if (auto problem = reference_.check_invariants()) {
        return "the reference engine broke an invariant: " + *problem;
      }
    }
    std::optional<std::string> difference;
    std::apply(
        [&](Candidates&... books) {
          (void)((difference = step_candidate(books, envelope)).has_value() || ...);
        },
        candidates_);
    if (difference) return difference;
    if (options_->snapshot_every_command) {
      if (auto d = compare_snapshots()) return d;
    }
    ++stats.commands;
    stats.events += reference_events_.events.size();
    if (reference_result_.status == ApplyStatus::Rejected) ++stats.rejects;
    for (const Event& e : reference_events_.events) {
      if (e.type == EventType::Trade) ++stats.trades;
      encode(events_hash_, e);
    }
    stats.peak_orders = std::max(stats.peak_orders, reference_.live_orders());
    return std::nullopt;
  }

  // Final comparison (when snapshots were not compared after every command) and final hashes.
  std::optional<std::string> finish(DiffStats& stats) {
    stats.events_hash = events_hash_.value();
    stats.state_hash = hash_state(reference_.snapshot());
    return options_->snapshot_every_command ? std::nullopt : compare_snapshots();
  }

  // What the reference engine did with the last command, and its book now.
  [[nodiscard]] const std::vector<Event>& reference_events() const noexcept {
    return reference_events_.events;
  }
  [[nodiscard]] const ApplyResult& reference_result() const noexcept { return reference_result_; }
  [[nodiscard]] const ReferenceBook& reference() const noexcept { return reference_; }
  // The candidate the last difference was found in; empty if it was the reference engine.
  [[nodiscard]] const std::string& diverged() const noexcept { return diverged_; }

 private:
  // One copy of the configuration per candidate (an engine takes its configuration by value).
  template <class Book>
  static EngineConfig config_for(const EngineConfig& config) {
    return config;
  }

  template <class Book>
  std::optional<std::string> step_candidate(Book& book, const Envelope& envelope) {
    const std::string name(engine_name<Book>());
    candidate_events_.events.clear();
    ApplyResult produced;
    try {
      produced = book.apply(envelope, candidate_events_);
    } catch (const std::exception& error) {
      diverged_ = name;
      return name + " threw: " + error.what();
    }
    std::optional<std::string> d = describe_result_difference(reference_result_, produced, name);
    if (!d) d = describe_event_difference(reference_events_.events, candidate_events_.events, name);
    if (!d && options_->check_invariants) {
      if constexpr (requires { book.check_invariants(); }) {
        if (auto problem = book.check_invariants()) d = name + " broke an invariant: " + *problem;
      }
    }
    if (d) diverged_ = name;
    return d;
  }

  [[nodiscard]] std::optional<std::string> compare_snapshots() {
    const Snapshot expected = reference_.snapshot();
    std::optional<std::string> difference;
    std::apply(
        [&](const Candidates&... books) {
          (void)((difference = snapshot_difference(expected, books)).has_value() || ...);
        },
        candidates_);
    return difference;
  }

  template <class Book>
  std::optional<std::string> snapshot_difference(const Snapshot& expected, const Book& book) {
    const std::string name(engine_name<Book>());
    auto d = describe_snapshot_difference(expected, book.snapshot(), name);
    if (d) diverged_ = name;
    return d;
  }

  const DiffOptions* options_;
  ReferenceBook reference_;
  std::tuple<Candidates...> candidates_;
  CollectingSink reference_events_;
  CollectingSink candidate_events_;
  ApplyResult reference_result_;
  std::string diverged_;
  Fnv1a64 events_hash_;
};

}  // namespace detail

// Generates `commands` commands from `seed` for `workload` and compares the engines on them.
template <OrderBook... Candidates>
DiffResult diff_generated(const Workload& workload, std::uint64_t seed, std::uint64_t commands,
                          const DiffOptions& options = {}) {
  detail::Lockstep<Candidates...> engines(stream_config(workload.shape, workload.capacity),
                                          options);
  StreamGenerator generator(seed, workload.shape);
  DiffResult result;
  result.commands.reserve(static_cast<std::size_t>(commands));
  for (Seq seq = 1; seq <= commands; ++seq) {
    const Envelope& envelope = result.commands.emplace_back(
        Envelope{seq, static_cast<TimeNs>(seq) * 1000, generator.next()});
    if (auto what = engines.step(envelope, result.stats)) {
      result.divergence = Divergence{seq, engines.diverged(), std::move(*what)};
      return result;
    }
    for (const Event& e : engines.reference_events()) generator.observe(e);
  }
  if (auto what = engines.finish(result.stats)) {
    result.divergence = Divergence{commands, engines.diverged(), std::move(*what)};
  }
  return result;
}

// Compares the engines on a fixed list of commands, which must be numbered from seq 1.
template <OrderBook... Candidates>
DiffResult diff_commands(const EngineConfig& config, std::span<const Envelope> commands,
                         const DiffOptions& options = {}) {
  detail::Lockstep<Candidates...> engines(config, options);
  DiffResult result;
  for (const Envelope& envelope : commands) {
    result.commands.push_back(envelope);
    if (auto what = engines.step(envelope, result.stats)) {
      result.divergence = Divergence{envelope.seq, engines.diverged(), std::move(*what)};
      return result;
    }
  }
  if (auto what = engines.finish(result.stats)) {
    result.divergence = Divergence{commands.empty() ? 0 : commands.back().seq, engines.diverged(),
                                   std::move(*what)};
  }
  return result;
}

// Delta debugging (Zeller's ddmin, complements only): repeatedly tries removing one of n chunks,
// halving the chunk size when no removal keeps the failure, until single items are tried. The
// result is 1-minimal: still_fails(result) holds and removing any one item makes it false.
// Precondition: still_fails(items). `max_tests` bounds the work; when it runs out, the smallest
// failing list found so far is returned.
template <class T, class StillFails>
std::vector<T> shrink_list(std::vector<T> items, const StillFails& still_fails,
                           std::uint64_t max_tests = 100'000, std::uint64_t* tests_run = nullptr) {
  std::uint64_t tests = 0;
  std::size_t n = 2;
  while (items.size() >= 2 && tests < max_tests) {
    const std::size_t chunk = (items.size() + n - 1) / n;
    bool reduced = false;
    for (std::size_t start = 0; start < items.size() && tests < max_tests; start += chunk) {
      std::vector<T> candidate;
      candidate.reserve(items.size());
      const std::size_t stop = std::min(start + chunk, items.size());
      candidate.insert(candidate.end(), items.begin(),
                       items.begin() + static_cast<std::ptrdiff_t>(start));
      candidate.insert(candidate.end(), items.begin() + static_cast<std::ptrdiff_t>(stop),
                       items.end());
      ++tests;
      if (still_fails(candidate)) {
        items = std::move(candidate);
        n = std::max<std::size_t>(n - 1, 2);
        reduced = true;
        break;
      }
    }
    if (!reduced) {
      if (n >= items.size()) break;  // every single item was tried: 1-minimal
      n = std::min(n * 2, items.size());
    }
  }
  if (tests_run != nullptr) *tests_run = tests;
  return items;
}

// The smallest command list (renumbered from seq 1) on which the engines still diverge.
// Precondition: they diverge on `commands`.
template <OrderBook... Candidates>
std::vector<Envelope> shrink_commands(const EngineConfig& config, std::vector<Envelope> commands,
                                      DiffOptions options = {},
                                      std::uint64_t* tests_run = nullptr) {
  options.snapshot_every_command = false;  // events every command, state once at the end: faster
  const auto still_fails = [&](const std::vector<Envelope>& candidate) {
    const std::vector<Envelope> numbered = renumbered(candidate);
    return diff_commands<Candidates...>(config, numbered, options).divergence.has_value();
  };
  return renumbered(shrink_list(std::move(commands), still_fails, 100'000, tests_run));
}

}  // namespace lob
