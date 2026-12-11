// lob_simulate: run the trading simulator from a JSON configuration and report what happened:
// delayed observation, inventory-aware quoting, cancel/fill races, risk rejections, and a P&L
// reconciled against the exchange's ground truth. With --out it also writes the run's artifacts.

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include "cli.hpp"
#include "lob/codec.hpp"
#include "lob/enum_tokens.hpp"
#include "lob/journal.hpp"
#include "lob/sim/config_json.hpp"
#include "lob/sim/simulator.hpp"
#include "lob/snapshot_io.hpp"

#ifndef LOB_SOURCE_REVISION
#define LOB_SOURCE_REVISION "unknown"
#endif

namespace {

using lob::ReplayStatus;
using lob::cli::hex;
namespace sim = lob::sim;

constexpr std::string_view kUsage =
    "usage: lob_simulate --config CONFIG.json [--engine NAME] [--seed N] [--duration-ms N]\n"
    "                    [--out DIR]\n"
    "\n"
    "Runs the simulator (docs/semantics.md section 11) and prints a summary.\n"
    "  --config FILE      the configuration (configs/smoke.json, configs/demo.json)\n"
    "  --engine NAME      reference, pooled or ladder (default pooled); every engine gives the\n"
    "                     same run\n"
    "  --seed N           override the configuration's seed\n"
    "  --duration-ms N    override the trading duration\n"
    "  --out DIR          write the artifacts to DIR:\n"
    "                       config.json   the configuration as run, canonical (config_hash)\n"
    "                       journal.csv   every command; lob_recover rebuilds the run from it\n"
    "                       events.csv    the canonical event file\n"
    "                       snapshot.csv  the final book\n"
    "                       ledger.csv    every participant's ledger (exchange ground truth)\n"
    "                       summary.txt   this summary\n"
    "\n"
    "Exit status: 0 ok, 2 usage error, 3 bad configuration, 4 output error,\n"
    "5 a simulation check failed (gate A9, risk, reconciliation), 6 internal error.\n";

struct Arguments {
  std::string config;  // required
  std::string engine{"pooled"};
  std::optional<std::uint64_t> seed;
  std::optional<std::int64_t> duration_ms;
  std::optional<std::filesystem::path> out;
};

std::optional<std::string> parse(std::span<char* const> argv, Arguments& args) {
  for (std::size_t i = 1; i < argv.size(); ++i) {
    const std::string_view arg = argv[i];
    if (i + 1 >= argv.size()) {
      return "option " + std::string(arg) +
             (arg.starts_with("--") ? " needs a value" : " is not an option");
    }
    const std::string_view value = argv[++i];
    if (arg == "--config") {
      args.config = std::string(value);
    } else if (arg == "--engine") {
      args.engine = std::string(value);
    } else if (arg == "--seed") {
      std::uint64_t seed = 0;
      const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), seed);
      if (error != std::errc{} || end != value.data() + value.size()) {
        return "--seed needs a non-negative integer";
      }
      args.seed = seed;
    } else if (arg == "--duration-ms") {
      const auto ms = lob::cli::parse_positive<std::int64_t>(value);
      if (!ms) return "--duration-ms needs a positive integer";
      args.duration_ms = ms;
    } else if (arg == "--out") {
      args.out = std::filesystem::path(value);
    } else {
      return "unknown option " + std::string(arg);
    }
  }
  if (args.config.empty()) return "--config is required";
  if (args.engine != "reference" && args.engine != "pooled" && args.engine != "ladder") {
    return "unknown engine '" + args.engine + "' (available: reference, pooled, ladder)";
  }
  return std::nullopt;
}

// ---- formatting --------------------------------------------------------------------------------

std::string seconds(lob::TimeNs ns) {
  std::ostringstream text;
  text << ns / 1'000'000'000 << '.' << std::setw(9) << std::setfill('0') << ns % 1'000'000'000
       << " s";
  return text.str();
}

