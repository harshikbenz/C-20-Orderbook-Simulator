// lob_diff: run the reference engine and one or more candidate engines in lockstep (gate LOB-A3),
// comparing every command's result, its events, and the full snapshot after it. On the first
// difference, shrink the commands to a minimal list that still differs and print it (optionally
// as a journal).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iostream>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "cli.hpp"
#include "lob/codec.hpp"
#include "lob/differential.hpp"
#include "lob/journal.hpp"
#include "lob/ladder_book.hpp"
#include "lob/pooled_book.hpp"
#include "lob/reference_book.hpp"
#include "lob/replay.hpp"
#include "lob/stream_generator.hpp"

namespace {

using lob::ReplayStatus;

constexpr std::string_view kUsage =
    "usage: lob_diff [--engine NAME] [--seeds N] [--first-seed S] [--commands N]\n"
    "                [--workload tight|roomy|deep|all] [--journal JOURNAL.csv]\n"
    "                [--repro OUT.csv] [--no-invariants] [--no-shrink]\n"
    "\n"
    "Runs the reference engine and the candidates on the same commands. After every command each\n"
    "candidate must agree with the reference on the result, every event, and the full snapshot,\n"
    "and every engine must pass its self-check.\n"
    "  --engine NAME           pooled, ladder, reference, or all: pooled and ladder (default)\n"
    "  --seeds N               generated streams to run (default: 100)\n"
    "  --first-seed S          seed of the first stream (default: 1)\n"
    "  --commands N            commands per stream (default: 10000)\n"
    "  --workload NAME         one workload, or all (default): seed s uses workload (s-1) mod 3\n"
    "  --journal FILE          compare on the commands of FILE (a journal from seq 1) instead\n"
    "  --repro FILE            on a difference, write the shrunk commands to FILE as a journal\n"
    "  --no-invariants         skip the engines' self-checks (faster)\n"
    "  --no-shrink             report the first difference without shrinking\n"
    "\n"
    "Exit codes: 0 identical, 1 the engines differ, 2 usage error, 3 input error,\n"
    "4 output error, 6 internal error.\n";

struct Arguments {
  std::string engine{"all"};
  std::uint64_t seeds = 100;
  std::uint64_t first_seed = 1;
  std::uint64_t commands = 10'000;
  std::optional<std::string> workload;  // nullopt = all
  std::optional<std::string> journal;
  std::optional<std::string> repro;
  bool invariants = true;
  bool shrink = true;
};

// The numeric option `arg` names, if it is one.
std::uint64_t* number_option(std::string_view arg, Arguments& args) {
  if (arg == "--seeds") return &args.seeds;
  if (arg == "--first-seed") return &args.first_seed;
  if (arg == "--commands") return &args.commands;
  return nullptr;
}

// An option that takes a value.
std::optional<std::string> set_option(std::string_view arg, std::string_view value,
                                      Arguments& args) {
  if (std::uint64_t* number = number_option(arg, args)) {
    const auto n = lob::cli::parse_positive<std::uint64_t>(value);
    if (!n) return std::string(arg) + " needs a positive integer";
    *number = *n;
  } else if (arg == "--engine") {
    args.engine = value;
  } else if (arg == "--workload") {
    if (value != "all") args.workload = value;
  } else if (arg == "--journal") {
    args.journal = value;
  } else if (arg == "--repro") {
    args.repro = value;
  } else {
    return "unknown option " + std::string(arg);
  }
  return std::nullopt;
}

std::optional<std::string> parse(std::span<char* const> argv, Arguments& args) {
  for (std::size_t i = 1; i < argv.size(); ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--no-invariants") {
      args.invariants = false;
    } else if (arg == "--no-shrink") {
      args.shrink = false;
    } else if (i + 1 >= argv.size()) {
      return "option " + std::string(arg) +
             (arg.starts_with("--") ? " needs a value" : " is not an option");
    } else if (auto problem = set_option(arg, argv[++i], args)) {
      return problem;
    }
  }
  if (args.engine != "pooled" && args.engine != "ladder" && args.engine != "reference" &&
      args.engine != "all") {
    return "unknown engine '" + args.engine + "' (available: reference, pooled, ladder, all)";
  }
  if (args.workload) {
    bool known = false;
    for (const lob::Workload& w : lob::standard_workloads())
      known = known || w.name == *args.workload;
    if (!known) return "unknown workload '" + *args.workload + "' (tight, roomy, deep or all)";
  }
  return std::nullopt;
}

