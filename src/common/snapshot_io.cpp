#include "lob/snapshot_io.hpp"

#include <array>
#include <filesystem>
#include <fstream>
#include <istream>
#include <optional>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "lob/canonical.hpp"
#include "lob/codec.hpp"
#include "lob/hash.hpp"
#include "lob/snapshot.hpp"
#include "text_io.hpp"

namespace lob {
namespace {

using text::LineReader;
using text::Position;

constexpr std::string_view kStateTag = "#state";
constexpr std::string_view kEndTag = "#end";
constexpr std::uint32_t kSnapshotFileVersion = Snapshot::kFormatVersion;

void write_orders(std::ostream& out, Side side, const std::vector<LevelEntry>& levels) {
  for (const LevelEntry& level : levels) {
    for (const OrderEntry& order : level.orders) {
      std::string row;
      text::RowBuilder b(row);
      b.raw("ORDER");
      b.token(side);
      b.number(level.price);
      b.number(order.order_id);
      b.number(order.participant);
      b.number(order.cl_id);
      b.number(order.leaves);
      out << row << '\n';
    }
  }
}

struct Trailer {
  std::uint64_t state_hash = 0;
  std::uint64_t checksum = 0;
};

// Reads the body rows into `s`, adding them to the file checksum, then the trailer.
class BodyReader {
 public:
  BodyReader(LineReader& lines, const Capacity& capacity, Snapshot& s, Fnv1a64& checksum)
      : lines_(&lines), cap_(&capacity), s_(&s), checksum_(&checksum) {}

  Trailer run() {
    for (;;) {
      if (!lines_->next()) {
        throw CodecError(lines_->position().line + 1,
                         "missing '#end' trailer: the snapshot is truncated", lines_->consumed());
      }
      const Position at = lines_->position();
      if (lines_->text().starts_with('#')) {
        text::TaggedLine end(lines_->text(), kEndTag, {"state_hash", "checksum"}, at);
        return Trailer{end.hex64("state_hash"), end.hex64("checksum")};
      }
      checksum_->text(lines_->text());
      checksum_->byte('\n');
      row(text::split_fields<7>(lines_->text(), at), at);
    }
  }

 private:
  void row(const std::array<std::string_view, 7>& f, const Position& at) {
    const std::string_view record = f[0];
    if (record == "MARK") {
      mark(f, at);
    } else if (record == "ORDER") {
      order(f, at);
    } else {
      text::fail_column(at, "record", "has unknown value " + text::quoted(record));
    }
  }

  void mark(const std::array<std::string_view, 7>& f, const Position& at) {
    if (orders_ > 0) text::fail(at, "MARK rows must come before ORDER rows");
    for (const std::size_t col : {1U, 2U, 3U, 6U}) {
      text::require_empty(f[col], at, kColumnNames[col], "MARK");
    }
    if (s_->client_id_marks.size() == cap_->max_participants) {
      text::fail(at, "more MARK rows than max_participants");
    }
    s_->client_id_marks.push_back({text::parse_number<ParticipantId>(f[4], at, "participant"),
                                   text::parse_number<ClientOrderId>(f[5], at, "cl_id")});
  }

  void order(const std::array<std::string_view, 7>& f, const Position& at) {
    if (orders_ == cap_->max_live_orders) text::fail(at, "more ORDER rows than max_live_orders");
    const auto side = text::parse_required_enum<Side>(f[1], at, "side");
    const auto price = text::parse_number<Price>(f[2], at, "price");
    const OrderEntry entry{text::parse_number<OrderId>(f[3], at, "order_id"),
                           text::parse_number<ParticipantId>(f[4], at, "participant"),
                           text::parse_number<ClientOrderId>(f[5], at, "cl_id"),
                           text::parse_number<Qty>(f[6], at, "leaves")};
    if (side == Side::Buy && !s_->asks.empty())
      text::fail(at, "bid rows must come before ask rows");
    std::vector<LevelEntry>& levels = side == Side::Buy ? s_->bids : s_->asks;
    // Consecutive rows at one price form a level; validate() rejects a level split in two.
    if (levels.empty() || levels.back().price != price) {
      if (s_->bids.size() + s_->asks.size() == cap_->max_price_levels) {
        text::fail(at, "more price levels than max_price_levels");
      }
      levels.push_back({price, {}});
    }
    levels.back().orders.push_back(entry);
    ++orders_;
  }

  static constexpr std::array<std::string_view, 7> kColumnNames{
      "record", "side", "price", "order_id", "participant", "cl_id", "leaves"};

