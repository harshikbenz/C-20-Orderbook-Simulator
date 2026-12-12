#include "lob/sim/config_json.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "lob/hash.hpp"

namespace lob::sim {

namespace {

constexpr std::size_t kMaxBytes = std::size_t{1} << 20U;
constexpr int kMaxDepth = 8;
constexpr std::size_t kMaxString = 256;

// ---- the value tree ----------------------------------------------------------------------------

struct Position {
  std::size_t line = 1;
  std::size_t column = 1;
};

[[noreturn]] void fail_at(Position at, const std::string& message) {
  throw ConfigError("line " + std::to_string(at.line) + ", column " + std::to_string(at.column) +
                    ": " + message);
}

struct Member;

struct Value {
  enum class Kind : std::uint8_t { Integer, String, Boolean, Object };
  Kind kind{};
  Position at;
  std::int64_t integer = 0;
  std::string text;
  bool boolean = false;
  std::vector<Member> members;  // objects, in file order
};

struct Member {
  std::string key;
  Position at;
  Value value;
  bool used = false;
};

// Only kind and position: the parser fills in the payload.
Value value_of(Value::Kind kind, Position at) {
  Value v;
  v.kind = kind;
  v.at = at;
  return v;
}

// ---- the parser --------------------------------------------------------------------------------

bool digit(char c) noexcept { return c >= '0' && c <= '9'; }

class Parser {
 public:
  explicit Parser(std::string_view text) : text_(text) {}

  Value document() {
    if (text_.size() > kMaxBytes) fail("the file is larger than 1 MiB");
    skip();
    if (peek() != '{') fail("expected the configuration object '{'");
    Value root = value(0);
    skip();
    if (!done()) fail("unexpected text after the configuration object");
    return root;
  }

 private:
  [[noreturn]] void fail(const std::string& message) const { fail_at(here(), message); }
  [[nodiscard]] Position here() const noexcept { return Position{line_, column_}; }
  [[nodiscard]] bool done() const noexcept { return pos_ >= text_.size(); }
  [[nodiscard]] char peek() const noexcept { return done() ? '\0' : text_[pos_]; }

  void advance() noexcept {
    if (text_[pos_] == '\n') {
      ++line_;
      column_ = 1;
    } else {
      ++column_;
    }
    ++pos_;
  }

  void skip() noexcept {
    while (!done() && (peek() == ' ' || peek() == '\t' || peek() == '\n' || peek() == '\r')) {
      advance();
    }
  }

  // NOLINTNEXTLINE(misc-no-recursion): bounded by kMaxDepth
  Value value(int depth) {
    const char c = peek();
    if (c == '{') return object(depth + 1);
    if (c == '"') {
      Value v = value_of(Value::Kind::String, here());
      v.text = string();
      return v;
    }
    if (c == 't' || c == 'f') return boolean();
    if (c == '-' || digit(c)) return integer();
    if (done()) fail("unexpected end of file");
    if (c == 'n') fail("null is not allowed: leave the key out to keep its default");
    if (c == '[') fail("arrays are not allowed");
    fail("expected a value");
  }

  // NOLINTNEXTLINE(misc-no-recursion): bounded by kMaxDepth
  Value object(int depth) {
    if (depth > kMaxDepth) fail("objects nest deeper than 8 levels");
    Value v = value_of(Value::Kind::Object, here());
    advance();  // '{'
    skip();
    if (peek() == '}') {
      advance();
      return v;
    }
    for (;;) {
      skip();
      if (peek() != '"') {
        fail(peek() == '}' ? "trailing comma before '}'" : "expected a key in double quotes");
      }
      const Position key_at = here();
      std::string key = string();
      for (const Member& m : v.members) {
        if (m.key == key) fail_at(key_at, "duplicate key \"" + key + "\"");
      }
      skip();
      if (peek() != ':') fail("expected ':' after the key");
      advance();
      skip();
      Value child = value(depth);
      v.members.push_back(Member{.key = std::move(key), .at = key_at, .value = std::move(child)});
      skip();
      if (peek() == ',') {
        advance();
        continue;
      }
      if (peek() == '}') {
        advance();
        return v;
      }
      fail("expected ',' or '}'");
    }
  }