const lob::Workload& workload_for(const Arguments& args, std::uint64_t seed) {
  const auto all = lob::standard_workloads();
  if (args.workload) {
    for (const lob::Workload& w : all) {
      if (w.name == *args.workload) return w;
    }
  }
  return all[(seed - 1) % all.size()];
}

// The candidates' names, for the report header.
template <lob::OrderBook... Candidates>
std::string candidates() {
  std::string names;
  ((names += (names.empty() ? "" : ", ") + std::string(lob::engine_name<Candidates>())), ...);
  return names;
}

void add(lob::DiffStats& total, const lob::DiffStats& run) {
  total.commands += run.commands;
  total.events += run.events;
  total.rejects += run.rejects;
  total.trades += run.trades;
  total.peak_orders = std::max(total.peak_orders, run.peak_orders);
}

void print_stats(const lob::DiffStats& s) {
  std::cout << "commands       " << s.commands << '\n'
            << "events         " << s.events << '\n'
            << "rejects        " << s.rejects << '\n'
            << "trades         " << s.trades << '\n'
            << "peak_orders    " << s.peak_orders << '\n';
}

// Shrinks, prints and (with --repro) writes a divergence. Returns the exit code.
template <lob::OrderBook... Candidates>
int report(const Arguments& args, const lob::EngineConfig& config,
           const std::vector<lob::Envelope>& run, const lob::Divergence& divergence,
           const lob::DiffOptions& options, const std::string& where) {
  std::cout << "result         DIFFERENT: " << where << " after command seq " << divergence.seq
            << ":\n  " << divergence.what << '\n';
  std::vector<lob::Envelope> commands = run;
  std::string engine = divergence.engine.empty() ? args.engine : divergence.engine;
  if (args.shrink) {
    std::uint64_t tests = 0;
    commands = lob::shrink_commands<Candidates...>(config, std::move(commands), options, &tests);
    const lob::DiffResult again = lob::diff_commands<Candidates...>(config, commands, options);
    std::cout << "shrunk         " << run.size() << " -> " << commands.size() << " commands ("
              << tests << " test runs)";
    if (again.divergence) {
      std::cout << "; they still differ after seq " << again.divergence->seq << ":\n  "
                << again.divergence->what << '\n';
      if (!again.divergence->engine.empty()) engine = again.divergence->engine;
    } else {
      std::cout << ", which no longer differ (a nondeterministic candidate?)\n";
    }
  }
  std::cout << "  " << lob::kCommandColumns << '\n';
  for (const lob::Envelope& e : commands) std::cout << "  " << lob::describe_command_row(e) << '\n';
  // Generated streams include enum values outside the enumerators, which only the in-memory API
  // can carry (the rows above show them as ?<value>). A repro with one cannot be written.
  const auto unwritable =
      std::ranges::find_if(commands, [](const lob::Envelope& e) { return !lob::has_text_form(e); });
  if (args.repro && unwritable != commands.end()) {
    std::cout << "repro          not written: command seq " << unwritable->seq
              << " has an enum value no file can hold\n";
  } else if (args.repro) {
    std::ofstream out(*args.repro, std::ios::binary | std::ios::trunc);
    if (out) {
      lob::JournalWriter writer(out, lob::JournalHeader{.config = config});
      for (const lob::Envelope& e : commands) (void)writer.append(e);
    }
    if (!out) {
      std::cerr << "lob_diff: cannot write " << *args.repro << '\n';
      return static_cast<int>(ReplayStatus::OutputError);
    }
    std::cout << "repro          " << *args.repro << " (replay: lob_recover " << *args.repro
              << " --engine " << engine << " --check-invariants)\n";
  }
  return static_cast<int>(ReplayStatus::Mismatch);
}

