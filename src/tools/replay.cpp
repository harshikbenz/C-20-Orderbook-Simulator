#include "lob/replay.hpp"

#include <array>
#include <filesystem>
#include <istream>
#include <new>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "lob/book.hpp"
#include "lob/canonical.hpp"
#include "lob/codec.hpp"
#include "lob/hash.hpp"
#include "lob/journal.hpp"
#include "lob/ladder_book.hpp"
#include "lob/pooled_book.hpp"
#include "lob/reference_book.hpp"
#include "lob/snapshot_io.hpp"

namespace lob {
namespace {

constexpr std::array<std::string_view, 3> kEngines{"reference", "pooled", "ladder"};

struct BufferSink {
  std::vector<Event> events;
  void on_event(const Event& event) { events.push_back(event); }
};

// Drives one run: checks each command's sequence number, applies it, then hashes, writes and
// compares its events. Hooks run before each command is applied (journaling) and after its
// events are handled (snapshots); either can stop the run by returning false.
class Replayer {
 public:
  struct Setup {
    std::ostream* events_out = nullptr;
    std::optional<EventReader> expected = std::nullopt;
    EventSeq skip_expected_through = 0;  // expected events at or before this were not re-run
    Seq start_seq = 0;                   // the last command already applied (from a snapshot)
    bool check_invariants = false;
  };

  explicit Replayer(Setup setup) : setup_(std::move(setup)), last_seq_(setup_.start_seq) {
    summary_.last_seq = last_seq_;
  }

  template <OrderBook Book, class Next, class Before, class After>
  void run(Book& book, const Next& next, const Before& before, const After& after) {
    while (!stopped()) {
      const std::optional<Envelope> envelope = next();
      if (!envelope || stopped()) break;
      if (envelope->seq != last_seq_ + 1) {
        fail(ReplayStatus::InputError, "sequence error: command seq " +
                                           std::to_string(envelope->seq) + " does not follow seq " +
                                           std::to_string(last_seq_));
        break;
      }
      if (!before(*envelope)) break;
      sink_.events.clear();
      const ApplyResult result = book.apply(*envelope, sink_);
      last_seq_ = envelope->seq;
      summary_.last_seq = last_seq_;
      ++summary_.commands;
      encode(command_hash_, *envelope);
      if (result.status == ApplyStatus::Rejected) ++summary_.rejects;
      for (const Event& event : sink_.events) handle(event);
      if (setup_.events_out != nullptr && !*setup_.events_out) {
        fail(ReplayStatus::OutputError, "could not write the events file");
        break;
      }
      if (setup_.check_invariants && !invariants_hold(book)) break;
      if (!after(book, *envelope)) break;
    }
  }

  template <OrderBook Book>
  [[nodiscard]] ReplaySummary finish(const Book& book) {
    if (comparing() && next_expected()) {
      fail(ReplayStatus::Mismatch, "the expected file has more events than the " +
                                       std::to_string(summary_.events) + " produced");
    }
    summary_.commands_hash = command_hash_.value();
    summary_.events_hash = event_hash_.value();
    summary_.state_hash = hash_state(book.snapshot());
    return std::move(summary_);
  }

  void fail(ReplayStatus status, std::string message) {
    summary_.status = status;
    summary_.message = std::move(message);
  }

  // Input, output and invariant failures stop the run; a mismatch does not.
  [[nodiscard]] bool stopped() const {
    return summary_.status != ReplayStatus::Ok && summary_.status != ReplayStatus::Mismatch;
  }
  [[nodiscard]] ReplaySummary& summary() noexcept { return summary_; }

 private:
  template <OrderBook Book>
  bool invariants_hold(const Book& book) {
    if constexpr (requires { book.check_invariants(); }) {
      if (const auto problem = book.check_invariants()) {
        fail(ReplayStatus::InvariantViolation,
             "after command seq " + std::to_string(last_seq_) + ": " + *problem);
        return false;
      }
    }
    return true;
  }

  void handle(const Event& event) {
    ++summary_.events;
    if (event.type == EventType::Trade) ++summary_.trades;
    encode(event_hash_, event);
    if (setup_.events_out != nullptr) write_event(*setup_.events_out, event);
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
    return setup_.expected.has_value() && summary_.status == ReplayStatus::Ok;
  }

  std::optional<Event> next_expected() {
    if (!setup_.expected) return std::nullopt;
    try {
      for (;;) {
        std::optional<Event> event = setup_.expected->next();
        if (!event || event->event_seq > setup_.skip_expected_through) return event;
      }
    } catch (const CodecError& error) {
      fail(ReplayStatus::InputError, std::string("expected events: ") + error.what());
      return std::nullopt;
    }
  }

