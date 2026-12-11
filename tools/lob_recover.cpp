// lob_recover: rebuild the book from a snapshot (or an empty book) plus the journal records after
// it, as a restart after a crash would, and print counts and canonical hashes. The state_hash
// equals that of the uninterrupted run.
//
// Exit codes: 0 ok, 1 events differ from --expect, 2 usage error, 3 input error, 4 output error,
// 5 invariant violation, 6 internal error.

#include <fstream>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "cli.hpp"
#include "lob/replay.hpp"

namespace {

using lob::ReplayStatus;

constexpr std::string_view kUsage =
    "usage: lob_recover JOURNAL.csv [--snapshot SNAPSHOT.csv] [--strict]\n"
    "                   [--expect EVENTS.csv] [--events OUT.csv | --events -]\n"
    "                   [--engine NAME] [--check-invariants]\n"
    "\n"
    "Restores SNAPSHOT (or starts from an empty book), applies the journal records after it,\n"
    "and prints counts and canonical hashes.\n"
    "  --snapshot FILE         start from this snapshot file\n"
    "  --strict                treat a torn final journal record as an error (by default it is\n"
    "                          dropped and reported, as an interrupted append leaves it)\n"
    "  --expect FILE           the uninterrupted run's events; events up to the snapshot are\n"
    "                          skipped and the rest must match\n"
    "  --events FILE           write the recovered events to FILE ('-' for stdout)\n"
    "  --engine NAME           reference (default), pooled or ladder\n"
    "  --check-invariants      run the engine's full self-check after every command (slow)\n"
    "\n"
    "Exit codes: 0 ok, 1 mismatch, 2 usage error, 3 input error, 4 output error,\n"
    "5 invariant violation, 6 internal error.\n";

struct Arguments {
  std::string journal;
  std::optional<std::string> snapshot;
  std::optional<std::string> expect;
  std::optional<std::string> events;
  lob::RecoverOptions options;
};

std::optional<std::string> parse(std::span<char* const> argv, Arguments& args) {
  for (std::size_t i = 1; i < argv.size(); ++i) {
    const std::string_view arg = argv[i];
    if (!arg.starts_with("--")) {
      if (!args.journal.empty()) return "more than one journal given";
      args.journal = arg;
    } else if (arg == "--strict") {
      args.options.torn_tail = lob::TornTail::Reject;
    } else if (arg == "--check-invariants") {
      args.options.check_invariants = true;
    } else if (i + 1 >= argv.size()) {
      return "option " + std::string(arg) + " needs a value";
    } else if (const std::string_view value = argv[++i]; arg == "--snapshot") {
      args.snapshot = value;
    } else if (arg == "--expect") {
      args.expect = value;
    } else if (arg == "--events") {
      args.events = value;
    } else if (arg == "--engine") {
      args.options.engine = value;
    } else {
      return "unknown option " + std::string(arg);
    }
  }
  if (args.journal.empty()) return std::string("no journal given");
  return std::nullopt;
}

bool open_input(std::ifstream& file, const std::string& path) {
  file.open(path, std::ios::binary);
  if (!file) std::cerr << "lob_recover: cannot open " << path << '\n';
  return static_cast<bool>(file);
}

void print_summary(std::ostream& out, const lob::ReplaySummary& s, const Arguments& args) {
  out << "engine         " << args.options.engine << '\n';
  if (args.snapshot) {
    out << "snapshot       seq " << s.snapshot_seq << " (" << *args.snapshot << ")\n";
  } else {
    out << "snapshot       none: started from an empty book\n";
  }
  out << "skipped        " << s.skipped << " journal records already in the snapshot\n";
  lob::cli::print_counts(out, s);
  if (const auto& tail = s.discarded_tail) {
    out << "discarded      " << tail->bytes << " bytes at byte " << tail->offset << " (line "
        << tail->line << "): " << tail->reason << '\n';
  }
  lob::cli::print_result(out, s, args.expect);
}

int run(std::span<char* const> argv) {
  Arguments args;
  if (const auto problem = parse(argv, args)) {
    std::cerr << "lob_recover: " << *problem << "\n\n" << kUsage;
    return static_cast<int>(ReplayStatus::UsageError);
  }
  const auto input_error = static_cast<int>(ReplayStatus::InputError);
  std::ifstream journal;
  if (!open_input(journal, args.journal)) return input_error;
  std::ifstream snapshot;
  if (args.snapshot) {
    if (!open_input(snapshot, *args.snapshot)) return input_error;
    args.options.snapshot = &snapshot;
  }
  std::ifstream expected;
  if (args.expect) {
    if (!open_input(expected, *args.expect)) return input_error;
    args.options.expected_events = &expected;
  }
  std::ofstream events_file;
  const bool events_to_stdout = args.events && *args.events == "-";
  if (events_to_stdout) {
    args.options.events_out = &std::cout;
  } else if (args.events) {
    events_file.open(*args.events, std::ios::binary | std::ios::trunc);
    if (!events_file) {
      std::cerr << "lob_recover: cannot create " << *args.events << '\n';
      return static_cast<int>(ReplayStatus::OutputError);
    }
    args.options.events_out = &events_file;
  }

  lob::ReplaySummary summary = lob::recover(journal, args.options);
  if (events_file.is_open()) {
    events_file.close();
    if (!events_file && summary.status == ReplayStatus::Ok) {
      summary.status = ReplayStatus::OutputError;
      summary.message = "could not finish writing " + args.events.value_or("");
    }
  }
  print_summary(events_to_stdout ? std::cerr : std::cout, summary, args);
  return static_cast<int>(summary.status);
}

}  // namespace

int main(int argc, char** argv) {
  return lob::cli::guarded("lob_recover", [&] {
    return run(std::span<char* const>(argv, static_cast<std::size_t>(argc)));
  });
}
