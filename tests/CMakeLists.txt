# Test suite. Uses an installed GoogleTest if present, otherwise downloads it
# (STATEFLOW_FETCH_GTEST=ON, the default and what CI uses). Fully offline
# builds fall back to a small GoogleTest-compatible harness in support/minitest.

find_package(GTest QUIET)
if(GTest_FOUND)
  set(STATEFLOW_GTEST_MAIN GTest::gtest_main)
  message(STATUS "StateFlow tests: using installed GoogleTest")
elseif(STATEFLOW_FETCH_GTEST)
  include(FetchContent)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.tar.gz
    URL_HASH SHA256=8ad598c73ad796e0d8280b082cebd82a630d73e73cd3c70057938a6501bba5d7
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
  set(STATEFLOW_GTEST_MAIN GTest::gtest_main)
  message(STATUS "StateFlow tests: using downloaded GoogleTest v1.14.0")
else()
  add_library(stateflow_minitest_main STATIC support/minitest/minitest_main.cpp)
  target_include_directories(stateflow_minitest_main PUBLIC support/minitest)
  target_compile_features(stateflow_minitest_main PUBLIC cxx_std_20)
  set(STATEFLOW_GTEST_MAIN stateflow_minitest_main)
  message(STATUS "StateFlow tests: GoogleTest unavailable; using the bundled minitest fallback")
endif()

function(stateflow_test name)
  add_executable(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE stateflow_core ${STATEFLOW_GTEST_MAIN} Threads::Threads)
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES TIMEOUT 600)
endfunction()

stateflow_test(stateflow_unit_tests
  unit/test_hash.cpp
  unit/test_json.cpp
  unit/test_fingerprint_block.cpp
  unit/test_storage_tier.cpp
  unit/test_policy.cpp
  unit/test_cache_manager.cpp
  unit/test_cache_index.cpp
  unit/test_scheduler.cpp
  unit/test_cost_model.cpp
  unit/test_workload.cpp
  unit/test_config.cpp
  unit/test_metrics.cpp
  unit/test_event_journal.cpp
)

stateflow_test(stateflow_integration_tests
  integration/test_scenarios.cpp
  integration/test_simulator.cpp
)

stateflow_test(stateflow_concurrency_tests
  concurrency/test_concurrency.cpp
)

# CLI smoke tests against the shipped example configurations.
set(_cfg ${PROJECT_SOURCE_DIR}/configs)
add_test(NAME cli_validate_shared_prefix COMMAND stateflow validate ${_cfg}/shared_prefix.json)
add_test(NAME cli_validate_all COMMAND ${CMAKE_COMMAND} -DSTATEFLOW=$<TARGET_FILE:stateflow>
         -DCONFIG_DIR=${_cfg} -P ${CMAKE_CURRENT_SOURCE_DIR}/validate_all.cmake)
add_test(NAME cli_invalid_config_rejected COMMAND stateflow validate ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/invalid_config.json)
set_tests_properties(cli_invalid_config_rejected PROPERTIES WILL_FAIL TRUE)
add_test(NAME cli_simulate_small COMMAND stateflow simulate ${_cfg}/shared_prefix.json
         --set workload.request_count=200 --quiet)
add_test(NAME cli_replay_fixture COMMAND stateflow replay ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tiny_trace.jsonl --quiet)