  Setup setup_;
  Seq last_seq_;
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

std::optional<std::string> unknown_engine(const std::string& engine) {
  std::string names;
  for (const std::string_view name : kEngines) {
    if (engine == name) return std::nullopt;
    names += (names.empty() ? "" : ", ") + std::string(name);
  }
  return "unknown engine '" + engine + "' (available: " + names + ")";
}

// Calls run(std::type_identity<Book>{}) for the engine `name` names (already checked). The
// configuration and any snapshot were validated before, so an engine constructor can only fail
// because this engine cannot hold the configuration: memory, or the ladder's price band limit.
template <class Run>
ReplaySummary with_engine(const std::string& name, const Run& run) {
  try {
    if (name == "pooled") return run(std::type_identity<PooledBook>{});
    if (name == "ladder") return run(std::type_identity<LadderBook>{});
    return run(std::type_identity<ReferenceBook>{});
  } catch (const std::bad_alloc&) {
    return failure(ReplayStatus::InputError,
                   "the " + name + " engine could not allocate memory for the configured capacity");
  } catch (const std::invalid_argument& error) {
    return failure(ReplayStatus::InputError,
                   "the " + name + " engine cannot run this configuration: " + error.what());
  }
}

// Opens the expected events file; on failure returns the message.
std::optional<std::string> open_expected(std::istream* in, std::optional<EventReader>& reader) {
  if (in == nullptr) return std::nullopt;
  try {
    reader.emplace(*in);
  } catch (const CodecError& error) {
    return std::string("expected events: ") + error.what();
  }
  return std::nullopt;
}

// Writes snapshot-<seq>.csv files for replay().
class SnapshotWriter {
 public:
  SnapshotWriter(const ReplayOptions& options, const EngineConfig& config)
      : dir_(options.snapshot_dir), every_(options.snapshot_every), config_(&config) {}

  template <OrderBook Book>
  bool after(const Book& book, Seq seq, Replayer& replayer) {
    if (!dir_ || every_ == 0 || seq % every_ != 0) return true;
    return save(*dir_, book, seq, replayer);
  }

  // The final snapshot, unless the last command already produced one.
  template <OrderBook Book>
  void finish(const Book& book, Seq seq, Replayer& replayer) {
    if (dir_ && last_saved_ != seq && !replayer.stopped()) (void)save(*dir_, book, seq, replayer);
  }

 private:
  template <OrderBook Book>
  bool save(const std::filesystem::path& dir, const Book& book, Seq seq, Replayer& replayer) {
    const std::filesystem::path path = dir / snapshot_file_name(seq);
    if (const auto problem = save_snapshot(path, *config_, book.snapshot())) {
      replayer.fail(ReplayStatus::OutputError, "snapshot: " + *problem);
      return false;
    }
    last_saved_ = seq;
    ++replayer.summary().snapshots_written;
    return true;
  }

