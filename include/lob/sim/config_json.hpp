#pragma once

// Simulator configuration files: a strict, bounded subset of JSON.
//
// Accepted: one top-level object; objects; integers (decimal, optional minus sign, no leading
// zeros, within int64); strings (printable ASCII with \" \\ \/ \n \t escapes); true and false.
// Refused, each with its line and column: floating-point numbers and exponents (every quantity is
// an integer, so a run is identical on every platform), null, arrays, \u escapes, non-ASCII
// bytes, unknown keys, duplicate keys, trailing commas, nesting deeper than 8 objects, strings
// longer than 256 bytes, and files over 1 MiB. Every key is optional: a missing key keeps the
// SimConfig default. The parsed configuration must then pass validate().
//
// to_json() writes the canonical form: every key, in a fixed order, so it documents the defaults,
// round-trips exactly, and its hash identifies the workload.

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

#include "lob/sim/config.hpp"

namespace lob::sim {

class ConfigError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Throws ConfigError with "line L, column C: ..." for malformed text, or the validate() message.
[[nodiscard]] SimConfig parse_config(std::string_view json);

[[nodiscard]] std::string to_json(const SimConfig& config);

// FNV-1a 64 of to_json(config): the workload's identity.
[[nodiscard]] std::uint64_t config_hash(const SimConfig& config);

}  // namespace lob::sim
