# Parser fuzz targets (gate A5). With LOB_FUZZ=ON (clang with libFuzzer; the `fuzz` preset in
# CI) they link libFuzzer's coverage-guided driver. Otherwise they link standalone_main.cpp, a
# deterministic mutation driver, and run as ctest smoke tests (under ASan + UBSan in the asan
# preset), so Apple clang, which ships no libFuzzer, still exercises them.

foreach(target commands codec sim_config)
  if(LOB_FUZZ)
    add_executable(fuzz_${target} ${target}.cpp)
    target_link_options(fuzz_${target} PRIVATE -fsanitize=fuzzer)
  else()
    add_executable(fuzz_${target} ${target}.cpp standalone_main.cpp)
  endif()
  target_link_libraries(fuzz_${target} PRIVATE lob::core)
  lob_set_project_warnings(fuzz_${target})
endforeach()

if(NOT LOB_FUZZ AND LOB_BUILD_TESTS)
  add_test(NAME fuzz_commands_smoke
           COMMAND fuzz_commands -runs=20000 -seed=1 ${CMAKE_CURRENT_SOURCE_DIR}/corpus/commands
                   ${PROJECT_SOURCE_DIR}/fixtures/golden.csv)
  add_test(NAME fuzz_codec_smoke
           COMMAND fuzz_codec -runs=20000 -seed=1 ${CMAKE_CURRENT_SOURCE_DIR}/corpus/codec
                   ${PROJECT_SOURCE_DIR}/fixtures/expected_events.csv)
  add_test(NAME fuzz_sim_config_smoke
           COMMAND fuzz_sim_config -runs=20000 -seed=1 ${CMAKE_CURRENT_SOURCE_DIR}/corpus/sim_config
                   ${PROJECT_SOURCE_DIR}/configs/smoke.json ${PROJECT_SOURCE_DIR}/configs/demo.json)
endif()
