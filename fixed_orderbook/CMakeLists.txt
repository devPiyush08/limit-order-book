cmake_minimum_required(VERSION 3.16)
project(HFT_OrderBook LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(ENABLE_WERROR     "Treat compiler warnings as errors" OFF)
option(ENABLE_ASAN_UBSAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(ENABLE_TSAN       "Enable ThreadSanitizer" OFF)

if(ENABLE_ASAN_UBSAN AND ENABLE_TSAN)
    message(FATAL_ERROR "ENABLE_ASAN_UBSAN and ENABLE_TSAN are mutually exclusive. Enable only one.")
endif()

find_package(Threads REQUIRED)

set(LOB_WARNINGS -Wall -Wextra -Wpedantic)
if(ENABLE_WERROR)
    list(APPEND LOB_WARNINGS -Werror)
endif()

set(LOB_SANITIZER_FLAGS "")
if(ENABLE_ASAN_UBSAN)
    set(LOB_SANITIZER_FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer -O1 -g)
elseif(ENABLE_TSAN)
    set(LOB_SANITIZER_FLAGS -fsanitize=thread -fno-omit-frame-pointer -O1 -g)
endif()

# ── Main binary ───────────────────────────────────────────────────────────────
add_executable(orderbook src/main.cpp)
target_include_directories(orderbook PRIVATE include)
target_compile_options(orderbook PRIVATE ${LOB_WARNINGS} ${LOB_SANITIZER_FLAGS})
if(NOT ENABLE_ASAN_UBSAN AND NOT ENABLE_TSAN)
    target_compile_options(orderbook PRIVATE $<$<CONFIG:Release>:-O3 -march=native>)
endif()
target_link_options(orderbook PRIVATE ${LOB_SANITIZER_FLAGS})
target_link_libraries(orderbook PRIVATE Threads::Threads)

# ── Tests ─────────────────────────────────────────────────────────────────────
add_executable(tests tests/test_orderbook.cpp)
target_include_directories(tests PRIVATE include)
target_compile_options(tests PRIVATE ${LOB_WARNINGS} ${LOB_SANITIZER_FLAGS})
if(NOT ENABLE_ASAN_UBSAN AND NOT ENABLE_TSAN)
    target_compile_options(tests PRIVATE $<$<CONFIG:Release>:-O2>)
endif()
target_link_options(tests PRIVATE ${LOB_SANITIZER_FLAGS})
target_link_libraries(tests PRIVATE Threads::Threads)

# ── Differential Fuzzing Oracle ───────────────────────────────────────────────
add_executable(test_differential tests/test_differential.cpp)
target_include_directories(test_differential PRIVATE include)
target_compile_options(test_differential PRIVATE ${LOB_WARNINGS} ${LOB_SANITIZER_FLAGS})
if(NOT ENABLE_ASAN_UBSAN AND NOT ENABLE_TSAN)
    target_compile_options(test_differential PRIVATE $<$<CONFIG:Release>:-O2>)
endif()
target_link_options(test_differential PRIVATE ${LOB_SANITIZER_FLAGS})
target_link_libraries(test_differential PRIVATE Threads::Threads)

# ── Baseline Benchmark ────────────────────────────────────────────────────────
add_executable(bench_orderbook bench/bench_orderbook.cpp)
target_include_directories(bench_orderbook PRIVATE include)
target_compile_options(bench_orderbook PRIVATE ${LOB_WARNINGS} ${LOB_SANITIZER_FLAGS})
if(NOT ENABLE_ASAN_UBSAN AND NOT ENABLE_TSAN)
    target_compile_options(bench_orderbook PRIVATE $<$<CONFIG:Release>:-O3 -march=native>)
endif()
target_link_options(bench_orderbook PRIVATE ${LOB_SANITIZER_FLAGS})
target_link_libraries(bench_orderbook PRIVATE Threads::Threads)

message(STATUS "Build type:        ${CMAKE_BUILD_TYPE}")
message(STATUS "C++ standard:      ${CMAKE_CXX_STANDARD}")
message(STATUS "ENABLE_WERROR:     ${ENABLE_WERROR}")
message(STATUS "ENABLE_ASAN_UBSAN: ${ENABLE_ASAN_UBSAN}")
message(STATUS "ENABLE_TSAN:       ${ENABLE_TSAN}")
