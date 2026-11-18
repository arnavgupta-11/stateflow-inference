cmake_minimum_required(VERSION 3.20)
project(stateflow VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(STATEFLOW_BUILD_TESTS "Build the C++ test suite" ON)
option(STATEFLOW_FETCH_GTEST "Download GoogleTest with FetchContent if it is not installed" ON)
option(STATEFLOW_WITH_SQLITE "Enable the SQLite event journal when SQLite3 is available" ON)
option(STATEFLOW_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
set(STATEFLOW_SANITIZE "" CACHE STRING "Sanitizers to enable: address;undefined or thread")

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

add_library(stateflow_warnings INTERFACE)
if(MSVC)
  target_compile_options(stateflow_warnings INTERFACE /W4)
else()
  target_compile_options(stateflow_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor
                                                       -Wno-unused-parameter)
  if(STATEFLOW_WARNINGS_AS_ERRORS)
    target_compile_options(stateflow_warnings INTERFACE -Werror)
  endif()
endif()

if(STATEFLOW_SANITIZE)
  string(REPLACE ";" "," _san "${STATEFLOW_SANITIZE}")
  message(STATUS "StateFlow: sanitizers enabled: ${_san}")
  add_compile_options(-fsanitize=${_san} -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=${_san})
endif()

add_library(stateflow_core STATIC
  src/core/types.cpp
  src/core/hash.cpp
  src/core/json.cpp
  src/metadata/model_fingerprint.cpp
  src/metadata/block.cpp
  src/tiers/storage_tier.cpp
  src/cache/policy.cpp
  src/cache/cache_manager.cpp
  src/index/cache_index.cpp
  src/telemetry/event.cpp
  src/telemetry/metrics.cpp
  src/telemetry/report.cpp
  src/transfer/transfer_engine.cpp
  src/scheduler/cost_model.cpp
  src/scheduler/scheduler.cpp
  src/workers/request.cpp
  src/simulation/trace.cpp
  src/simulation/workload.cpp
  src/simulation/config.cpp
  src/simulation/simulator.cpp
  src/simulation/tier_benchmark.cpp
)
add_library(stateflow::core ALIAS stateflow_core)
target_include_directories(stateflow_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(stateflow_core PUBLIC Threads::Threads PRIVATE stateflow_warnings)
target_compile_definitions(stateflow_core PUBLIC STATEFLOW_VERSION="${PROJECT_VERSION}")

if(STATEFLOW_WITH_SQLITE)
  find_package(SQLite3 QUIET)
  if(SQLite3_FOUND)
    target_link_libraries(stateflow_core PRIVATE SQLite::SQLite3)
    target_compile_definitions(stateflow_core PUBLIC STATEFLOW_HAVE_SQLITE=1)
    message(STATUS "StateFlow: SQLite event journal enabled")
  else()
    message(STATUS "StateFlow: SQLite not found; event journal uses JSON lines")
  endif()
endif()

add_executable(stateflow src/cli/main.cpp)
target_link_libraries(stateflow PRIVATE stateflow_core stateflow_warnings)

if(STATEFLOW_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

install(TARGETS stateflow RUNTIME DESTINATION bin)
