#pragma once

// The snapshot file (docs/semantics.md section 14): a canonical, human-readable dump of a
// Snapshot together with the configuration it belongs to, sealed by its state hash.
//
//   #lob-snapshot,v1
//   #instrument,symbol=GOLDEN,min_price=1,...
//   #capacity,max_live_orders=100000,max_price_levels=10000,max_participants=1024
//   #state,last_seq=7,last_event_seq=16,last_order_id=6
//   record,side,price,order_id,participant,cl_id,leaves
//   MARK,,,,1,1,                  one per non-zero client-ID mark (cl_id = highest consumed)
//   ORDER,S,101,5,2,5,1           bids best first, then asks best first; FIFO order within a level
//   #end,state_hash=0x57df9149cfe63eb2,checksum=0x...
//
// The trailer holds the canonical state hash (the number to compare across a restart) and a
// checksum: FNV-1a-64 over every line before the trailer, each followed by '\n'. A missing
// trailer means a truncated file; any changed byte breaks the checksum.

#include <filesystem>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>

#include "lob/config.hpp"
#include "lob/snapshot.hpp"

namespace lob {

inline constexpr std::string_view kSnapshotMagic = "#lob-snapshot";
inline constexpr std::string_view kSnapshotColumns =
    "record,side,price,order_id,participant,cl_id,leaves";

struct SnapshotFile {
  EngineConfig config;
  Snapshot snapshot;
  friend bool operator==(const SnapshotFile&, const SnapshotFile&) = default;
};

// Writes the canonical file. Throws std::invalid_argument if validate(snapshot, config) fails:
// a file that could never be restored is not worth writing.
void write_snapshot(std::ostream& out, const EngineConfig& config, const Snapshot& snapshot);

// Reads and fully validates a snapshot file: syntax, the trailer hash, and
// validate(snapshot, config). Throws CodecError naming the line and byte offset. Memory is bounded
// by the capacity in the file's own header, which kCapacityLimits bounds in turn.
[[nodiscard]] SnapshotFile read_snapshot(std::istream& in);

// Replaces `path` atomically: writes `path` + ".tmp", closes it, then renames it over `path`, so a
// crash leaves either the old file or the new one, never a half-written one. Returns a description
// of the failure, or nullopt. (No fsync: see docs/limitations.md.)
[[nodiscard]] std::optional<std::string> save_snapshot(const std::filesystem::path& path,
                                                       const EngineConfig& config,
                                                       const Snapshot& snapshot);

}  // namespace lob