  std::string string() {
    advance();  // the opening quote
    std::string out;
    for (;;) {
      if (done()) fail("unterminated string");
      const char c = peek();
      const auto byte = static_cast<unsigned char>(c);
      if (c == '"') {
        advance();
        return out;
      }
      if (byte >= 0x80U) fail("only ASCII text is allowed");
      if (byte < 0x20U || byte == 0x7fU) fail("control character in a string");
      if (c == '\\') {
        advance();
        switch (peek()) {
          case '"':
          case '\\':
          case '/':
            out += peek();
            break;
          case 'n':
            out += '\n';
            break;
          case 't':
            out += '\t';
            break;
          case 'u':
            fail("\\u escapes are not supported");
          default:
            fail("unknown escape sequence");
        }
      } else {
        out += c;
      }
      advance();
      if (out.size() > kMaxString) fail("string longer than 256 bytes");
    }
  }

  Value boolean() {
    Value v = value_of(Value::Kind::Boolean, here());
    const std::string_view rest = text_.substr(pos_);
    std::size_t length = 0;
    if (rest.starts_with("true")) {
      v.boolean = true;
      length = 4;
    } else if (rest.starts_with("false")) {
      length = 5;
    } else {
      fail("expected true or false");
    }
    for (std::size_t i = 0; i < length; ++i) advance();
    const char next = peek();
    if (digit(next) || (next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z')) {
      fail_at(v.at, "expected true or false");
    }
    return v;
  }

  Value integer() {
    Value v = value_of(Value::Kind::Integer, here());
    const bool negative = peek() == '-';
    if (negative) advance();
    if (!digit(peek())) fail("expected digits");
    if (peek() == '0' && pos_ + 1 < text_.size() && digit(text_[pos_ + 1])) {
      fail("leading zeros are not allowed");
    }
    // The magnitude may reach 2^63 only for a negative number.
    const std::uint64_t limit =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + (negative ? 1 : 0);
    std::uint64_t magnitude = 0;
    while (digit(peek())) {
      const auto d = static_cast<std::uint64_t>(peek() - '0');
      if (magnitude > (limit - d) / 10) fail_at(v.at, "integer out of range");
      magnitude = (magnitude * 10) + d;
      advance();
    }
    if (peek() == '.' || peek() == 'e' || peek() == 'E') {
      fail_at(v.at, "only integers are allowed (no fractions or exponents)");
    }
    v.integer = static_cast<std::int64_t>(negative ? 0 - magnitude : magnitude);
    return v;
  }

  std::string_view text_;
  std::size_t pos_ = 0;
  std::size_t line_ = 1;
  std::size_t column_ = 1;
};

// ---- one schema, read and written --------------------------------------------------------------

// Binds the keys of one object to configuration fields. Every key must be read by the schema.
class Reader {
 public:
  Reader(Value& object, std::string path) : object_(&object), path_(std::move(path)) {}

  template <class T>
  void integer(std::string_view key, T& out) {
    const Member* m = find(key);
    if (m == nullptr) return;
    if (m->value.kind != Value::Kind::Integer)
      fail_at(m->value.at, name(key) + " must be an integer");
    const std::int64_t v = m->value.integer;
    bool fits = false;
    if constexpr (std::is_unsigned_v<T>) {
      fits = v >= 0 && static_cast<std::uint64_t>(v) <= std::numeric_limits<T>::max();
    } else {
      fits = v >= std::numeric_limits<T>::min() && v <= std::numeric_limits<T>::max();
    }
    if (!fits) fail_at(m->value.at, name(key) + " is out of range");
    out = static_cast<T>(v);
  }

  void text(std::string_view key, std::string& out) {
    const Member* m = find(key);
    if (m == nullptr) return;
    if (m->value.kind != Value::Kind::String) fail_at(m->value.at, name(key) + " must be a string");
    out = m->value.text;
  }

  void boolean(std::string_view key, bool& out) {
    const Member* m = find(key);
    if (m == nullptr) return;
    if (m->value.kind != Value::Kind::Boolean) {
      fail_at(m->value.at, name(key) + " must be true or false");
    }
    out = m->value.boolean;
  }

