cmake_minimum_required(VERSION 3.25)
project(
  orderbook_lab
  VERSION 0.1.0
  DESCRIPTION "Deterministic C++20 limit order book and trading simulator"
  LANGUAGES CXX)

if(PROJECT_SOURCE_DIR STREQUAL PROJECT_BINARY_DIR)
  message(FATAL_ERROR "In-source builds are not allowed. Use a preset: cmake --preset debug")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(LOB_BUILD_TESTS "Build the test suite" ON)
option(LOB_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)
option(LOB_SANITIZE "Build everything with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(LOB_FUZZ "Build the fuzz targets with libFuzzer (clang only; use the fuzz preset)" OFF)

# Determinism (docs/semantics.md section 10): never fuse a*b+c into one FMA instruction, so
# any floating-point code produces the same bits on arm64 (macOS) and x86-64 (Linux CI).
add_compile_options(-ffp-contract=off)

include(cmake/CompilerWarnings.cmake)
include(cmake/Sanitizers.cmake)

# libFuzzer needs coverage instrumentation in everything the targets link, the library included.
if(LOB_FUZZ)
  add_compile_options(-fsanitize=fuzzer-no-link)
endif()

add_library(
  lob_core
  src/common/canonical.cpp
  src/common/codec.cpp
  src/common/config.cpp
  src/common/journal.cpp
  src/common/snapshot.cpp
  src/common/snapshot_io.cpp
  src/common/text_io.cpp
  src/common/validation.cpp
  src/pooled/engine.cpp
  src/reference/book.cpp
  src/sim/config.cpp
  src/sim/config_json.cpp
  src/sim/feed.cpp
  src/sim/generator.cpp
  src/sim/ledger.cpp
  src/sim/risk.cpp
  src/sim/scheduler.cpp
  src/sim/simulator.cpp
  src/sim/strategy.cpp
  src/tools/differential.cpp
  src/tools/replay.cpp)
add_library(lob::core ALIAS lob_core)
target_include_directories(lob_core PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_compile_features(lob_core PUBLIC cxx_std_20)
lob_set_project_warnings(lob_core)

foreach(tool lob_replay lob_recover lob_diff lob_simulate)
  add_executable(${tool} tools/${tool}.cpp)
  target_link_libraries(${tool} PRIVATE lob::core)
  lob_set_project_warnings(${tool})
endforeach()

# The simulator's artifacts name the source they came from. Read once, at configure time.
execute_process(
  COMMAND git rev-parse --short=12 HEAD
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
  OUTPUT_VARIABLE LOB_SOURCE_REVISION
  OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT LOB_SOURCE_REVISION)
  set(LOB_SOURCE_REVISION "unknown")
endif()
target_compile_definitions(lob_simulate PRIVATE LOB_SOURCE_REVISION="${LOB_SOURCE_REVISION}")

if(LOB_BUILD_TESTS)
  enable_testing()
  include(cmake/Dependencies.cmake)
  lob_fetch_googletest()
  add_subdirectory(tests)
endif()
if(LOB_BUILD_TESTS OR LOB_FUZZ)
  add_subdirectory(fuzz)
endif()

# Keep replacement operator new out of measured timings.
foreach(target lob_bench lob_memory)
  add_executable(${target} benchmarks/matching.cpp)
  target_link_libraries(${target} PRIVATE lob::core)
  lob_set_project_warnings(${target})
endforeach()
target_sources(lob_memory PRIVATE tests/support/alloc_counter.cpp)
target_include_directories(lob_memory PRIVATE tests)
target_compile_definitions(lob_memory PRIVATE LOB_COUNT_ALLOCATIONS)
