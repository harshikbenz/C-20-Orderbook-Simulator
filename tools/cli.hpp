#pragma once

// Helpers shared by the lob_* command-line tools.

#include <charconv>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

#include "lob/replay.hpp"

namespace lob::cli {

inline constexpr int kInternalError = 6;

// A positive decimal integer that fits T, or nullopt.
template <class T>
std::optional<T> parse_positive(std::string_view text) {
  T value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || value == 0) return std::nullopt;
  return value;
}

inline std::string hex(std::uint64_t value) {
  std::ostringstream text;
  text << "0x" << std::hex << std::setw(16) << std::setfill('0') << value;
  return text.str();
}

inline void print_counts(std::ostream& out, const ReplaySummary& s) {
  out << "commands       " << s.commands << '\n'
      << "events         " << s.events << '\n'
      << "rejects        " << s.rejects << '\n'
      << "trades         " << s.trades << '\n'
      << "last_seq       " << s.last_seq << '\n'
      << "commands_hash  " << hex(s.commands_hash) << '\n'
      << "events_hash    " << hex(s.events_hash) << '\n'
      << "state_hash     " << hex(s.state_hash) << '\n';
}

inline void print_result(std::ostream& out, const ReplaySummary& s,
                         const std::optional<std::string>& expect) {
  if (s.status == ReplayStatus::Ok) {
    out << "result         ok";
    if (expect) out << ": every event matches " << *expect;
    out << '\n';
    return;
  }
  std::string_view label = "ERROR";
  if (s.status == ReplayStatus::Mismatch) label = "MISMATCH";
  if (s.status == ReplayStatus::InvariantViolation) label = "INVARIANT VIOLATED";
  out << "result         " << label << ": " << s.message << '\n';
}

// Runs a tool's body; an exception that escapes it becomes kInternalError.
template <class Body>
int guarded(std::string_view tool, Body&& body) noexcept {
  try {
    return body();
  } catch (const std::exception& error) {
    std::cerr << tool << ": internal error: " << error.what() << '\n';
  } catch (...) {
    std::cerr << tool << ": internal error\n";
  }
  return kInternalError;
}

}  // namespace lob::cli
