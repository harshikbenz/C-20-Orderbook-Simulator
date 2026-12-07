add_executable(
  lob_tests
  unit/test_types.cpp
  unit/test_hash.cpp
  unit/test_rng.cpp
  unit/test_config.cpp
  unit/test_codec.cpp
  golden/test_golden_fixture.cpp)
target_link_libraries(lob_tests PRIVATE lob::core GTest::gtest_main)
target_compile_definitions(lob_tests PRIVATE LOB_FIXTURES_DIR="${PROJECT_SOURCE_DIR}/fixtures")
lob_set_project_warnings(lob_tests)

include(GoogleTest)
gtest_discover_tests(lob_tests DISCOVERY_MODE PRE_TEST)

# The canonical encoding is implemented twice (C++ and Python); this checks they agree.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME canonical_hash_python_crosscheck
           COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/scripts/canonical_hash.py --check
                   ${PROJECT_SOURCE_DIR}/fixtures)
else()
  message(WARNING "python3 not found: skipping canonical_hash_python_crosscheck")
endif()
