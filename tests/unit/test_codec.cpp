#include <gtest/gtest.h>

#include <cstddef>
#include <istream>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <utility>
#include <vector>

#include "lob/codec.hpp"

namespace lob {
namespace {

const std::string kHeader =
    "#lob-commands,v1\n"
    "#instrument,symbol=T,min_price=1,max_price=100,max_order_qty=10,tick_value=1,"
    "lot_multiplier=1\n" +
    std::string(kCommandColumns) + "\n";

// Message of the CodecError thrown by `fn`, or "<no error>".
template <class Fn>
std::string error_of(Fn&& fn) {
  try {
    std::forward<Fn>(fn)();
  } catch (const CodecError& e) {
    return e.what();
  }
  return "<no error>";
}

std::string row_error(const std::string& row) {
  return error_of([&] { (void)parse_command_row(row, 7); });
}

std::string file_error(const std::string& text) {
  return error_of([&] {
    std::istringstream in(text);
    (void)read_all_commands(in);
  });
}

TEST(CommandCodec, ParsesEachCommandKind) {
  EXPECT_EQ(parse_command_row("1,1000,NEW,1,10,,S,LMT,GTC,1,101,5"),
            (Envelope{1, 1000,
                      NewOrder{.participant = 1,
                               .cl_id = 10,
                               .side = Side::Sell,
                               .type = OrderType::Limit,
                               .tif = Tif::Gtc,
                               .post_only = true,
                               .price = 101,
                               .qty = 5}}));
  EXPECT_EQ(parse_command_row("2,0,CXL,3,10,,,,,,,"), (Envelope{2, 0, Cancel{3, 10}}));
  EXPECT_EQ(parse_command_row("3,0,RED,3,10,,,,,,,4"), (Envelope{3, 0, Reduce{3, 10, 4}}));
  EXPECT_EQ(parse_command_row("4,0,RPL,3,11,10,,,,0,99,6"), (Envelope{4, 0,
                                                                      Replace{.participant = 3,
                                                                              .orig_cl_id = 10,
                                                                              .new_cl_id = 11,
                                                                              .post_only = false,
                                                                              .price = 99,
                                                                              .qty = 6}}));
}

TEST(CommandCodec, RowsRoundTripByteForByte) {
  for (const std::string row :
       {"1,1000,NEW,1,10,,S,LMT,GTC,1,101,5", "2,0,CXL,3,10,,,,,,,", "3,0,RED,3,10,,,,,,,0",
        "4,0,RPL,3,11,10,,,,0,99,6", "5,-7,NEW,0,0,,,,,0,-1,-2",
        "18446744073709551615,9223372036854775807,NEW,4294967295,18446744073709551615,,B,MKT,"
        "IOC,0,-9223372036854775808,9223372036854775807"}) {
    EXPECT_EQ(format_command_row(parse_command_row(row)), row);
  }
}

TEST(CommandCodec, EmptyEnumFieldsAreUnsetForTheEngineToReject) {
  // Domain-invalid values are representable on purpose: the engine, not the parser, rejects them,
  // so the command still gets a sequence number and a REJECT event.
  const Envelope env = parse_command_row("1,0,NEW,1,1,,,,,0,0,0");
  const auto& order = std::get<NewOrder>(env.command);
  EXPECT_TRUE(is_unset(order.side));
  EXPECT_TRUE(is_unset(order.type));
  EXPECT_TRUE(is_unset(order.tif));
}

TEST(CommandCodec, RejectsMalformedRowsWithColumnNames) {
  const std::vector<std::pair<std::string, std::string>> cases{
      {"1,0,NEW,1,1,,S,LMT,GTC,0,101", "expected 12 columns, found 11"},
      {"1,0,NEW,1,1,,S,LMT,GTC,0,101,5,9", "too many columns"},
      {"x,0,NEW,1,1,,S,LMT,GTC,0,101,5", "column 'seq' is not an integer"},
      {" 1,0,NEW,1,1,,S,LMT,GTC,0,101,5", "column 'seq' is not an integer"},
      {"+1,0,NEW,1,1,,S,LMT,GTC,0,101,5", "column 'seq' is not an integer"},
      {"18446744073709551616,0,NEW,1,1,,S,LMT,GTC,0,101,5", "column 'seq' is out of range"},
      {"1,0,NEW,-1,1,,S,LMT,GTC,0,101,5", "column 'participant' is not an integer"},
      {"1,,NEW,1,1,,S,LMT,GTC,0,101,5", "column 'time_ns' is required"},
      {"1,0,,1,1,,S,LMT,GTC,0,101,5", "column 'cmd' is required"},
      {"1,0,BUY,1,1,,S,LMT,GTC,0,101,5", "column 'cmd' has unknown value 'BUY'"},
      {"1,0,NEW,1,1,,X,LMT,GTC,0,101,5", "column 'side' has unknown value 'X'"},
      {"1,0,NEW,1,1,,S,LMT,FOK,0,101,5", "column 'tif' has unknown value 'FOK'"},
      {"1,0,NEW,1,1,,S,LMT,GTC,2,101,5", "column 'post_only' must be 0 or 1"},
      {"1,0,NEW,1,1,,S,LMT,GTC,0,,5", "column 'price' is required"},
      {"1,0,NEW,1,1,9,S,LMT,GTC,0,101,5", "column 'orig_cl_id' must be empty for NEW"},
      {"1,0,CXL,1,1,,,,,,101,", "column 'price' must be empty for CXL"},
      {"1,0,RED,1,1,,S,,,,,1", "column 'side' must be empty for RED"},
      {"1,0,RED,1,1,,,,,,,", "column 'qty' is required"},
      {"1,0,RPL,1,2,,,,,0,101,5", "column 'orig_cl_id' is required"},
      {"1,0,RPL,1,2,1,,,GTC,0,101,5", "column 'tif' must be empty for RPL"},
  };
  for (const auto& [row, expected] : cases) {
    const std::string message = row_error(row);
    EXPECT_NE(message.find(expected), std::string::npos)
        << "row: " << row << "\n  got: " << message << "\n  want: " << expected;
    EXPECT_EQ(message.rfind("line 7: ", 0), 0U) << message;
  }
}

TEST(CommandReader, ReadsHeaderAndRows) {
  std::istringstream in(kHeader + "1,0,NEW,1,1,,B,LMT,GTC,0,50,3\n2,5,CXL,1,1,,,,,,,\n");
  CommandFileHeader header;
  const auto envelopes = read_all_commands(in, &header);
  ASSERT_EQ(envelopes.size(), 2U);
  EXPECT_EQ(header.instrument.symbol, "T");
  EXPECT_EQ(header.instrument.max_price, 100);
  EXPECT_EQ(envelopes[1], (Envelope{2, 5, Cancel{1, 1}}));
}

TEST(CommandReader, HeaderRoundTripsByteForByte) {
  std::istringstream in(kHeader);
  CommandReader reader(in);
  std::ostringstream out;
  write_command_header(out, reader.header());
  EXPECT_EQ(out.str(), kHeader);
}

TEST(CommandReader, ReportsTheLineOfABadRow) {
  std::istringstream in(kHeader +
                        "1,0,NEW,1,1,,B,LMT,GTC,0,50,3\n2,0,CXL,1,1,,,,,,,\n3,0,ZZZ,1,1,,,,,,,\n");
  CommandReader reader(in);
  ASSERT_TRUE(reader.next());
  ASSERT_TRUE(reader.next());
  try {
    (void)reader.next();
    FAIL() << "expected a CodecError";
  } catch (const CodecError& e) {
    EXPECT_EQ(e.line(), 6U);
  }
}

TEST(CommandReader, RejectsBadHeaders) {
  const std::string instrument =
      "#instrument,symbol=T,min_price=1,max_price=100,max_order_qty=10,tick_value=1,"
      "lot_multiplier=1\n";
  const std::string columns = std::string(kCommandColumns) + "\n";
  const std::vector<std::pair<std::string, std::string>> cases{
      {"", "line 1 (byte 0): empty file"},
      {"#lob-events,v1\n" + instrument + columns,
       "line 1 (byte 0): expected '#lob-commands,v<version>'"},
      {"#lob-commands,v2\n" + instrument + columns,
       "line 1 (byte 0): unsupported format version 2"},
      {"#lob-commands,1\n" + instrument + columns, "line 1 (byte 0): malformed version"},
      {"#lob-commands,v1\n" + columns, "line 2 (byte 17): expected '#instrument' header line"},
      {"#lob-commands,v1\n#instrument,symbol=T\n" + columns,
       "line 2 (byte 17): instrument key 'min_price'"},
      {"#lob-commands,v1\n#instrument,symbol=T,symbol=U\n" + columns, "repeated"},
      {"#lob-commands,v1\n#instrument,symbol=T,colour=red\n" + columns, "unknown instrument key"},
      {"#lob-commands,v1\n#instrument,symbol=T,min_price=5,max_price=4,max_order_qty=1,"
       "tick_value=1,lot_multiplier=1\n" +
           columns,
       "line 2 (byte 17): invalid instrument: max_price must be >= min_price"},
      {"#lob-commands,v1\n" + instrument + "seq,time\n",
       "line 3 (byte 111): column header must be exactly"},
      {"#lob-commands,v1\n" + instrument, "line 3 (byte 111): missing column header"},
  };
  for (const auto& [text, expected] : cases) {
    const std::string message = file_error(text);
    EXPECT_NE(message.find(expected), std::string::npos)
        << "got: " << message << "\nwant: " << expected;
  }
}

TEST(CommandReader, ATruncatedLastLineIsAnErrorNotData) {
  EXPECT_NE(file_error(kHeader + "1,0,NEW,1,1,,B,LMT,GTC,0,50,3\n2,0,CXL,1,1")
                .find("line 5 (byte 220): truncated line"),
            std::string::npos);
}

TEST(CommandReader, BlankLinesAreErrors) {
  EXPECT_NE(file_error(kHeader + "\n").find("line 4 (byte 190): expected 12 columns, found 1"),
            std::string::npos);
}

TEST(CommandReader, OverlongLinesAreErrors) {
  EXPECT_NE(file_error(kHeader + std::string(kMaxLineLength + 1, '1') + "\n").find("longer than"),
            std::string::npos);
  EXPECT_EQ(file_error(kHeader + std::string(kMaxLineLength - 12, '1') + ",0,NEW,1,1,,\n")
                .find("longer than"),
            std::string::npos)
      << "a line of exactly kMaxLineLength bytes is allowed";
}

// A stream of one character, 64 times longer than any allowed line, counting how much of it a
// reader consumes. It ends rather than being endless so that a reader with no length limit
// fails this test instead of hanging it.
class EndlessLine : public std::streambuf {
 public:
  explicit EndlessLine(std::string prefix) : prefix_(std::move(prefix)) {}
  [[nodiscard]] std::size_t served() const { return served_; }

