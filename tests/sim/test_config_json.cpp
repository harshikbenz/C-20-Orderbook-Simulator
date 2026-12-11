// The simulator's configuration files: the strict JSON subset, the canonical writer, and the
// shipped configs, whose runs are pinned (gate A10: the same hashes on every platform, compiler,
// build type and engine).

#include <gtest/gtest.h>

#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#include "lob/sim/config_json.hpp"
#include "lob/sim/simulator.hpp"

namespace lob::sim {
namespace {

std::string error_of(std::string_view json) {
  try {
    (void)parse_config(json);
  } catch (const ConfigError& error) {
    return error.what();
  }
  return "(accepted)";
}

TEST(ConfigJson, EveryKeyIsOptional) {
  EXPECT_EQ(parse_config("{}"), SimConfig{});
  const SimConfig c = parse_config(R"({"seed": 9, "market_maker": {"quote_qty": 5},
                                       "terminal": "flatten", "checks": {"feed": false}})");
  SimConfig expected;
  expected.seed = 9;
  expected.market_maker.quote_qty = 5;
  expected.terminal = Terminal::Flatten;
  expected.check_feed = false;
  EXPECT_EQ(c, expected);
}

TEST(ConfigJson, TheCanonicalFormRoundTrips) {
  SimConfig c;
  c.seed = 123;
  c.engine.instrument.symbol = "XY_Z.1-a";
  c.background.latency.jitter_ns = 7;
  c.informed.participants = 3;
  c.fee_per_lot = 2;
  c.emergency_stop_ns = 5;
  c.terminal = Terminal::Flatten;
  c.check_invariants = false;
  const std::string json = to_json(c);
  EXPECT_EQ(parse_config(json), c);
  EXPECT_EQ(to_json(parse_config(json)), json);
  EXPECT_EQ(config_hash(c), config_hash(parse_config(json)));
  SimConfig other = c;
  other.market_maker.throttle_ns += 1;
  EXPECT_NE(config_hash(other), config_hash(c));
}

TEST(ConfigJson, RefusesWhatItDoesNotUnderstand) {
  const auto expect = [](std::string_view json, std::string_view message) {
    const std::string error = error_of(json);
    EXPECT_NE(error.find(message), std::string::npos) << json << "\n  gave: " << error;
  };
  expect(R"({"seed": 1.5})", "line 1, column 10: only integers are allowed");
  expect(R"({"seed": 1e3})", "only integers are allowed");
  expect(R"({"seed": null})", "null is not allowed");
  expect(R"({"seed": [1]})", "arrays are not allowed");
  expect(R"({"seed": 01})", "leading zeros");
  expect(R"({"seed": 9223372036854775808})", "integer out of range");
  expect(R"({"seed": -1})", "seed is out of range");
  expect(R"({"seed": "1"})", "seed must be an integer");
  expect(R"({"background": {"participants": 4294967296}})",
         "background.participants is out of range");
  expect("{\n  \"market_maker\": {\n    \"quote_size\": 5\n  }\n}",
         "line 3, column 5: unknown key \"market_maker.quote_size\"");
  expect(R"({"seed": 1, "seed": 2})", "line 1, column 13: duplicate key \"seed\"");
  expect(R"({"seed": 1,})", "trailing comma");
  expect(R"({"seed": 1} x)", "unexpected text after the configuration object");
  expect(R"([])", "expected the configuration object");
  expect("", "expected the configuration object");
  expect(R"({"seed": 1)", "expected ',' or '}'");
  expect(R"({"engine": {"symbol": "a\u0041"}})", "\\u escapes are not supported");
  expect("{\"engine\": {\"symbol\": \"caf\xc3\xa9\"}}", "only ASCII text is allowed");
  expect(R"({"engine": {"symbol": "unterminated})", "unterminated string");
  expect(R"({"terminal": "liquidate"})", "terminal must be \"mark_to_market\" or \"flatten\"");
  expect(R"({"checks": {"feed": yes}})", "expected a value");
  expect(R"({"checks": {"feed": truest}})", "expected true or false");
  expect(R"({"engine": 5})", "engine must be an object");
  expect(R"({"a":{"b":{"c":{"d":{"e":{"f":{"g":{"h":{}}}}}}}}})", "nest deeper than 8");
  expect(std::string(1U << 20U, ' ') + "{}", "larger than 1 MiB");
  // Well-formed but not simulable: validate() has the last word.
  expect(R"({"fair_value": {"initial": 5}})", "fair.initial must be in");
  expect(R"({"market_maker": {"latency": {"order_ns": 0}}})", "market_maker.latency.order_ns");
}

std::string read(const std::string& name) {
  std::ifstream file(std::string(LOB_CONFIGS_DIR) + "/" + name);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// Gate A10. These hashes are the same on macOS (Apple clang, libc++) and Linux (GCC, libstdc++),
// in debug, sanitizer and release builds, and with every engine. A change to the simulator that
// alters a run must update them knowingly.
constexpr std::uint64_t kSmokeSimHash = 0x869d8ee251c60368ULL;

TEST(ShippedConfigs, SmokeRunIsPinnedOnEveryEngine) {
  const SimConfig config = parse_config(read("smoke.json"));
  for (const std::string_view engine : {"reference", "pooled", "ladder"}) {
    const SimResult r = simulate(engine, config);
    EXPECT_EQ(r.sim_hash, kSmokeSimHash) << engine;
    EXPECT_TRUE(r.drained);
  }
}

TEST(ShippedConfigs, DemoParses) {
  const SimConfig config = parse_config(read("demo.json"));
  EXPECT_EQ(config.duration_ns, 1'000'000'000);
  EXPECT_EQ(config.terminal, Terminal::Flatten);
  EXPECT_GT(config.emergency_stop_ns, 0);
}

}  // namespace
}  // namespace lob::sim
