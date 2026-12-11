// Gate LOB-A11: the pooled and ladder engines' apply() makes no heap allocation. Runs in its own
// executable, lob_alloc_tests, because support/alloc_counter.cpp replaces the global operator new
// to count every allocation in the process.
//
// Only the apply() call is measured: the generator, the sink's reads and GoogleTest run outside
// the counted scope. The reference engine is measured the same way, to prove the counter works.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "lob/book.hpp"
#include "lob/commands.hpp"
#include "lob/events.hpp"
#include "lob/ladder_book.hpp"
#include "lob/pooled_book.hpp"
#include "lob/reference_book.hpp"
#include "lob/stream_generator.hpp"
#include "support/alloc_counter.hpp"

namespace lob {
namespace {

// Keeps one command's events in storage reserved up front, so the sink allocates nothing either.
class ReservedSink {
 public:
  explicit ReservedSink(std::size_t capacity) { events_.reserve(capacity); }
  void on_event(const Event& event) { events_.push_back(event); }
  void clear() noexcept { events_.clear(); }
  [[nodiscard]] const std::vector<Event>& events() const noexcept { return events_; }

 private:
  std::vector<Event> events_;
};

struct Measured {
  std::uint64_t commands = 0;
  std::uint64_t allocations = 0;       // inside apply(), summed over the run
  std::uint64_t first_allocating = 0;  // seq of the first command that allocated; 0 = none
  std::uint64_t events = 0;
  std::size_t peak_orders = 0;
};

// Runs a generated stream through `book`, counting allocations inside each apply() call.
template <OrderBook Book>
Measured measure(Book& book, const Workload& workload, std::uint64_t seed, std::uint64_t commands,
                 Seq first_seq = 1) {
  StreamGenerator generator(seed, workload.shape);
  ReservedSink sink(static_cast<std::size_t>(workload.capacity.max_live_orders) + 3);
  Measured m;
  for (Seq seq = first_seq; seq < first_seq + commands; ++seq) {
    const Envelope envelope{seq, static_cast<TimeNs>(seq) * 1000, generator.next()};
    sink.clear();
    const alloc::Scope scope;
    const ApplyResult result = book.apply(envelope, sink);
    const std::uint64_t allocations = scope.since().allocations;
    EXPECT_NE(result.status, ApplyStatus::SequenceError);
    if (allocations != 0 && m.first_allocating == 0) m.first_allocating = seq;
    m.allocations += allocations;
    ++m.commands;
    m.events += sink.events().size();
    for (const Event& e : sink.events()) generator.observe(e);
    m.peak_orders = std::max(m.peak_orders, book.live_orders());
  }
  return m;
}

// Hands `p` to code the optimiser cannot see into. C++14 lets a compiler remove an allocation
// whose memory is never used (clang does at -O2), which would make this test vacuous.
void escape(const void* p) { __asm__ __volatile__("" : : "r"(p) : "memory"); }

TEST(AllocationCounter, CountsEveryAllocation) {
  const alloc::Scope scope;
  const auto one = std::make_unique<int>(1);
  std::vector<int> v(100);
  const std::string s(100, 'x');
  escape(one.get());
  escape(v.data());
  escape(s.data());
  const alloc::Counts c = scope.since();
  EXPECT_GE(c.allocations, 3U);
  EXPECT_GE(c.bytes, sizeof(int) + 100 * sizeof(int) + 100);
}

// The preallocated engines: the pooled engine and the tick ladder.
template <class Book>
class Preallocated : public ::testing::Test {};
using PreallocatedEngines = ::testing::Types<PooledBook, LadderBook>;
TYPED_TEST_SUITE(Preallocated, PreallocatedEngines);

TYPED_TEST(Preallocated, ApplyNeverAllocates) {
  for (const Workload& workload : standard_workloads()) {
    for (std::uint64_t seed = 1; seed <= 4; ++seed) {
      TypeParam book(stream_config(workload.shape, workload.capacity));
      const Measured m = measure(book, workload, seed, 5'000);
      EXPECT_EQ(m.allocations, 0U) << workload.name << " seed " << seed
                                   << ": first allocating command seq " << m.first_allocating;
      EXPECT_GT(m.events, m.commands) << "the stream must actually trade";
    }
  }
}

// Restoring allocates (it builds the book); the commands after it must not.
TYPED_TEST(Preallocated, ApplyNeverAllocatesAfterARestore) {
  const Workload& deep = standard_workloads()[2];
  const EngineConfig config = stream_config(deep.shape, deep.capacity);
  TypeParam original(config);
  const Measured before = measure(original, deep, 11, 2'000);
  ASSERT_GT(before.peak_orders, 100U) << "want a deep book to restore";

  TypeParam restored(config, original.snapshot());
  const Measured after = measure(restored, deep, 12, 3'000, 2'001);
  EXPECT_EQ(after.allocations, 0U) << "first allocating command seq " << after.first_allocating;
}

// Setup allocations are a handful of arrays, independent of how much capacity they hold.
TYPED_TEST(Preallocated, SetupAllocatesAFixedNumberOfArrays) {
  const Workload& roomy = standard_workloads()[1];
  std::uint64_t small_setup = 0;
  std::uint64_t large_setup = 0;
  {
    const alloc::Scope scope;
    const TypeParam book(stream_config(roomy.shape, Capacity{.max_live_orders = 10}));
    small_setup = scope.since().allocations;
  }
  {
    const alloc::Scope scope;
    const TypeParam book(stream_config(roomy.shape, Capacity{.max_live_orders = 1'000'000}));
    large_setup = scope.since().allocations;
  }
  EXPECT_EQ(small_setup, large_setup);
  EXPECT_LE(large_setup, 12U) << "pool, index, level store, marks, events, config";
}

// The counter is live: the reference engine allocates map, list and hash nodes as orders rest.
TEST(Allocations, ReferenceApplyDoesAllocate) {
  const Workload& roomy = standard_workloads()[1];
  ReferenceBook book(stream_config(roomy.shape, roomy.capacity));
  const Measured m = measure(book, roomy, 1, 2'000);
  EXPECT_GT(m.allocations, 100U);
}

}  // namespace
}  // namespace lob
