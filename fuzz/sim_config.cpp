// Fuzz target: the simulator's configuration reader (lob::sim::parse_config).
//
// Properties: parsing never crashes, hangs or allocates without bound (ConfigError is the only
// allowed failure), and every configuration it accepts round-trips through the canonical writer:
// parse(to_json(c)) == c, and to_json is a fixed point.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "common.hpp"
#include "lob/sim/config_json.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  using lob::fuzz::require;
  if (size > lob::fuzz::kMaxInput) return 0;
  const std::string_view text(reinterpret_cast<const char*>(data), size);
  lob::sim::SimConfig config;
  try {
    config = lob::sim::parse_config(text);
  } catch (const lob::sim::ConfigError&) {
    return 0;
  }
  const std::string canonical = lob::sim::to_json(config);
  lob::sim::SimConfig again;
  try {
    again = lob::sim::parse_config(canonical);
  } catch (const lob::sim::ConfigError&) {
    lob::fuzz::bug("the canonical form of an accepted configuration is refused");
  }
  require(again == config, "parse(to_json(c)) != c");
  require(lob::sim::to_json(again) == canonical, "to_json is not a fixed point");
  return 0;
}
