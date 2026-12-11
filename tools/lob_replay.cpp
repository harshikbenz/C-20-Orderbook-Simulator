// lob_replay: replay a command file through an engine, print counts and canonical hashes, and
// optionally write the events, a journal and snapshots, or compare the events with a file.
//
// Exit codes: 0 ok, 1 events differ from --expect, 2 usage error, 3 input error, 4 output error,
// 5 invariant violation, 6 internal error.

#include <cstdint>
#include <filesystem>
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
    "usage: lob_replay COMMANDS.csv [--expect EVENTS.csv] [--events OUT.csv | --events -]\n"
    "                  [--journal JOURNAL.csv] [--snapshot-dir DIR [--snapshot-every N]]\n"
    "                  [--engine NAME] [--max-orders N] [--max-levels N] [--max-participants N]\n"
    "                  [--check-invariants]\n"
    "\n"
    "Replays COMMANDS.csv and prints counts and canonical hashes.\n"
    "  --expect FILE           compare every event with FILE; exit 1 at the first difference\n"
    "  --events FILE           write the events to FILE ('-' for stdout; the summary then goes\n"
    "                          to stderr)\n"
    "  --journal FILE          write a checksummed journal; each command is written before it\n"
    "                          is applied\n"
    "  --snapshot-dir DIR      write DIR/snapshot-<seq>.csv after the last command, and after\n"
    "  --snapshot-every N      every N-th command when N is given\n"
    "  --engine NAME           reference (default), pooled or ladder\n"
    "  --max-orders N          capacity limits (defaults: 100000 orders, 10000 levels,\n"
    "  --max-levels N          1024 participants)\n"
    "  --max-participants N\n"
    "  --check-invariants      run the engine's full self-check after every command (slow)\n"
    "\n"
    "Exit codes: 0 ok, 1 mismatch, 2 usage error, 3 input error, 4 output error,\n"
    "5 invariant violation, 6 internal error.\n";

struct Arguments {
  std::string commands;
  std::optional<std::string> expect;
  std::optional<std::string> events;
  std::optional<std::string> journal;
  lob::ReplayOptions options;
};

// The capacity limit a --max-* option sets, or nullptr for any other option.
std::uint32_t* capacity_field(lob::Capacity& capacity, std::string_view option) {
  if (option == "--max-orders") return &capacity.max_live_orders;
  if (option == "--max-levels") return &capacity.max_price_levels;
  if (option == "--max-participants") return &capacity.max_participants;
  return nullptr;
}

// Applies one option that takes a value. Returns an error message, or nullopt.
std::optional<std::string> apply_option(std::string_view arg, std::string_view value,
                                        Arguments& args) {
  lob::ReplayOptions& o = args.options;
  if (arg == "--expect") {
    args.expect = value;
  } else if (arg == "--events") {
    args.events = value;
  } else if (arg == "--journal") {
    args.journal = value;
  } else if (arg == "--snapshot-dir") {
    o.snapshot_dir = std::filesystem::path(value);
  } else if (arg == "--engine") {
    o.engine = value;
  } else if (arg == "--snapshot-every") {
    const auto every = lob::cli::parse_positive<std::uint64_t>(value);
    if (!every) {
      return "--snapshot-every needs a positive integer, got '" + std::string(value) + "'";
    }
    o.snapshot_every = *every;
  } else if (std::uint32_t* field = capacity_field(o.capacity, arg)) {
    const auto count = lob::cli::parse_positive<std::uint32_t>(value);
    if (!count) {
      return std::string(arg) + " needs a positive integer, got '" + std::string(value) + "'";
    }
    *field = *count;
  } else {
    return "unknown option " + std::string(arg);
  }
  return std::nullopt;
}

// Returns an error message, or nullopt when the arguments are valid.
std::optional<std::string> parse(std::span<char* const> argv, Arguments& args) {
  for (std::size_t i = 1; i < argv.size(); ++i) {
    const std::string_view arg = argv[i];
    if (!arg.starts_with("--")) {
      if (!args.commands.empty()) return "more than one commands file given";
      args.commands = arg;
    } else if (arg == "--check-invariants") {
      args.options.check_invariants = true;
    } else if (i + 1 >= argv.size()) {
      return "option " + std::string(arg) + " needs a value";
    } else if (auto problem = apply_option(arg, argv[++i], args)) {
      return problem;
    }
  }
  if (args.commands.empty()) return std::string("no commands file given");
  if (args.options.snapshot_every != 0 && !args.options.snapshot_dir) {
    return std::string("--snapshot-every needs --snapshot-dir");
  }
  return std::nullopt;
}

// Opens an output file; returns false (and reports) if it cannot be created.
bool open_output(std::ofstream& file, const std::string& path) {
  file.open(path, std::ios::binary | std::ios::trunc);
  if (!file) std::cerr << "lob_replay: cannot create " << path << '\n';
  return static_cast<bool>(file);
}

// Closes an output file; a failure turns an Ok result into an output error.
void finish_output(std::ofstream& file, const std::string& path, lob::ReplaySummary& summary) {
  if (!file.is_open()) return;
  file.close();
  if (!file && summary.status == ReplayStatus::Ok) {
    summary.status = ReplayStatus::OutputError;
    summary.message = "could not finish writing " + path;
  }
}

int run(std::span<char* const> argv) {
  Arguments args;
  if (const auto problem = parse(argv, args)) {
    std::cerr << "lob_replay: " << *problem << "\n\n" << kUsage;
    return static_cast<int>(ReplayStatus::UsageError);
  }
  std::ifstream commands(args.commands, std::ios::binary);
  if (!commands) {
    std::cerr << "lob_replay: cannot open " << args.commands << '\n';
    return static_cast<int>(ReplayStatus::InputError);
  }
  std::ifstream expected;
  if (args.expect) {
    expected.open(*args.expect, std::ios::binary);
    if (!expected) {
      std::cerr << "lob_replay: cannot open " << *args.expect << '\n';
      return static_cast<int>(ReplayStatus::InputError);
    }
    args.options.expected_events = &expected;
  }
  const auto output_error = static_cast<int>(ReplayStatus::OutputError);
  std::ofstream events_file;
  const bool events_to_stdout = args.events && *args.events == "-";
  if (events_to_stdout) {
    args.options.events_out = &std::cout;
  } else if (args.events) {
    if (!open_output(events_file, *args.events)) return output_error;
    args.options.events_out = &events_file;
  }
  std::ofstream journal_file;
  if (args.journal) {
    if (!open_output(journal_file, *args.journal)) return output_error;
    args.options.journal_out = &journal_file;
  }
  if (args.options.snapshot_dir && !std::filesystem::is_directory(*args.options.snapshot_dir)) {
    std::cerr << "lob_replay: not a directory: " << args.options.snapshot_dir->string() << '\n';
    return static_cast<int>(ReplayStatus::UsageError);
  }

  lob::ReplaySummary summary = lob::replay(commands, args.options);
  finish_output(events_file, args.events.value_or(""), summary);
  finish_output(journal_file, args.journal.value_or(""), summary);

  std::ostream& out = events_to_stdout ? std::cerr : std::cout;
  out << "engine         " << args.options.engine << '\n';
  lob::cli::print_counts(out, summary);
  if (args.options.snapshot_dir) out << "snapshots      " << summary.snapshots_written << '\n';
  lob::cli::print_result(out, summary, args.expect);
  return static_cast<int>(summary.status);
}

}  // namespace

int main(int argc, char** argv) {
  return lob::cli::guarded("lob_replay", [&] {
    return run(std::span<char* const>(argv, static_cast<std::size_t>(argc)));
  });
}
