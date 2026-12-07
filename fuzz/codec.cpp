// Fuzz target: the event, journal and snapshot readers, on the same input.
//
// Properties: no crash, hang or unbounded allocation (CodecError is the only allowed failure);
// whatever a reader accepts re-encodes to something that reads back identically; a snapshot that
// reads successfully restores into a book whose invariants hold and whose snapshot is the same,
// and which can then cancel every order it holds.

#include "lob/codec.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "common.hpp"
#include "lob/journal.hpp"
#include "lob/reference_book.hpp"
#include "lob/snapshot_io.hpp"

namespace {

using lob::fuzz::require;

void events(const std::string& input) {
  std::istringstream in(input);
  try {
    lob::EventReader reader(in);
    while (const auto event = reader.next()) {
      require(lob::parse_event_row(lob::format_event_row(*event)) == *event,
              "event row does not round-trip");
    }
  } catch (const lob::CodecError&) {
  }
}

void journal(const std::string& input, lob::TornTail policy) {
  std::istringstream in(input);
  std::vector<lob::Envelope> records;
  std::optional<lob::JournalHeader> header;
  std::uint64_t valid_bytes = 0;
  try {
    lob::JournalReader reader(in, policy);
    header = reader.header();
    while (const auto envelope = reader.next()) records.push_back(*envelope);
    valid_bytes = reader.valid_bytes();
    require(valid_bytes <= input.size(), "valid_bytes beyond the input");
    if (const auto& tail = reader.discarded()) {
      require(policy == lob::TornTail::Discard, "a strict reader discarded a tail");
      require(tail->offset == valid_bytes && tail->offset + tail->bytes == input.size(),
              "the discarded tail is not the end of the input");
    }
  } catch (const lob::CodecError&) {
    return;
  }
  // The accepted prefix, re-read strictly, gives the same records.
  std::istringstream prefix(input.substr(0, valid_bytes));
  lob::JournalReader again(prefix, lob::TornTail::Reject);
  for (const lob::Envelope& expected : records) {
    const auto envelope = again.next();
    require(envelope && *envelope == expected, "the valid prefix reads differently");
  }
  require(!again.next(), "the valid prefix has extra records");
  // And writing the records afresh produces a journal that reads back identically.
  std::ostringstream out;
  lob::JournalWriter writer(out, *header);
  for (const lob::Envelope& envelope : records) require(writer.append(envelope), "append failed");
  std::istringstream rewritten(out.str());
  lob::JournalReader reread(rewritten, lob::TornTail::Reject);
  require(reread.header() == *header, "journal header does not round-trip");
  for (const lob::Envelope& expected : records) {
    const auto envelope = reread.next();
    require(envelope && *envelope == expected, "journal record does not round-trip");
  }
}

void snapshot(const std::string& input) {
  std::istringstream in(input);
  std::optional<lob::SnapshotFile> file;
  try {
    file = lob::read_snapshot(in);
  } catch (const lob::CodecError&) {
    return;
  }
  lob::ReferenceBook book(file->config, file->snapshot);
  require(book.snapshot() == file->snapshot, "restored book reports a different snapshot");
  if (const auto problem = book.check_invariants()) lob::fuzz::bug(*problem);

  std::stringstream text;
  lob::write_snapshot(text, file->config, file->snapshot);
  require(lob::read_snapshot(text) == *file, "snapshot file does not round-trip");

  // The restored index must find every order: cancel them all, oldest participant first.
  lob::CountingSink sink;
  lob::Seq seq = file->snapshot.last_seq;
  for (const auto* side : {&file->snapshot.bids, &file->snapshot.asks}) {
    for (const lob::LevelEntry& level : *side) {
      for (const lob::OrderEntry& order : level.orders) {
        const auto result =
            book.apply(lob::Envelope{++seq, 0, lob::Cancel{order.participant, order.cl_id}}, sink);
        require(result.status == lob::ApplyStatus::Applied, "a restored order cannot be cancelled");
      }
    }
  }
  require(book.live_orders() == 0 && book.price_levels() == 0, "orders left after cancelling all");
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (size > lob::fuzz::kMaxInput) return 0;
  const std::string input(reinterpret_cast<const char*>(data), size);
  events(input);
  journal(input, lob::TornTail::Reject);
  journal(input, lob::TornTail::Discard);
  snapshot(input);
  return 0;
}