std::string micros(lob::TimeNs ns) {
  std::string text = std::to_string(ns / 1'000);
  if (ns % 1'000 != 0) text += "." + std::to_string((ns % 1'000) + 1'000).substr(1);
  return text + " us";
}

std::string half(std::int64_t x2) { return sim::Money{x2}.to_string(); }

std::string milliticks(std::int64_t value) {
  std::ostringstream text;
  text << value / 1'000 << '.' << std::setw(3) << std::setfill('0') << value % 1'000;
  return text.str();
}

void row(std::ostream& out, std::string_view label, const std::string& value) {
  out << std::left << std::setw(18) << label << value << '\n';
}

std::string reject_counts(const sim::SimResult& r) {
  std::string text;
  for (std::size_t code = 1; code < r.rejects.size(); ++code) {
    if (r.rejects[code] == 0) continue;
    const auto token = lob::to_token(static_cast<lob::RejectCode>(code));
    if (!text.empty()) text += ", ";
    text += std::to_string(r.rejects[code]) + " " + std::string(token.value_or("?"));
  }
  return text.empty() ? "none" : text;
}

std::string risk_counts(const sim::MarketMakerResult& m) {
  std::string text;
  for (std::size_t code = 1; code < m.risk_rejects.size(); ++code) {
    if (m.risk_rejects[code] == 0) continue;
    if (!text.empty()) text += ", ";
    text += std::to_string(m.risk_rejects[code]) + " " +
            std::string(sim::to_string(static_cast<sim::RiskReject>(code)));
  }
  return text.empty() ? "none" : text;
}

void summarize(std::ostream& out, const Arguments& args, const sim::SimConfig& c,
               const sim::SimResult& r) {
  const sim::MarketMakerResult& m = r.market_maker;
  row(out, "lob_simulate", args.config);
  row(out, "config_hash", hex(sim::config_hash(c)));
  row(out, "source_revision", std::string(LOB_SOURCE_REVISION) + " (at configure time)");
  row(out, "engine", r.engine);
  row(out, "seed", std::to_string(c.seed));

  out << "\n[run]\n";
  row(out, "virtual_time",
      seconds(r.end_time) + " (trading " + seconds(c.duration_ns) + ", then up to " +
          seconds(c.drain_ns) + " to drain)");
  row(out, "drained", r.drained ? "yes" : "NO: " + std::to_string(r.undrained) + " left");
  row(out, "commands", std::to_string(r.commands));
  row(out, "events", std::to_string(r.events));
  row(out, "feed_messages", std::to_string(r.feed_messages));
  row(out, "deliveries", std::to_string(r.deliveries));
  row(out, "exchange_rejects", reject_counts(r));
  row(out, "fair_value", "final " + std::to_string(r.final_fair) + " (hidden from the strategy)");

  const sim::Latency& l = c.market_maker.latency;
  out << "\n[delayed observation: market maker]\n";
  row(out, "latency",
      "orders " + micros(l.order_ns) + ", market data " + micros(l.market_data_ns) + ", reports " +
          micros(l.report_ns) + ", jitter up to " + micros(l.jitter_ns));
  row(out, "stale_view_fills",
      std::to_string(m.stale_view_fills) + " of " + std::to_string(m.fills) +
          " fills hit while its book showed an older mid");
  row(out, "max_view_lag", std::to_string(m.max_view_lag) + " commands it had not yet seen");

  const sim::MarketMakerConfig& q = c.market_maker;
  out << "\n[inventory-aware quoting]\n";
  row(out, "rule",
      "floor/ceil(mid -/+ " + std::to_string(q.half_spread_ticks) + " - " +
          milliticks(q.skew_milliticks_per_lot) + " x inventory), " + std::to_string(q.quote_qty) +
          " lots, inventory cap " + std::to_string(q.inventory_cap));
  if (m.quoter) {
    row(out, "updates",
        std::to_string(m.quoter->updates) + " (skewed by inventory " +
            std::to_string(m.quoter->skewed) + ", shrunk by the cap " +
            std::to_string(m.quoter->capped) + "; " + std::to_string(m.quoter->throttled) +
            " deferred by the " + micros(q.throttle_ns) + " throttle)");
  }
  row(out, "commands",
      std::to_string(m.commands) + " (new " + std::to_string(m.new_orders) + ", replace " +
          std::to_string(m.replaces) + ", cancel " + std::to_string(m.cancels) + ")");
  row(out, "max_position", std::to_string(m.max_abs_position) + " lots (ground truth)");

  out << "\n[cancel/fill races]\n";
  row(out, "races",
      std::to_string(m.cancel_fill_races) +
          " fills hit an order whose cancel or replace was in flight");
  row(out, "too_late",
      std::to_string(m.too_late_rejects) +
          " cancels or replaces arrived after their order had filled");

  const sim::RiskLimits& k = c.risk;
  out << "\n[risk gateway]\n";
  row(out, "limits",
      "order " + std::to_string(k.max_order_qty) + ", open orders " +
          std::to_string(k.max_open_orders) + ", collar " + std::to_string(k.collar_ticks) +
          " ticks, position " + std::to_string(k.max_position) + " (with every open order)");
  row(out, "rejections", risk_counts(m));
  if (m.stopped) {
    row(out, "emergency_stop",
        "at " + seconds(m.stop_time) + ": true position " + std::to_string(m.position_at_stop) +
            "; " + std::to_string(m.fills_after_stop) +
            " fills landed after the stop (its cancels were still in flight); max |position| "
            "afterwards " +
            std::to_string(m.max_abs_position_after_stop));
  } else {
    row(out, "emergency_stop", "not configured");
  }

  out << "\n[market maker P&L] (its delivered fills; currency subunits)\n";
  row(out, "fills",
      std::to_string(m.fills) + " (maker " + std::to_string(m.maker_fills) + ", taker " +
          std::to_string(m.taker_fills) + "), " + std::to_string(m.volume) + " lots");
  row(out, "position", std::to_string(m.position) + " lots");
  row(out, "cash", std::to_string(m.cash) + " (after fees)");
  row(out, "realized_fifo", std::to_string(m.realized) + " (before fees)");
  row(out, "fees", std::to_string(m.fees));
  if (m.equity && m.mark_mid_x2) {
    row(out, "equity",
        m.equity->to_string() + " = cash + position x mid " + half(*m.mark_mid_x2) +
            (m.mark_stale ? " (MARK, STALE: last mid with both sides)"
                          : " (MARK, last observed mid; not realized)"));
  } else {
    row(out, "equity", "no mid was ever observed");
  }
  if (c.terminal == sim::Terminal::Flatten) {
    row(out, "terminal",
        "flatten: " + std::to_string(m.flatten_orders) + " market IOC orders, residual " +
            std::to_string(m.residual) + " lots" + (m.flattened ? "" : " (did not finish)"));
  } else {
    row(out, "terminal",
        "mark_to_market: " + std::to_string(m.residual) + " lots kept, valued at the mark above");
  }
  row(out, "max_drawdown", m.max_drawdown.to_string());
  row(out, "spread_capture", m.spread_capture.to_string() + " (fills against the true mid)");
  constexpr std::array<std::string_view, 3> kHorizon{"markout_1ms", "markout_10ms",
                                                     "markout_100ms"};
  for (std::size_t i = 0; i < sim::kMarkoutHorizons.size(); ++i) {
    row(out, kHorizon[i],
        "vs mid " + m.markout_mid[i].to_string() + ", vs fair value " +
            m.markout_fair[i].to_string() + " (" + std::to_string(m.markout_fills[i]) + " fills)");
  }

  out << "\n[reconciliation]\n";
  if (r.drained) {
    row(out, "ledgers",
        "delivered fills = exchange ground truth for all " + std::to_string(r.participants.size()) +
            " participants (position, cash, fees, volume)");
    row(out, "reservations", "the gateway's reservations = the market maker's resting orders");
  } else {
    row(out, "ledgers", "NOT CHECKED: the run did not drain");
  }
  row(out, "gate_A9",
      c.check_feed ? "the feed-built book matched the engine after all " +
                         std::to_string(r.commands) + " commands"
                   : "off");
  row(out, "risk_check",
      c.check_invariants ? "worst-case exposure within the reservations after every "
                           "command and callback"
                         : "off");

  out << "\n[participants] (exchange ground truth)\n";
  out << std::right << std::setw(4) << "id" << "  " << std::left << std::setw(13) << "role"
      << std::right << std::setw(9) << "commands" << std::setw(8) << "rejects" << std::setw(8)
      << "fills" << std::setw(9) << "volume" << std::setw(9) << "position" << std::setw(12)
      << "cash" << '\n';
  for (const sim::ParticipantResult& p : r.participants) {
    out << std::right << std::setw(4) << p.id << "  " << std::left << std::setw(13) << p.role
        << std::right << std::setw(9) << p.commands << std::setw(8) << p.rejects << std::setw(8)
        << p.fills << std::setw(9) << p.volume << std::setw(9) << p.position << std::setw(12)
        << p.cash << '\n';
  }

  out << "\n[hashes]\n";
  row(out, "command_hash", hex(r.command_hash));
  row(out, "event_hash", hex(r.event_hash));
  row(out, "state_hash", hex(r.state_hash));
  row(out, "feed_hash", hex(r.feed_hash));
  row(out, "ledger_hash", hex(r.ledger_hash));
  row(out, "sim_hash", hex(r.sim_hash));
}

// ---- artifacts ---------------------------------------------------------------------------------

std::optional<std::string> write_artifacts(const std::filesystem::path& dir,
                                           const sim::SimConfig& c, const sim::SimResult& r,
                                           const std::string& summary) {
  std::error_code error;
  std::filesystem::create_directories(dir, error);
  if (error) return "cannot create " + dir.string() + ": " + error.message();
  const auto write = [&dir](const char* name, auto&& body) -> std::optional<std::string> {
    std::ofstream file(dir / name, std::ios::binary);
    if (!file) return "cannot open " + (dir / name).string();
    body(file);
    file.flush();
    if (!file) return "cannot write " + (dir / name).string();
    return std::nullopt;
  };
  if (auto problem = write("config.json", [&](std::ostream& f) { f << sim::to_json(c); })) {
    return problem;
  }
  if (auto problem = write("journal.csv", [&](std::ostream& f) {
        lob::JournalWriter journal(
            f, lob::JournalHeader{
                   .config = c.engine, .seed = c.seed, .generator_hash = sim::config_hash(c)});
        for (const lob::Envelope& envelope : r.journal) {
          if (!journal.append(envelope)) return;
        }
      })) {
    return problem;
  }
  if (auto problem = write("events.csv", [&](std::ostream& f) {
        lob::write_event_header(f);
        for (const lob::Event& event : r.event_log) lob::write_event(f, event);
      })) {
    return problem;
  }
  if (auto problem = lob::save_snapshot(dir / "snapshot.csv", c.engine, r.final_snapshot)) {
    return problem;
  }
  if (auto problem = write("ledger.csv", [&](std::ostream& f) {
        f << "participant,role,commands,rejects,fills,volume,position,cash,fees\n";
        for (const sim::ParticipantResult& p : r.participants) {
          f << p.id << ',' << p.role << ',' << p.commands << ',' << p.rejects << ',' << p.fills
            << ',' << p.volume << ',' << p.position << ',' << p.cash << ',' << p.fees << '\n';
        }
      })) {
    return problem;
  }
  return write("summary.txt", [&](std::ostream& f) { f << summary; });
}

std::optional<std::string> read_file(const std::string& path, std::string& text) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return "cannot open " + path;
  // Read one byte past the parser's limit, so an oversized file is reported, not truncated.
  constexpr std::size_t kLimit = (std::size_t{1} << 20U) + 1;
  text.assign(kLimit, '\0');
  file.read(text.data(), static_cast<std::streamsize>(kLimit));
  text.resize(static_cast<std::size_t>(file.gcount()));
  if (file.bad()) return "cannot read " + path;
  return std::nullopt;
}

