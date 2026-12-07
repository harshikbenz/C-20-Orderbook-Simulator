#pragma once

// Canonical byte encodings and the hashes built on them (docs/semantics.md section 10).
// scripts/canonical_hash.py is an independent implementation of the same encoding; a ctest case
// checks that both agree on the golden fixtures.

#include <cstdint>
#include <span>

#include "lob/commands.hpp"
#include "lob/events.hpp"
#include "lob/hash.hpp"
#include "lob/snapshot.hpp"

namespace lob {

void encode(Fnv1a64& hasher, const Envelope& envelope) noexcept;
void encode(Fnv1a64& hasher, const Event& event) noexcept;
void encode(Fnv1a64& hasher, const Snapshot& snapshot) noexcept;

// Workload hash: the command stream exactly as the engine sees it.
[[nodiscard]] std::uint64_t hash_commands(std::span<const Envelope> envelopes) noexcept;
// Event-stream hash: every field of every event, in order.
[[nodiscard]] std::uint64_t hash_events(std::span<const Event> events) noexcept;
// Book state hash.
[[nodiscard]] std::uint64_t hash_state(const Snapshot& snapshot) noexcept;

}  // namespace lob