 protected:
  int_type underflow() override {
    if (served_ >= prefix_.size() + (64 * kMaxLineLength)) return traits_type::eof();
    if (served_ < prefix_.size()) {
      current_ = prefix_[served_];
    } else {
      current_ = 'x';
    }
    setg(&current_, &current_, &current_ + 1);
    ++served_;
    return traits_type::to_int_type(current_);
  }

 private:
  std::string prefix_;
  std::size_t served_ = 0;
  char current_ = 0;
};

// Bounded parsing: a line with no end is rejected after at most kMaxLineLength + 2 bytes,
// instead of being buffered until memory runs out.
TEST(CommandReader, StopsReadingAnOverlongLineAtTheLimit) {
  EndlessLine source(kHeader);
  std::istream in(&source);
  CommandReader reader(in);
  try {
    (void)reader.next();
    ADD_FAILURE() << "an overlong line was accepted";
  } catch (const CodecError& error) {
    EXPECT_NE(std::string(error.what()).find("longer than"), std::string::npos) << error.what();
  }
  EXPECT_LE(source.served(), kHeader.size() + kMaxLineLength + 2);
}

TEST(CommandReader, AcceptsCrlfLineEndings) {
  std::string text = kHeader + "1,0,NEW,1,1,,B,LMT,GTC,0,50,3\n";
  std::string crlf;
  for (const char c : text) {
    if (c == '\n') crlf += '\r';
    crlf += c;
  }
  std::istringstream a(text);
  std::istringstream b(crlf);
  EXPECT_EQ(read_all_commands(a), read_all_commands(b));
}

TEST(EventCodec, RowsRoundTripByteForByte) {
  for (const std::string row : {
           "1,1,ACK,NEW,1,1,1,S,101,5,5,0,0,0,0,,",
           "6,3,TRADE,NEW,3,3,3,B,101,5,2,1,1,1,0,,",
           "11,6,REPLACED,RPL,2,2,2,S,101,1,0,2,5,5,0,,",
           "12,7,REJECT,RPL,2,9,0,,0,0,0,0,8,0,0,,UNKNOWN_ORDER",
           "13,8,EXPIRED,NEW,5,6,6,B,0,4,0,0,0,0,0,SELF_TRADE,",
           "14,9,CANCELLED,RED,5,6,6,B,90,4,0,0,0,0,0,REDUCED_TO_ZERO,",
       }) {
    EXPECT_EQ(format_event_row(parse_event_row(row)), row);
  }
}

TEST(EventCodec, RejectsMalformedRows) {
  const auto error = [](const std::string& row) {
    return error_of([&] { (void)parse_event_row(row, 3); });
  };
  EXPECT_NE(error("1,1,,NEW,1,1,1,S,101,5,5,0,0,0,0,,").find("column 'type' is required"),
            std::string::npos);
  EXPECT_NE(error("1,1,ACK,,1,1,1,S,101,5,5,0,0,0,0,,").find("column 'cmd' is required"),
            std::string::npos);
  EXPECT_NE(error("1,1,ACK,NEW,1,1,1,S,101,5,5,0,0,0,0,,NOPE").find("column 'reject'"),
            std::string::npos);
  EXPECT_NE(error("1,1,ACK,NEW,1,1,1,S,101,5,5,0,0,0,0,").find("expected 17 columns"),
            std::string::npos);
}

TEST(EventCodec, WriterRefusesValuesTheTextFormatCannotHold) {
  Event event;
  event.type = static_cast<EventType>(99);
  event.cmd = CommandKind::New;
  EXPECT_THROW((void)format_event_row(event), std::invalid_argument);
}

// The in-memory API can carry enum values no file can; messages still need to show them.
TEST(CommandCodec, OutOfRangeEnumsCanBeShownButNotWritten) {
  NewOrder order{.participant = 7,
                 .cl_id = 3,
                 .side = static_cast<Side>(3),
                 .type = OrderType::Limit,
                 .tif = static_cast<Tif>(0),
                 .post_only = false,
                 .price = 101,
                 .qty = 5};
  const Envelope bad{.seq = 4, .exchange_time = 4000, .command = order};
  EXPECT_FALSE(has_text_form(bad));
  EXPECT_THROW((void)format_command_row(bad), std::invalid_argument);
  // Tif 0 is "unset", which files hold as an empty field; side 3 has no text at all.
  EXPECT_EQ(describe_command_row(bad), "4,4000,NEW,7,3,,?3,LMT,,0,101,5");

  order.side = Side::Buy;
  const Envelope good{.seq = 4, .exchange_time = 4000, .command = order};
  EXPECT_TRUE(has_text_form(good));
  EXPECT_EQ(describe_command_row(good), format_command_row(good));
  EXPECT_EQ(parse_command_row(format_command_row(good)), good);
  const Envelope cancel{.seq = 5, .exchange_time = 5000, .command = Cancel{7, 3}};
  EXPECT_TRUE(has_text_form(cancel));
}

TEST(EventReader, ReadsHeaderAndRows) {
  std::istringstream in("#lob-events,v1\n" + std::string(kEventColumns) +
                        "\n1,1,ACK,NEW,1,1,1,S,101,5,5,0,0,0,0,,\n");
  const auto events = read_all_events(in);
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events[0].type, EventType::Ack);
  EXPECT_EQ(events[0].price, 101);
}

}  // namespace
}  // namespace lob
