#include "lob/replay.hpp"

#include <array>
#include <istream>
#include <optional>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include "lob/book.hpp"
#include "lob/canonical.hpp"
#include "lob/codec.hpp"
#include "lob/hash.hpp"
#include "lob/reference_book.hpp"

namespace lob {
namespace {

constexpr std::array<std::string_view, 1> kEngines{"reference"};

struct BufferSink {
  std::vector<Event> events;
  void on_event(const Event& event) { events.push_back(event); }
};

// Drives one replay: applies each command, then hashes, writes and compares its events.
class Replayer {
 public:
  Replayer(std::ostream* out, std::optional<EventReader> expected)
      : out_(out), expected_(std::move(expected)) {}

  template <OrderBook Book>
  [[nodiscard]] ReplaySummary run(Book& book, CommandReader& reader) {
    Seq last_seq = 0;
    while (const std::optional<Envelope> envelope = next_command(reader)) {
      sink_.events.clear();
      const ApplyResult result = book.apply(*envelope, sink_);
      if (result.status == ApplyStatus::SequenceError) {
        fail(ReplayStatus::InputError, "sequence error: command seq " +
                                           std::to_string(envelope->seq) + " does not follow seq " +
                                           std::to_string(last_seq));
        break;
      }
      last_seq = envelope->seq;
      ++summary_.commands;
      encode(command_hash_, *envelope);
      if (result.status == ApplyStatus::Rejected) ++summary_.rejects;
      for (const Event& event : sink_.events) handle(event);
      if (out_ != nullptr && !*out_) {
        fail(ReplayStatus::OutputError, "could not write the events file");
        break;
      }
    }
    if (comparing() && next_expected()) {
      fail(ReplayStatus::Mismatch, "the expected file has more events than the " +
                                       std::to_string(summary_.events) + " produced");
    }
    summary_.commands_hash = command_hash_.value();
    summary_.events_hash = event_hash_.value();
    summary_.state_hash = hash_state(book.snapshot());
    return std::move(summary_);
  }

 private:
  void handle(const Event& event) {
    ++summary_.events;
    if (event.type == EventType::Trade) ++summary_.trades;
    encode(event_hash_, event);
    if (out_ != nullptr) write_event(*out_, event);
    if (!comparing()) return;  // only the first difference is reported
    const std::optional<Event> want = next_expected();
    if (summary_.status != ReplayStatus::Ok) return;  // the expected file is malformed
    if (!want) {
      fail(ReplayStatus::Mismatch,
           "produced more events than expected; first extra event:\n  " + format_event_row(event));
    } else if (*want != event) {
      fail(ReplayStatus::Mismatch, "first difference at event " + std::to_string(summary_.events) +
                                       ":\n  expected " + format_event_row(*want) +
                                       "\n  produced " + format_event_row(event));
    }
  }

  [[nodiscard]] bool comparing() const {
    return expected_.has_value() && summary_.status == ReplayStatus::Ok;
  }

  // Malformed input ends the replay with InputError; nothing is skipped.
  std::optional<Envelope> next_command(CommandReader& reader) {
    try {
      return reader.next();
    } catch (const CodecError& error) {
      fail(ReplayStatus::InputError, std::string("commands: ") + error.what());
      return std::nullopt;
    }
  }

  std::optional<Event> next_expected() {
    if (!expected_) return std::nullopt;
    try {
      return expected_->next();
    } catch (const CodecError& error) {
      fail(ReplayStatus::InputError, std::string("expected events: ") + error.what());
      return std::nullopt;
    }
  }

  void fail(ReplayStatus status, std::string message) {
    summary_.status = status;
    summary_.message = std::move(message);
  }

  std::ostream* out_;
  std::optional<EventReader> expected_;
  ReplaySummary summary_;
  BufferSink sink_;
  Fnv1a64 command_hash_;
  Fnv1a64 event_hash_;
};

ReplaySummary failure(ReplayStatus status, std::string message) {
  ReplaySummary summary;
  summary.status = status;
  summary.message = std::move(message);
  return summary;
}

}  // namespace

std::span<const std::string_view> engine_names() noexcept { return kEngines; }

ReplaySummary replay(std::istream& commands, const ReplayOptions& options) {
  if (options.engine != kEngines[0]) {
    return failure(ReplayStatus::UsageError,
                   "unknown engine '" + options.engine + "' (available: reference)");
  }
  std::optional<EventReader> expected;
  if (options.expected_events != nullptr) {
    try {
      expected.emplace(*options.expected_events);
    } catch (const CodecError& error) {
      return failure(ReplayStatus::InputError, std::string("expected events: ") + error.what());
    }
  }
  std::optional<CommandReader> reader;
  try {
    reader.emplace(commands);
  } catch (const CodecError& error) {
    return failure(ReplayStatus::InputError, std::string("commands: ") + error.what());
  }
  const EngineConfig config{reader->header().instrument, options.capacity};
  if (const auto problem = validate(config)) {
    return failure(ReplayStatus::InputError, "invalid configuration: " + *problem);
  }
  if (options.events_out != nullptr) write_event_header(*options.events_out);

  ReferenceBook book(config);
  return Replayer(options.events_out, std::move(expected)).run(book, *reader);
}

}  // namespace lob