  void terminal(std::string_view key, Terminal& out) {
    const Member* m = find(key);
    if (m == nullptr) return;
    if (m->value.kind == Value::Kind::String && m->value.text == "mark_to_market") {
      out = Terminal::MarkToMarket;
    } else if (m->value.kind == Value::Kind::String && m->value.text == "flatten") {
      out = Terminal::Flatten;
    } else {
      fail_at(m->value.at, name(key) + R"( must be "mark_to_market" or "flatten")");
    }
  }

  template <class F>
  void object(std::string_view key, F&& read) {
    Member* m = find(key);
    if (m == nullptr) return;
    if (m->value.kind != Value::Kind::Object)
      fail_at(m->value.at, name(key) + " must be an object");
    Reader sub(m->value, name(key));
    std::forward<F>(read)(sub);
    sub.finish();
  }

  void finish() const {
    for (const Member& m : object_->members) {
      if (!m.used) fail_at(m.at, "unknown key \"" + name(m.key) + "\"");
    }
  }

 private:
  Member* find(std::string_view key) {
    for (Member& m : object_->members) {
      if (m.key == key) {
        m.used = true;
        return &m;
      }
    }
    return nullptr;
  }
  [[nodiscard]] std::string name(std::string_view key) const {
    return path_.empty() ? std::string(key) : path_ + "." + std::string(key);
  }

  Value* object_;
  std::string path_;
};

class Writer {
 public:
  explicit Writer(std::string& out, std::size_t depth = 1) : out_(&out), depth_(depth) {}

  template <class T>
  void integer(std::string_view key, const T& value) {
    member(key);
    *out_ += std::to_string(value);
  }
  void text(std::string_view key, const std::string& value) {
    member(key);
    *out_ += '"';
    for (const char c : value) {
      const auto byte = static_cast<unsigned char>(c);
      if (c == '"' || c == '\\') {
        *out_ += '\\';
        *out_ += c;
      } else if (c == '\n') {
        *out_ += "\\n";
      } else if (c == '\t') {
        *out_ += "\\t";
      } else if (byte < 0x20U || byte >= 0x7fU) {
        throw std::invalid_argument("to_json: the configuration holds a non-ASCII string");
      } else {
        *out_ += c;
      }
    }
    *out_ += '"';
  }
  void boolean(std::string_view key, bool value) {
    member(key);
    *out_ += value ? "true" : "false";
  }
  void terminal(std::string_view key, Terminal value) {
    text(key, value == Terminal::Flatten ? "flatten" : "mark_to_market");
  }
  template <class F>
  void object(std::string_view key, F&& write) {
    member(key);
    *out_ += '{';
    Writer sub(*out_, depth_ + 1);
    std::forward<F>(write)(sub);
    sub.close();
  }
  void close() {
    if (!first_) {
      *out_ += '\n';
      out_->append(2 * (depth_ - 1), ' ');
    }
    *out_ += '}';
  }

 private:
  void member(std::string_view key) {
    *out_ += first_ ? "\n" : ",\n";
    first_ = false;
    out_->append(2 * depth_, ' ');
    *out_ += '"';
    *out_ += key;
    *out_ += "\": ";
  }

