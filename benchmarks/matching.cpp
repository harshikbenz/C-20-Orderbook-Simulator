// A command trace is generated once, independently of the engine under test.
#include <sys/resource.h>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "lob/canonical.hpp"
#include "lob/codec.hpp"
#include "lob/ladder_book.hpp"
#include "lob/pooled_book.hpp"
#include "lob/reference_book.hpp"
#include "lob/rng.hpp"
#ifdef LOB_COUNT_ALLOCATIONS
#include "support/alloc_counter.hpp"
#endif

namespace {
using namespace lob;
using Clock = std::chrono::steady_clock;
using Trace = std::vector<Envelope>;
using Ns = std::chrono::nanoseconds;

std::size_t number(std::string_view s, std::size_t limit) {
  std::size_t n{};
  auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
  if (ec != std::errc{} || end != s.data() + s.size() || n == 0 || n > limit)
    throw std::invalid_argument("positive integer out of range");
  return n;
}

// Each cycle restores the starting depth. IDs increase in submission order, so the
// first (price,id) is always the next maker. Random removals use a dense list.
Trace generate(std::string_view mix, std::size_t depth, std::size_t n) {
  std::string cycle;
  if (mix == "steady")
    cycle = "CCCCCRRSAAAAAAAAAAAA";
  else if (mix == "cancel")
    cycle = "CA";
  else if (mix == "sweep")
    cycle = "S" + std::string(31, 'A');
  else if (mix == "burst")
    cycle = std::string(3, 'S') + std::string(93, 'A');
  else
    throw std::invalid_argument("unknown mix");
  Trace trace;
  trace.reserve(depth + n);
  std::set<std::pair<Price, ClientOrderId>> fifo;
  std::vector<ClientOrderId> live;
  std::vector<std::size_t> slot(depth + n + 1);
  std::vector<Price> prices(depth + n + 1);
  Xoshiro256ss rng(42);
  auto remove = [&](ClientOrderId id) {
    fifo.erase({prices[id], id});
    live[slot[id]] = live.back();
    slot[live.back()] = slot[id];
    live.pop_back();
  };
  for (std::size_t i = 0; i < depth + n; ++i) {
    const auto id = i + 1;
    const char op = i < depth ? 'A' : cycle[(i - depth) % cycle.size()];
    Command command;
    if (op == 'S') {
      Qty qty = mix == "steady" ? 7 : 31;
      for (Qty j = 0; j < qty; ++j) remove(fifo.begin()->second);
      command = NewOrder{2, id, Side::Buy, OrderType::Market, Tif::Ioc, false, 0, qty};
    } else {
      ClientOrderId old = 0;
      if (op != 'A') {
        old = live[uniform_below(rng, live.size())];
        remove(old);
      }
      if (op == 'C')
        command = Cancel{1, old};
      else {
        Price price = uniform_int(rng, 100, 8291);
        prices[id] = price;
        slot[id] = live.size();
        live.push_back(id);
        fifo.emplace(price, id);
        if (op == 'R')
          command = Replace{1, old, id, false, price, 1};
        else
          command = NewOrder{1, id, Side::Sell, OrderType::Limit, Tif::Gtc, false, price, 1};
      }
    }
    trace.push_back({id, static_cast<TimeNs>(i), command});
  }
  return trace;
}

struct Audit {
  Fnv1a64 hash;
  std::uint64_t count{};
  void on_event(const Event& e) {
    encode(hash, e);
    ++count;
  }
};

struct Trades {
  unsigned makers{};
  void on_event(const Event& e) { makers += static_cast<unsigned>(e.type == EventType::Trade); }
};

using Samples = std::vector<TimeNs>;
void histogram(const std::string& name, Samples& v) {
  std::sort(v.begin(), v.end());
  std::cout << name << " " << v.size();
  for (auto p : {50U, 95U, 99U, 100U}) std::cout << " " << v[(p * v.size() - 1) / 100];
  // zero, then [1,1], [2,3], [4,7], ...
  std::array<std::size_t, 65> bins{};
  for (auto t : v) ++bins[static_cast<std::size_t>(std::bit_width(static_cast<std::uint64_t>(t)))];
  for (auto b : bins) std::cout << " " << b;
  std::cout << '\n';
}

template <class Book>
void latency(Book& book, std::span<const Envelope> commands, std::size_t rate, bool burst) {
  Samples service(commands.size()), response(commands.size()), overhead(commands.size());
  std::vector<unsigned> makers(commands.size());
  for (auto& time : overhead) {
    auto a = Clock::now();
    time = std::chrono::duration_cast<Ns>(Clock::now() - a).count();
  }
  const auto start = Clock::now();
  for (std::size_t i = 0; i < commands.size(); ++i) {
    const auto index = burst ? i - i % 96 : i;
    const auto due = start + Ns(index * 1000000000ULL / rate);
    auto before = Clock::now();
    while (before < due) before = Clock::now();
    Trades sink;
    auto result = book.apply(commands[i], sink);
    auto after = Clock::now();
    if (result.status != ApplyStatus::Applied) throw std::runtime_error("unexpected reject");
    makers[i] = sink.makers;
    service[i] = std::chrono::duration_cast<Ns>(after - before).count();
    response[i] = std::chrono::duration_cast<Ns>(after - due).count();
  }
  std::map<std::string, Samples> groups;
  for (std::size_t i = 0; i < commands.size(); ++i) {
    std::string key = "add";
    if (makers[i])
      key = "sweep_" + std::to_string(makers[i]);
    else if (std::holds_alternative<Cancel>(commands[i].command))
      key = "cancel";
    else if (std::holds_alternative<Replace>(commands[i].command))
      key = "replace";
    groups[key].push_back(service[i]);
  }
  for (auto& [name, v] : groups) histogram(name, v);
  histogram("clock", overhead);
  histogram("service", service);
  histogram("response", response);
}

template <class Book>
void run(const Trace& trace, std::size_t depth, std::string_view mode, std::size_t rate,
         bool burst) {
  EngineConfig cfg;
  cfg.instrument.max_price = 10000;
  cfg.capacity.max_live_orders = static_cast<std::uint32_t>(depth);
  cfg.capacity.max_price_levels = std::min(10000U, cfg.capacity.max_live_orders);
#ifdef LOB_COUNT_ALLOCATIONS
  alloc::Scope setup;
#endif
  Book book(cfg);
  CountingSink sink;
  for (const auto& e : std::span(trace).first(depth)) {
    if (book.apply(e, sink).status != ApplyStatus::Applied) throw std::runtime_error("prefill");
  }
  const auto commands = std::span(trace).subspan(depth);
#ifdef LOB_COUNT_ALLOCATIONS
  auto initial = setup.since();
  alloc::Scope hot;
#endif
  if (mode == "latency") {
    latency(book, commands, rate, burst);
  } else if (mode == "audit") {
    Audit audit;
    for (const auto& e : commands) {
      if (book.apply(e, audit).status != ApplyStatus::Applied)
        throw std::runtime_error("invalid trace");
    }
    std::cout << "audit " << hash_commands(trace) << " " << audit.hash.value() << " " << audit.count
              << "\n";
  } else if (mode == "core") {
    const auto start = Clock::now();
    for (const auto& e : commands) (void)book.apply(e, sink);
    const auto elapsed = std::chrono::duration_cast<Ns>(Clock::now() - start).count();
#ifdef LOB_COUNT_ALLOCATIONS
    const auto calls = hot.since();
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0) throw std::runtime_error("getrusage");
#ifdef __APPLE__
    constexpr long unit = 1;
#else
    constexpr long unit = 1024;
#endif
    std::cout << "memory " << initial.allocations << " " << initial.bytes << " "
              << calls.allocations << " " << usage.ru_maxrss * unit << "\n";
#endif
    std::cout << "core " << elapsed << " " << sink.count << "\n";
  } else
    throw std::invalid_argument("unknown mode");
  std::cout << "state " << hash_state(book.snapshot()) << "\n";
}
}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc != 7)
      throw std::invalid_argument(
          "usage: lob_bench MIX DEPTH COUNT ENGINE audit|core|latency|export|matrix RATE");
    std::string_view mix = argv[1], engine = argv[4], mode = argv[5];
    auto depth = number(argv[2], 100000), n = number(argv[3], 10000000),
         rate = number(argv[6], 1000000000);
    if (depth < 100 || rate < 10000) throw std::invalid_argument("depth >= 100, rate >= 10000");
    const auto trace = generate(mix, depth, n);
    if (mode == "export") {
      lob::CommandFileHeader header;
      header.instrument.max_price = 10000;
      lob::write_command_header(std::cout, header);
      for (auto& e : trace) lob::write_command(std::cout, e);
      return std::cout ? 0 : 1;
    }

    auto execute = [&](std::string_view name, std::string_view task) {
      std::cout << "engine " << name << "\n";
      if (name == "reference")
        run<lob::ReferenceBook>(trace, depth, task, rate, mix == "burst");
      else if (name == "pooled")
        run<lob::PooledBook>(trace, depth, task, rate, mix == "burst");
      else if (name == "ladder")
        run<lob::LadderBook>(trace, depth, task, rate, mix == "burst");
      else
        throw std::invalid_argument("unknown engine");
    };
    if (mode == "matrix") {
      std::array<std::string_view, 3> names{"reference", "pooled", "ladder"};
      for (auto name : names) execute(name, "audit");
      for (std::size_t i = 0; i < 11; ++i) {
        for (auto name : names) execute(name, "core");
        std::rotate(names.begin(), names.begin() + 1, names.end());
      }
      for (auto name : names) execute(name, "latency");
    } else
      execute(engine, mode);
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
