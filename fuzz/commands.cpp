// Fuzz target: the command file parser, then the engine on whatever parses.
//
// Properties: parsing never crashes, hangs or allocates without bound (CodecError is the only
// allowed failure); every parsed command is applied, and the book invariants hold after each;
// a rejected command never changes liquidity; parse -> format -> parse is the identity.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>

#include "common.hpp"
#include "lob/codec.hpp"
#include "lob/reference_book.hpp"

namespace {

using lob::fuzz::require;

// Small limits, so capacity rejects are reachable from short inputs.
constexpr lob::Capacity kCapacity{
    .max_live_orders = 16, .max_price_levels = 8, .max_participants = 8};
constexpr int kMaxCommands = 2000;

void run(const std::string& input) {
  std::istringstream in(input);
  std::optional<lob::CommandReader> reader;
  try {
    reader.emplace(in);
  } catch (const lob::CodecError&) {
    return;
  }
  lob::ReferenceBook book(lob::EngineConfig{reader->header().instrument, kCapacity});
  lob::CountingSink sink;
  for (int i = 0; i < kMaxCommands; ++i) {
    std::optional<lob::Envelope> envelope;
    try {
      envelope = reader->next();
    } catch (const lob::CodecError&) {
      return;
    }
    if (!envelope) return;
    const std::string row = lob::format_command_row(*envelope);
    require(lob::parse_command_row(row) == *envelope, "command row does not round-trip");

    const lob::Snapshot before = book.snapshot();
    const lob::ApplyResult result = book.apply(*envelope, sink);
    if (const auto problem = book.check_invariants()) lob::fuzz::bug(*problem);
    if (result.status != lob::ApplyStatus::Applied) {
      const lob::Snapshot after = book.snapshot();
      require(after.bids == before.bids && after.asks == before.asks,
              "a rejected command changed liquidity");
    }
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (size > lob::fuzz::kMaxInput) return 0;
  run(std::string(reinterpret_cast<const char*>(data), size));
  return 0;
}
