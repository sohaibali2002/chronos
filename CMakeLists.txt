# CHRONOS -- CMake build
# =======================
#
# Baselines: C++20, CMake >= 3.20, no third-party dependencies in the core.
#
# Targets
#   chronos        static library: everything except the executable entry points
#   chronos_cli    the `chronos` command-line tool
#   chronos_tests  unit and property tests (own harness, no gtest dependency)
#   chronos_bench  micro-benchmarks, built only when CHRONOS_BUILD_BENCH=ON
#
# The core deliberately has no dependency so that an application can link it
# into a latency-sensitive process without dragging in a runtime. Adapters,
# benchmarks and tests may add their own.

cmake_minimum_required(VERSION 3.20)

project(
  chronos
  VERSION 0.1.0
  DESCRIPTION "Causal execution verification and counterfactual performance framework"
  LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(CHRONOS_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)
option(CHRONOS_BUILD_TESTS "Build the test suite" ON)
option(CHRONOS_BUILD_BENCH "Build micro-benchmarks" OFF)
option(CHRONOS_SANITIZE "Build with address+undefined sanitizers" OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Wold-style-cast
                      -Wcast-align -Wunused -Woverloaded-virtual -Wconversion -Wsign-conversion)
  if(CHRONOS_WARNINGS_AS_ERRORS)
    add_compile_options(-Werror)
  endif()
  if(CHRONOS_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
  endif()
elseif(MSVC)
  add_compile_options(/W4 /permissive-)
  if(CHRONOS_WARNINGS_AS_ERRORS)
    add_compile_options(/WX)
  endif()
endif()

# --- core library ----------------------------------------------------------
file(GLOB_RECURSE CHRONOS_CORE_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")

add_library(chronos STATIC ${CHRONOS_CORE_SOURCES})
add_library(chronos::chronos ALIAS chronos)
target_include_directories(chronos PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
set_target_properties(chronos PROPERTIES POSITION_INDEPENDENT_CODE ON)

# --- command-line tool -----------------------------------------------------
add_executable(chronos_cli "${CMAKE_CURRENT_SOURCE_DIR}/apps/chronos/main.cpp")
target_link_libraries(chronos_cli PRIVATE chronos)
set_target_properties(chronos_cli PROPERTIES OUTPUT_NAME chronos)

# --- examples --------------------------------------------------------------
# A complete, runnable embedding of the library; the docs quote its output.
add_executable(chronos_example "${CMAKE_CURRENT_SOURCE_DIR}/examples/capture_example.cpp")
target_link_libraries(chronos_example PRIVATE chronos)

# --- tests -----------------------------------------------------------------
if(CHRONOS_BUILD_TESTS)
  enable_testing()
  file(GLOB_RECURSE CHRONOS_TEST_SOURCES CONFIGURE_DEPENDS
       "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp")
  add_executable(chronos_tests ${CHRONOS_TEST_SOURCES})
  target_link_libraries(chronos_tests PRIVATE chronos)
  target_include_directories(chronos_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
  add_test(NAME chronos_tests COMMAND chronos_tests)
endif()

# --- benchmarks ------------------------------------------------------------
if(CHRONOS_BUILD_BENCH)
  file(GLOB_RECURSE CHRONOS_BENCH_SOURCES CONFIGURE_DEPENDS
       "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/*.cpp")
  add_executable(chronos_bench ${CHRONOS_BENCH_SOURCES})
  target_link_libraries(chronos_bench PRIVATE chronos)
  target_include_directories(chronos_bench PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
endif()
