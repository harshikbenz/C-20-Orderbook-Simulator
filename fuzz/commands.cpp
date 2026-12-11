// Fuzz target: the command file parser, then both engines on whatever parses.
//
// Properties: parsing never crashes, hangs or allocates without bound (CodecError is the only
// allowed failure); parse -> format -> parse is the identity; every parsed command is applied to
// the reference, pooled and ladder engines in lockstep, which return the same result and events
// and hold the same book after each (differential fuzzing), with every engine's invariants intact;
// a rejected command never changes liquidity. The ladder allocates a level per tick, so it joins
// only when the input's price band is at most kLadderTicks wide, to keep each run fast.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>

#include "common.hpp"
#include "lob/codec.hpp"
#include "lob/differential.hpp"
#include "lob/ladder_book.hpp"
#include "lob/pooled_book.hpp"
#include "lob/reference_book.hpp"

namespace {

using lob::fuzz::require;

// Small limits, so capacity rejects are reachable from short inputs.
constexpr lob::Capacity kCapacity{
    .max_live_orders = 16, .max_price_levels = 8, .max_participants = 8};
constexpr int kMaxCommands = 2000;
constexpr lob::Price kLadderTicks = 1 << 16;

// Applies the reader's commands to the reference engine and `Candidates` in lockstep.
template <lob::OrderBook... Candidates>
void run_engines(lob::CommandReader& reader) {
  const lob::DiffOptions options;
  lob::detail::Lockstep<Candidates...> engines(
      lob::EngineConfig{reader.header().instrument, kCapacity}, options);
  lob::DiffStats stats;
  for (int i = 0; i < kMaxCommands; ++i) {
    std::optional<lob::Envelope> envelope;
    try {
      envelope = reader.next();
    } catch (const lob::CodecError&) {
      return;
    }
    if (!envelope) return;
    const std::string row = lob::format_command_row(*envelope);
    require(lob::parse_command_row(row) == *envelope, "command row does not round-trip");

    const lob::Snapshot before = engines.reference().snapshot();
    if (const auto difference = engines.step(*envelope, stats)) lob::fuzz::bug(*difference);
    if (engines.reference_result().status != lob::ApplyStatus::Applied) {
      const lob::Snapshot after = engines.reference().snapshot();
      require(after.bids == before.bids && after.asks == before.asks,
              "a rejected command changed liquidity");
    }
  }
}

void run(const std::string& input) {
  std::istringstream in(input);
  std::optional<lob::CommandReader> reader;
  try {
    reader.emplace(in);
  } catch (const lob::CodecError&) {
    return;
  }
  const lob::InstrumentConfig& instrument = reader->header().instrument;
  if (instrument.max_price - instrument.min_price < kLadderTicks) {
    run_engines<lob::PooledBook, lob::LadderBook>(*reader);
  } else {
    run_engines<lob::PooledBook>(*reader);
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (size > lob::fuzz::kMaxInput) return 0;
  run(std::string(reinterpret_cast<const char*>(data), size));
  return 0;
}