int run(std::span<char* const> argv) {
  Arguments args;
  if (auto problem = parse(argv, args)) {
    std::cerr << "lob_simulate: " << *problem << "\n\n" << kUsage;
    return static_cast<int>(ReplayStatus::UsageError);
  }
  std::string text;
  if (auto problem = read_file(args.config, text)) {
    std::cerr << "lob_simulate: " << *problem << '\n';
    return static_cast<int>(ReplayStatus::InputError);
  }
  sim::SimConfig config;
  try {
    config = sim::parse_config(text);
  } catch (const sim::ConfigError& error) {
    std::cerr << "lob_simulate: " << args.config << ": " << error.what() << '\n';
    return static_cast<int>(ReplayStatus::InputError);
  }
  if (args.seed) config.seed = *args.seed;
  if (args.duration_ms) config.duration_ns = *args.duration_ms * 1'000'000;
  if (auto problem = sim::validate(config)) {
    std::cerr << "lob_simulate: " << *problem << '\n';
    return static_cast<int>(ReplayStatus::InputError);
  }

  sim::SimResult result;
  try {
    result = sim::simulate(args.engine, config);
  } catch (const sim::SimulationError& error) {
    std::cerr << "lob_simulate: SIMULATION CHECK FAILED: " << error.what() << '\n';
    return static_cast<int>(ReplayStatus::InvariantViolation);
  }
  std::ostringstream summary;
  summarize(summary, args, config, result);
  std::cout << summary.str();
  if (args.out) {
    if (auto problem = write_artifacts(*args.out, config, result, summary.str())) {
      std::cerr << "lob_simulate: " << *problem << '\n';
      return static_cast<int>(ReplayStatus::OutputError);
    }
    std::cout << "\nartifacts written to " << args.out->string() << '\n';
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  return lob::cli::guarded("lob_simulate", [&] {
    return run(std::span<char* const>(argv, static_cast<std::size_t>(argc)));
  });
}