template <lob::OrderBook... Candidates>
int diff_journal(const Arguments& args, const std::string& path, const lob::DiffOptions& options) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    std::cerr << "lob_diff: cannot open " << path << '\n';
    return static_cast<int>(ReplayStatus::InputError);
  }
  std::vector<lob::Envelope> commands;
  lob::EngineConfig config;
  try {
    lob::JournalReader reader(in, lob::TornTail::Reject);
    config = reader.header().config;
    while (auto e = reader.next()) commands.push_back(*e);
  } catch (const lob::CodecError& error) {
    std::cerr << "lob_diff: journal: " << error.what() << '\n';
    return static_cast<int>(ReplayStatus::InputError);
  }
  if (!commands.empty() && commands.front().seq > 1) {
    std::cerr << "lob_diff: the journal starts at seq " << commands.front().seq
              << "; comparing needs every command from seq 1\n";
    return static_cast<int>(ReplayStatus::InputError);
  }
  std::cout << "engines        reference vs " << candidates<Candidates...>() << '\n'
            << "journal        " << path << '\n';
  lob::DiffResult r;
  try {
    r = lob::diff_commands<Candidates...>(config, commands, options);
  } catch (const std::invalid_argument& error) {
    // The journal's configuration is valid (the reader checked it), so this is an engine that
    // cannot hold it: the ladder and a price band wider than its limit.
    std::cerr << "lob_diff: an engine cannot run the journal's configuration: " << error.what()
              << '\n';
    return static_cast<int>(ReplayStatus::InputError);
  }
  print_stats(r.stats);
  if (r.divergence) {
    return report<Candidates...>(args, config, r.commands, *r.divergence, options, "the journal");
  }
  std::cout << "state_hash     " << lob::cli::hex(r.stats.state_hash) << '\n'
            << "result         identical: results, events and snapshots matched after every "
               "command\n";
  return 0;
}

template <lob::OrderBook... Candidates>
int diff_streams(const Arguments& args, const lob::DiffOptions& options) {
  std::cout << "engines        reference vs " << candidates<Candidates...>() << '\n'
            << "workloads      "
            << (args.workload ? *args.workload : "tight, roomy, deep (seed s uses (s-1) mod 3)")
            << '\n'
            << "seeds          " << args.first_seed << ".." << args.first_seed + args.seeds - 1
            << " x " << args.commands << " commands\n";
  lob::DiffStats total;
  for (std::uint64_t seed = args.first_seed; seed < args.first_seed + args.seeds; ++seed) {
    const lob::Workload& workload = workload_for(args, seed);
    const lob::DiffResult r =
        lob::diff_generated<Candidates...>(workload, seed, args.commands, options);
    add(total, r.stats);
    if (r.divergence) {
      print_stats(total);
      return report<Candidates...>(
          args, lob::stream_config(workload.shape, workload.capacity), r.commands, *r.divergence,
          options, "seed " + std::to_string(seed) + " (" + std::string(workload.name) + ")");
    }
  }
  print_stats(total);
  std::cout << "result         identical: results, events and snapshots matched after every "
               "command\n";
  return 0;
}

int run(std::span<char* const> argv) {
  Arguments args;
  if (const auto problem = parse(argv, args)) {
    std::cerr << "lob_diff: " << *problem << "\n\n" << kUsage;
    return static_cast<int>(ReplayStatus::UsageError);
  }
  lob::DiffOptions options;
  options.check_invariants = args.invariants;
  const auto go = [&]<lob::OrderBook... Candidates>(std::type_identity<Candidates>... /*engines*/) {
    return args.journal ? diff_journal<Candidates...>(args, *args.journal, options)
                        : diff_streams<Candidates...>(args, options);
  };
  if (args.engine == "pooled") return go(std::type_identity<lob::PooledBook>{});
  if (args.engine == "ladder") return go(std::type_identity<lob::LadderBook>{});
  if (args.engine == "reference") return go(std::type_identity<lob::ReferenceBook>{});
  return go(std::type_identity<lob::PooledBook>{}, std::type_identity<lob::LadderBook>{});
}

}  // namespace

int main(int argc, char** argv) {
  return lob::cli::guarded("lob_diff", [&] {
    return run(std::span<char* const>(argv, static_cast<std::size_t>(argc)));
  });
}
