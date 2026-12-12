add_executable(
  lob_tests
  unit/test_types.cpp
  unit/test_hash.cpp
  unit/test_rng.cpp
  unit/test_config.cpp
  unit/test_codec.cpp
  unit/test_journal.cpp
  unit/test_snapshot_io.cpp
  unit/test_pooled_parts.cpp
  unit/test_level_stores.cpp
  golden/test_golden_fixture.cpp
  golden/test_golden_engine.cpp
  differential/test_differential.cpp
  engine/test_lifecycle.cpp
  engine/test_random_streams.cpp
  engine/test_restore.cpp
  engine/test_extremes.cpp
  tools/test_replay.cpp
  tools/test_recover.cpp
  sim/test_feed.cpp
  sim/test_ledger_risk.cpp
  sim/test_simulator.cpp
  sim/test_config_json.cpp)
target_link_libraries(lob_tests PRIVATE lob::core GTest::gtest_main)
target_include_directories(lob_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(lob_tests PRIVATE LOB_FIXTURES_DIR="${PROJECT_SOURCE_DIR}/fixtures"
                                            LOB_CONFIGS_DIR="${PROJECT_SOURCE_DIR}/configs")
lob_set_project_warnings(lob_tests)

# Gate LOB-A11 in its own executable: support/alloc_counter.cpp replaces the global operator new,
# which would otherwise count allocations made by every other test in the process.
add_executable(lob_alloc_tests alloc/test_allocations.cpp support/alloc_counter.cpp)
target_link_libraries(lob_alloc_tests PRIVATE lob::core GTest::gtest_main)
target_include_directories(lob_alloc_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
lob_set_project_warnings(lob_alloc_tests)

include(GoogleTest)
gtest_discover_tests(lob_tests DISCOVERY_MODE PRE_TEST)
gtest_discover_tests(lob_alloc_tests DISCOVERY_MODE PRE_TEST)

# The lob_replay executable end to end: the golden trace must match, with the pinned hashes.
add_test(NAME lob_replay_golden
         COMMAND lob_replay ${PROJECT_SOURCE_DIR}/fixtures/golden.csv --expect
                 ${PROJECT_SOURCE_DIR}/fixtures/expected_events.csv)
# PASS_REGULAR_EXPRESSION replaces the exit-code check, so the pattern includes the result line.
set_tests_properties(
  lob_replay_golden
  PROPERTIES PASS_REGULAR_EXPRESSION
             "events_hash +0x604429af083dd9ea\nstate_hash +0x57df9149cfe63eb2\nresult +ok")
add_test(NAME lob_replay_usage_error COMMAND lob_replay --bogus)
set_tests_properties(lob_replay_usage_error PROPERTIES WILL_FAIL TRUE)
# The same golden trace through the pooled engine.
add_test(NAME lob_replay_golden_pooled
         COMMAND lob_replay ${PROJECT_SOURCE_DIR}/fixtures/golden.csv --engine pooled
                 --check-invariants --expect ${PROJECT_SOURCE_DIR}/fixtures/expected_events.csv)
set_tests_properties(
  lob_replay_golden_pooled
  PROPERTIES PASS_REGULAR_EXPRESSION
             "events_hash +0x604429af083dd9ea\nstate_hash +0x57df9149cfe63eb2\nresult +ok")

# Gate LOB-A3: reference and pooled engines agree on results, events and snapshots after every
# command. The full gate (100 seeds x 10,000 commands) runs in Release; Debug and ASan builds run
# a smaller slice of the same streams.
add_test(NAME lob_diff_a3
         COMMAND lob_diff --seeds $<IF:$<CONFIG:Release>,100,12>
                 --commands $<IF:$<CONFIG:Release>,10000,2000>)
set_tests_properties(lob_diff_a3 PROPERTIES PASS_REGULAR_EXPRESSION "result +identical" TIMEOUT 900)
add_test(NAME lob_diff_usage_error COMMAND lob_diff --engine turbo)
set_tests_properties(lob_diff_usage_error PROPERTIES WILL_FAIL TRUE)

# The canonical encoding is implemented twice (C++ and Python); this checks they agree.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME canonical_hash_python_crosscheck
           COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/scripts/canonical_hash.py --check
                   ${PROJECT_SOURCE_DIR}/fixtures)
else()
  message(WARNING "python3 not found: skipping canonical_hash_python_crosscheck")
endif()

# The simulator end to end. Gate A10: the smoke configuration's pinned hash, on the default engine
# (the C++ test ShippedConfigs.SmokeRunIsPinnedOnEveryEngine checks all three).
add_test(NAME lob_simulate_smoke COMMAND lob_simulate --config ${PROJECT_SOURCE_DIR}/configs/smoke.json)
set_tests_properties(lob_simulate_smoke PROPERTIES PASS_REGULAR_EXPRESSION
                                                   "sim_hash +0x869d8ee251c60368")
add_test(NAME lob_simulate_usage_error COMMAND lob_simulate --bogus x)
set_tests_properties(lob_simulate_usage_error PROPERTIES WILL_FAIL TRUE)
# The artifacts: lob_recover rebuilds the run from journal.csv and must reproduce events.csv.
add_test(NAME lob_simulate_artifacts_recover
         COMMAND sh -c "\"$<TARGET_FILE:lob_simulate>\" --config \"${PROJECT_SOURCE_DIR}/configs/smoke.json\" --out \"${CMAKE_CURRENT_BINARY_DIR}/sim_smoke\" > /dev/null && \"$<TARGET_FILE:lob_recover>\" \"${CMAKE_CURRENT_BINARY_DIR}/sim_smoke/journal.csv\" --check-invariants --expect \"${CMAKE_CURRENT_BINARY_DIR}/sim_smoke/events.csv\"")
set_tests_properties(lob_simulate_artifacts_recover PROPERTIES PASS_REGULAR_EXPRESSION "result +ok")

if(Python3_FOUND)
  add_test(NAME phase5_matrix_and_viewer
           COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/tools/test_phase5.py
                   $<TARGET_FILE_DIR:lob_bench>)
  add_test(NAME phase5_invalid_depth COMMAND lob_bench steady 99 1 reference core 4000000)
  set_tests_properties(phase5_invalid_depth PROPERTIES WILL_FAIL TRUE)
endif()