  LineReader* lines_;
  const Capacity* cap_;
  Snapshot* s_;
  Fnv1a64* checksum_;
  std::size_t orders_ = 0;
};

// Reads the next header line and adds it to the file checksum.
void header_line(LineReader& lines, const std::string& problem, Fnv1a64& checksum) {
  if (!lines.next()) throw CodecError(lines.position().line + 1, problem, lines.consumed());
  checksum.text(lines.text());
  checksum.byte('\n');
}

}  // namespace

void write_snapshot(std::ostream& out, const EngineConfig& config, const Snapshot& snapshot) {
  if (const auto problem = validate(snapshot, config)) {
    throw std::invalid_argument("refusing to write an invalid snapshot: " + *problem);
  }
  std::ostringstream body;
  body << kSnapshotMagic << ",v" << snapshot.format_version << '\n'
       << text::format_instrument_line(config.instrument) << '\n'
       << text::format_capacity_line(config.capacity) << '\n'
       << kStateTag << ",last_seq=" << snapshot.last_seq
       << ",last_event_seq=" << snapshot.last_event_seq
       << ",last_order_id=" << snapshot.last_order_id << '\n'
       << kSnapshotColumns << '\n';
  for (const ClientIdMark& mark : snapshot.client_id_marks) {
    body << "MARK,,,," << mark.participant << ',' << mark.high_water << ",\n";
  }
  write_orders(body, Side::Buy, snapshot.bids);
  write_orders(body, Side::Sell, snapshot.asks);
  const std::string text = body.str();
  out << text << kEndTag << ",state_hash=" << text::format_hex64(hash_state(snapshot))
      << ",checksum=" << text::format_hex64(fnv1a64(text)) << '\n';
}

SnapshotFile read_snapshot(std::istream& in) {
  LineReader lines(in);
  Fnv1a64 checksum;
  SnapshotFile file;
  Snapshot& s = file.snapshot;

  header_line(lines, "empty file: missing header", checksum);
  s.format_version = text::parse_version_line(lines.text(), kSnapshotMagic, kSnapshotFileVersion,
                                              lines.position());
  header_line(lines, "missing instrument header line", checksum);
  file.config.instrument = text::parse_instrument_line(lines.text(), lines.position());
  header_line(lines, "missing capacity header line", checksum);
  file.config.capacity =
      text::parse_capacity_line(lines.text(), file.config.instrument, lines.position());
  header_line(lines, "missing state header line", checksum);
  {
    text::TaggedLine state(lines.text(), kStateTag, {"last_seq", "last_event_seq", "last_order_id"},
                           lines.position());
    s.last_seq = state.number<Seq>("last_seq");
    s.last_event_seq = state.number<EventSeq>("last_event_seq");
    s.last_order_id = state.number<OrderId>("last_order_id");
  }
  header_line(lines, "missing column header line", checksum);
  text::expect_columns(lines.text(), kSnapshotColumns, lines.position());

  const Trailer stated = BodyReader(lines, file.config.capacity, s, checksum).run();
  const Position trailer = lines.position();
  if (!lines.at_end()) {
    throw CodecError(trailer.line + 1, "data after the '#end' trailer", lines.consumed());
  }
  if (stated.checksum != checksum.value()) {
    text::fail(trailer, "checksum mismatch: the trailer says " +
                            text::format_hex64(stated.checksum) + " but the file's lines hash to " +
                            text::format_hex64(checksum.value()));
  }
  if (const std::uint64_t actual = hash_state(s); actual != stated.state_hash) {
    text::fail(trailer, "state_hash mismatch: the trailer says " +
                            text::format_hex64(stated.state_hash) + " but the state hashes to " +
                            text::format_hex64(actual));
  }
  if (const auto problem = validate(s, file.config)) {
    text::fail(trailer, "invalid snapshot: " + *problem);
  }
  return file;
}

std::optional<std::string> save_snapshot(const std::filesystem::path& path,
                                         const EngineConfig& config, const Snapshot& snapshot) {
  std::filesystem::path temporary = path;
  temporary += ".tmp";
  std::error_code ignored;
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    if (!out) return "cannot create " + temporary.string();
    write_snapshot(out, config, snapshot);
    out.close();
    if (!out) {
      std::filesystem::remove(temporary, ignored);
      return "could not write " + temporary.string();
    }
  }
  std::error_code error;
  std::filesystem::rename(temporary, path, error);
  if (error) {
    std::filesystem::remove(temporary, ignored);
    return "could not rename " + temporary.string() + " to " + path.string() + ": " +
           error.message();
  }
  return std::nullopt;
}

}  // namespace lob