  std::optional<std::filesystem::path> dir_;
  std::uint64_t every_;
  const EngineConfig* config_;
  std::optional<Seq> last_saved_;
};

}  // namespace

std::span<const std::string_view> engine_names() noexcept { return kEngines; }

std::string snapshot_file_name(Seq seq) {
  constexpr std::size_t kDigits = 12;  // sorts correctly up to 10^12 commands
  std::string digits = std::to_string(seq);
  if (digits.size() < kDigits) digits.insert(0, kDigits - digits.size(), '0');
  return "snapshot-" + digits + ".csv";
}

ReplaySummary replay(std::istream& commands, const ReplayOptions& options) {
  if (auto problem = unknown_engine(options.engine)) {
    return failure(ReplayStatus::UsageError, *problem);
  }
  Replayer::Setup setup{.events_out = options.events_out,
                        .check_invariants = options.check_invariants};
  if (auto problem = open_expected(options.expected_events, setup.expected)) {
    return failure(ReplayStatus::InputError, *problem);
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
  std::optional<JournalWriter> journal;
  if (options.journal_out != nullptr) {
    journal.emplace(*options.journal_out, JournalHeader{.config = config});
  }

  return with_engine(options.engine, [&]<OrderBook Book>(std::type_identity<Book> /*engine*/) {
    Book book(config);
    Replayer replayer(std::move(setup));
    SnapshotWriter snapshots(options, config);
    const auto next = [&]() -> std::optional<Envelope> {
      try {
        return reader->next();
      } catch (const CodecError& error) {
        replayer.fail(ReplayStatus::InputError, std::string("commands: ") + error.what());
        return std::nullopt;
      }
    };
    // Write-ahead: the journal holds each command before the engine applies it.
    const auto before = [&](const Envelope& envelope) {
      if (!journal || journal->append(envelope)) return true;
      replayer.fail(ReplayStatus::OutputError, "could not write the journal");
      return false;
    };
    const auto after = [&](const Book& b, const Envelope& envelope) {
      return snapshots.after(b, envelope.seq, replayer);
    };
    replayer.run(book, next, before, after);
    snapshots.finish(book, replayer.summary().last_seq, replayer);
    return replayer.finish(book);
  });
}

namespace {

// The journal records after the snapshot, checking that they continue it without a gap.
class RecoverySource {
 public:
  RecoverySource(JournalReader& reader, Seq start, Replayer& replayer)
      : reader_(&reader), start_(start), replayer_(&replayer) {}

  std::optional<Envelope> next() {
    for (;;) {
      std::optional<Envelope> envelope;
      try {
        envelope = reader_->next();
      } catch (const CodecError& error) {
        replayer_->fail(ReplayStatus::InputError, std::string("journal: ") + error.what());
        return std::nullopt;
      }
      if (!envelope) {
        if (reader_->records() > 0 && reader_->last_seq() < start_) {
          replayer_->fail(ReplayStatus::InputError,
                          "the journal ends at seq " + std::to_string(reader_->last_seq()) +
                              ", before the snapshot's seq " + std::to_string(start_));
        }
        return std::nullopt;
      }
      if (envelope->seq <= start_) {
        ++skipped_;  // already in the snapshot; its checksum has still been verified
        continue;
      }
      if (!continued_ && envelope->seq != start_ + 1) {
        replayer_->fail(ReplayStatus::InputError,
                        "the snapshot ends at seq " + std::to_string(start_) +
                            " but the journal continues at seq " + std::to_string(envelope->seq));
        return std::nullopt;
      }
      continued_ = true;
      return envelope;
    }
  }

  [[nodiscard]] std::uint64_t skipped() const noexcept { return skipped_; }

 private:
  JournalReader* reader_;
  Seq start_;
  Replayer* replayer_;
  std::uint64_t skipped_ = 0;
  bool continued_ = false;
};

}  // namespace

ReplaySummary recover(std::istream& journal, const RecoverOptions& options) {
  if (auto problem = unknown_engine(options.engine)) {
    return failure(ReplayStatus::UsageError, *problem);
  }
  Replayer::Setup setup{.events_out = options.events_out,
                        .check_invariants = options.check_invariants};
  if (auto problem = open_expected(options.expected_events, setup.expected)) {
    return failure(ReplayStatus::InputError, *problem);
  }
  std::optional<JournalReader> reader;
  try {
    reader.emplace(journal, options.torn_tail);
  } catch (const CodecError& error) {
    return failure(ReplayStatus::InputError, std::string("journal: ") + error.what());
  }
  const EngineConfig& config = reader->header().config;
  std::optional<Snapshot> snapshot;
  if (options.snapshot != nullptr) {
    try {
      SnapshotFile file = read_snapshot(*options.snapshot);
      if (file.config != config) {
        return failure(ReplayStatus::InputError,
                       "the snapshot and the journal were written with different configurations");
      }
      snapshot = std::move(file.snapshot);
    } catch (const CodecError& error) {
      return failure(ReplayStatus::InputError, std::string("snapshot: ") + error.what());
    }
  }
  const Seq start = snapshot ? snapshot->last_seq : 0;
  setup.start_seq = start;
  setup.skip_expected_through = snapshot ? snapshot->last_event_seq : 0;
  if (options.events_out != nullptr) write_event_header(*options.events_out);

  return with_engine(options.engine, [&]<OrderBook Book>(std::type_identity<Book> /*engine*/) {
    Book book = snapshot ? Book(config, *snapshot) : Book(config);
    Replayer replayer(std::move(setup));
    RecoverySource source(*reader, start, replayer);
    const auto next = [&source] { return source.next(); };
    const auto before = [](const Envelope& /*envelope*/) { return true; };
    const auto after = [](const Book& /*book*/, const Envelope& /*envelope*/) { return true; };
    replayer.run(book, next, before, after);
    ReplaySummary summary = replayer.finish(book);
    summary.snapshot_seq = start;
    summary.skipped = source.skipped();
    summary.discarded_tail = reader->discarded();
    return summary;
  });
}

}  // namespace lob