  std::string* out_;
  std::size_t depth_;
  bool first_ = true;
};

template <class V>
void latency(V& v, Latency& l) {
  v.integer("order_ns", l.order_ns);
  v.integer("market_data_ns", l.market_data_ns);
  v.integer("report_ns", l.report_ns);
  v.integer("jitter_ns", l.jitter_ns);
}

template <class V>
void schema(V& v, SimConfig& c) {
  v.integer("seed", c.seed);
  v.integer("duration_ns", c.duration_ns);
  v.integer("drain_ns", c.drain_ns);
  v.object("engine", [&c](auto& e) {
    e.text("symbol", c.engine.instrument.symbol);
    e.integer("min_price", c.engine.instrument.min_price);
    e.integer("max_price", c.engine.instrument.max_price);
    e.integer("max_order_qty", c.engine.instrument.max_order_qty);
    e.integer("tick_value", c.engine.instrument.tick_value);
    e.integer("lot_multiplier", c.engine.instrument.lot_multiplier);
    e.integer("max_live_orders", c.engine.capacity.max_live_orders);
    e.integer("max_price_levels", c.engine.capacity.max_price_levels);
    e.integer("max_participants", c.engine.capacity.max_participants);
  });
  v.object("fair_value", [&c](auto& f) {
    f.integer("initial", c.fair.initial);
    f.integer("step_ns", c.fair.step_ns);
    f.integer("move_per_mille", c.fair.move_per_mille);
    f.integer("jump_per_mille", c.fair.jump_per_mille);
    f.integer("jump_ticks", c.fair.jump_ticks);
  });
  v.object("background", [&c](auto& b) {
    BackgroundConfig& g = c.background;
    b.integer("participants", g.participants);
    b.integer("mean_interval_ns", g.mean_interval_ns);
    b.integer("add_weight", g.add_weight);
    b.integer("cancel_weight", g.cancel_weight);
    b.integer("replace_weight", g.replace_weight);
    b.integer("take_weight", g.take_weight);
    b.integer("spread_ticks", g.spread_ticks);
    b.integer("depth_ticks", g.depth_ticks);
    b.integer("min_qty", g.min_qty);
    b.integer("max_qty", g.max_qty);
    b.integer("max_orders", g.max_orders);
    b.integer("burst_every_ns", g.burst_every_ns);
    b.integer("burst_length_ns", g.burst_length_ns);
    b.integer("burst_factor", g.burst_factor);
    b.object("latency", [&g](auto& l) { latency(l, g.latency); });
  });
  v.object("informed", [&c](auto& n) {
    InformedConfig& g = c.informed;
    n.integer("participants", g.participants);
    n.integer("threshold_ticks", g.threshold_ticks);
    n.integer("interval_ns", g.interval_ns);
    n.integer("max_qty", g.max_qty);
    n.object("latency", [&g](auto& l) { latency(l, g.latency); });
  });
  v.object("invalid", [&c](auto& n) {
    n.integer("interval_ns", c.invalid.interval_ns);
    n.object("latency", [&c](auto& l) { latency(l, c.invalid.latency); });
  });
  v.object("market_maker", [&c](auto& m) {
    MarketMakerConfig& g = c.market_maker;
    m.integer("half_spread_ticks", g.half_spread_ticks);
    m.integer("skew_milliticks_per_lot", g.skew_milliticks_per_lot);
    m.integer("quote_qty", g.quote_qty);
    m.integer("inventory_cap", g.inventory_cap);
    m.integer("throttle_ns", g.throttle_ns);
    m.object("latency", [&g](auto& l) { latency(l, g.latency); });
  });
  v.object("risk", [&c](auto& r) {
    r.integer("max_order_qty", c.risk.max_order_qty);
    r.integer("max_open_orders", c.risk.max_open_orders);
    r.integer("collar_ticks", c.risk.collar_ticks);
    r.integer("max_position", c.risk.max_position);
  });
  v.object("fees", [&c](auto& f) {
    f.integer("per_fill", c.fee_per_fill);
    f.integer("per_lot", c.fee_per_lot);
  });
  v.integer("emergency_stop_ns", c.emergency_stop_ns);
  v.terminal("terminal", c.terminal);
  v.object("checks", [&c](auto& k) {
    k.boolean("feed", c.check_feed);
    k.boolean("invariants", c.check_invariants);
  });
}

}  // namespace

SimConfig parse_config(std::string_view json) {
  Value root = Parser(json).document();
  SimConfig config;
  Reader reader(root, "");
  schema(reader, config);
  reader.finish();
  if (auto problem = validate(config)) throw ConfigError(*problem);
  return config;
}

std::string to_json(const SimConfig& config) {
  SimConfig copy = config;
  std::string out = "{";
  Writer writer(out);
  schema(writer, copy);
  writer.close();
  out += '\n';
  return out;
}

std::uint64_t config_hash(const SimConfig& config) { return fnv1a64(to_json(config)); }

}  // namespace lob::sim
