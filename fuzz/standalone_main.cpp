// A small, deterministic stand-in for libFuzzer's driver, for compilers without -fsanitize=fuzzer
// (Apple clang). It runs every corpus input, then N inputs made by mutating corpus inputs with a
// seeded RNG. It does not use coverage feedback, so it is a smoke test, not a substitute for the
// libFuzzer job in CI; under the asan preset it still checks the targets for memory errors and
// undefined behaviour on tens of thousands of malformed inputs.
//
//   fuzz_<target> [-runs=N] [-seed=S] CORPUS_DIR_OR_FILE...

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common.hpp"
#include "lob/rng.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

namespace {

using lob::Xoshiro256ss;

// Boundary values and format tokens, as in lob.dict.
constexpr std::array<std::string_view, 30> kTokens{"0",
                                                   "1",
                                                   "-1",
                                                   "2147483647",
                                                   "4294967295",
                                                   "4294967296",
                                                   "9223372036854775807",
                                                   "-9223372036854775808",
                                                   "9223372036854775808",
                                                   "18446744073709551615",
                                                   "18446744073709551616",
                                                   "NEW",
                                                   "CXL",
                                                   "RED",
                                                   "RPL",
                                                   "B",
                                                   "S",
                                                   "LMT",
                                                   "MKT",
                                                   "GTC",
                                                   "IOC",
                                                   "MARK",
                                                   "ORDER",
                                                   "#end",
                                                   "0x0000000000000000",
                                                   "0xffffffffffffffff",
                                                   ",",
                                                   "\n",
                                                   "\r\n",
                                                   ",,"};
constexpr std::array<char, 10> kBytes{'\0', '\n', '\r', ',', '-', '0', '9', '#', 'x', '\xff'};

std::size_t below(Xoshiro256ss& rng, std::size_t n) {
  return n == 0 ? 0 : static_cast<std::size_t>(lob::uniform_below(rng, n));
}

void mutate(std::string& s, const std::vector<std::string>& corpus, Xoshiro256ss& rng) {
  const std::size_t pos = below(rng, s.size() + 1);
  switch (below(rng, 8)) {
    case 0: {  // flip one bit
      if (s.empty()) break;
      char& c = s[below(rng, s.size())];
      c = static_cast<char>(c ^ (1 << below(rng, 8)));
      break;
    }
    case 1:  // overwrite a byte
      if (!s.empty()) s[below(rng, s.size())] = kBytes[below(rng, kBytes.size())];
      break;
    case 2:  // insert a byte
      s.insert(pos, 1, kBytes[below(rng, kBytes.size())]);
      break;
    case 3:  // delete a short range
      if (pos < s.size()) s.erase(pos, 1 + below(rng, 16));
      break;
    case 4:  // duplicate a range
      if (pos < s.size()) s.insert(pos, s.substr(pos, 1 + below(rng, 64)));
      break;
    case 5:  // insert a token
      s.insert(pos, kTokens[below(rng, kTokens.size())]);
      break;
    case 6: {  // replace the number at or after pos with a token
      const std::size_t first = s.find_first_of("0123456789", pos);
      if (first == std::string::npos) break;
      const std::size_t last = s.find_first_not_of("0123456789", first);
      s.replace(first, (last == std::string::npos ? s.size() : last) - first,
                kTokens[below(rng, 11)]);
      break;
    }
    default: {  // splice: this input's prefix, another input's suffix
      const std::string& other = corpus[below(rng, corpus.size())];
      s = s.substr(0, pos) + other.substr(below(rng, other.size() + 1));
      break;
    }
  }
  if (s.size() > lob::fuzz::kMaxInput) s.resize(lob::fuzz::kMaxInput);
}

void run(const std::string& input) {
  (void)LLVMFuzzerTestOneInput(reinterpret_cast<const std::uint8_t*>(input.data()), input.size());
}

void add_file(const std::filesystem::path& path, std::vector<std::string>& corpus) {
  std::ifstream in(path, std::ios::binary);
  corpus.emplace_back(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

int main(int argc, char** argv) {
  std::uint64_t runs = 10'000;
  std::uint64_t seed = 1;
  std::vector<std::string> corpus;
  for (const std::string_view arg : std::span(argv, static_cast<std::size_t>(argc)).subspan(1)) {
    if (arg.starts_with("-runs=")) {
      runs = std::stoull(std::string(arg.substr(6)));
    } else if (arg.starts_with("-seed=")) {
      seed = std::stoull(std::string(arg.substr(6)));
    } else if (std::filesystem::is_directory(arg)) {
      std::vector<std::filesystem::path> files;
      for (const auto& entry : std::filesystem::directory_iterator(arg)) {
        if (entry.is_regular_file()) files.push_back(entry.path());
      }
      std::ranges::sort(files);  // directory order is not portable
      for (const auto& file : files) add_file(file, corpus);
    } else {
      add_file(std::filesystem::path(arg), corpus);
    }
  }
  if (corpus.empty()) corpus.emplace_back();

  for (const std::string& input : corpus) run(input);
  Xoshiro256ss rng(seed);
  for (std::uint64_t i = 0; i < runs; ++i) {
    std::string input = corpus[below(rng, corpus.size())];
    const std::size_t mutations = 1 + below(rng, 4);
    for (std::size_t m = 0; m < mutations; ++m) mutate(input, corpus, rng);
    run(input);
  }
  std::printf("standalone fuzz: %zu corpus inputs, %llu mutated runs, seed %llu: no crash\n",
              corpus.size(), static_cast<unsigned long long>(runs),
              static_cast<unsigned long long>(seed));
  return 0;
}
