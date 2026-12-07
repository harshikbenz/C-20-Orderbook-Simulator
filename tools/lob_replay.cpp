// lob_replay: replay a command file through an engine, print counts and canonical hashes, and
// optionally write the events or compare them with an expected events file.
//
//   lob_replay COMMANDS.csv [--expect EVENTS.csv] [--events OUT.csv | --events -]
//              [--engine NAME] [--max-orders N] [--max-levels N] [--max-participants N]
//
// Exit codes: 0 ok, 1 events differ from --expect, 2 usage error, 3 input error, 4 output error,
// 5 internal error.

#include <charconv>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "lob/replay.hpp"

namespace {

using lob::ReplayStatus;

constexpr std::string_view kUsage =
    "usage: lob_replay COMMANDS.csv [--expect EVENTS.csv] [--events OUT.csv | --events -]\n"
    "                  [--engine NAME] [--max-orders N] [--max-levels N] [--max-participants N]\n"
    "\n"
    "Replays COMMANDS.csv and prints counts and canonical hashes.\n"
    "  --expect FILE           compare every event with FILE; exit 1 at the first difference\n"
    "  --events FILE           write the events to FILE ('-' for stdout; the summary then goes\n"
    "                          to stderr)\n"
    "  --engine NAME           engine to run (default: reference)\n"
    "  --max-orders N          capacity limits (defaults: 100000 orders, 10000 levels,\n"
    "  --max-levels N          1024 participants)\n"
    "  --max-participants N\n"
    "\n"
    "Exit codes: 0 ok, 1 mismatch, 2 usage error, 3 input error, 4 output error,\n"
    "5 internal error.\n";

constexpr int kInternalError = 5;

struct Arguments {
  std::string commands;
  std::optional<std::string> expect;
  std::optional<std::string> events;
  lob::ReplayOptions options;
};

std::optional<std::uint32_t> parse_count(std::string_view text) {
  std::uint32_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || value == 0) return std::nullopt;
  return value;
}

// The capacity limit a --max-* option sets, or nullptr for any other option.
std::uint32_t* capacity_field(lob::Capacity& capacity, std::string_view option) {
  if (option == "--max-orders") return &capacity.max_live_orders;
  if (option == "--max-levels") return &capacity.max_price_levels;
  if (option == "--max-participants") return &capacity.max_participants;
  return nullptr;
}

// Returns an error message, or nullopt when the arguments are valid.
std::optional<std::string> parse(std::span<char* const> argv, Arguments& args) {
  for (std::size_t i = 1; i < argv.size(); ++i) {
    const std::string_view arg = argv[i];
    if (!arg.starts_with("--")) {
      if (!args.commands.empty()) return "more than one commands file given";
      args.commands = arg;
      continue;
    }
    if (i + 1 >= argv.size()) return "option " + std::string(arg) + " needs a value";
    const std::string_view value = argv[++i];
    if (arg == "--expect") {
      args.expect = value;
    } else if (arg == "--events") {
      args.events = value;
    } else if (arg == "--engine") {
      args.options.engine = value;
    } else if (std::uint32_t* field = capacity_field(args.options.capacity, arg)) {
      const auto count = parse_count(value);
      if (!count) {
        return std::string(arg) + " needs a positive integer, got '" + std::string(value) + "'";
      }
      *field = *count;
    } else {
      return "unknown option " + std::string(arg);
    }
  }
  if (args.commands.empty()) return std::string("no commands file given");
  return std::nullopt;
}

std::string hex(std::uint64_t value) {
  std::ostringstream text;
  text << "0x" << std::hex << std::setw(16) << std::setfill('0') << value;
  return text.str();
}

void print_summary(std::ostream& out, const lob::ReplaySummary& s, const Arguments& args) {
  out << "engine         " << args.options.engine << '\n'
      << "commands       " << s.commands << '\n'
      << "events         " << s.events << '\n'
      << "rejects        " << s.rejects << '\n'
      << "trades         " << s.trades << '\n'
      << "commands_hash  " << hex(s.commands_hash) << '\n'
      << "events_hash    " << hex(s.events_hash) << '\n'
      << "state_hash     " << hex(s.state_hash) << '\n';
  if (s.status == ReplayStatus::Ok) {
    out << "result         ok";
    if (args.expect) out << ": every event matches " << *args.expect;
    out << '\n';
  } else {
    out << "result         " << (s.status == ReplayStatus::Mismatch ? "MISMATCH" : "ERROR") << ": "
        << s.message << '\n';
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
  std::ofstream events_file;
  const bool events_to_stdout = args.events && *args.events == "-";
  if (events_to_stdout) {
    args.options.events_out = &std::cout;
  } else if (args.events) {
    events_file.open(*args.events, std::ios::binary | std::ios::trunc);
    if (!events_file) {
      std::cerr << "lob_replay: cannot create " << *args.events << '\n';
      return static_cast<int>(ReplayStatus::OutputError);
    }
    args.options.events_out = &events_file;
  }

  lob::ReplaySummary summary = lob::replay(commands, args.options);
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
  try {
    return run(std::span<char* const>(argv, static_cast<std::size_t>(argc)));
  } catch (const std::exception& error) {
    std::cerr << "lob_replay: internal error: " << error.what() << '\n';
  } catch (...) {
    std::cerr << "lob_replay: internal error\n";
  }
  return kInternalError;
}
