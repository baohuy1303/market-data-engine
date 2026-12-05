cmake_minimum_required(VERSION 3.20)
project(market_data_engine LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Release by default: every benchmark number comes from an optimized build.
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -pedantic)

# ThreadSanitizer build, to check the queues and the pipeline for data races. Use a separate
# build directory: cmake -S . -B build-tsan -DMDE_TSAN=ON
option(MDE_TSAN "Build with ThreadSanitizer" OFF)
if(MDE_TSAN)
  add_compile_options(-fsanitize=thread -g -O1)
  add_link_options(-fsanitize=thread)
endif()

find_package(Threads REQUIRED)

add_library(mde src/order_book.cpp)
target_include_directories(mde PUBLIC include)
target_link_libraries(mde PUBLIC Threads::Threads)

foreach(tool itch_gen itch_stats itch_replay naive_replay mold_pub mold_recv queue_bench pipe_bench)
  add_executable(${tool} tools/${tool}.cpp)
  target_link_libraries(${tool} PRIVATE mde)
endforeach()

enable_testing()
find_package(GTest QUIET)
if(NOT GTest_FOUND)
  include(FetchContent)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip)
  FetchContent_MakeAvailable(googletest)
endif()

add_executable(mde_tests
  tests/test_byteorder.cpp
  tests/test_itch.cpp
  tests/test_order_book.cpp
  tests/test_order_index.cpp
  tests/test_price_levels.cpp
  tests/test_moldudp64.cpp
  tests/test_spsc_queue.cpp
  tests/test_latency_histogram.cpp
  tests/test_pipeline.cpp)
target_link_libraries(mde_tests PRIVATE mde GTest::gtest_main)
include(GoogleTest)
# Discovery runs the test binary during the build. Skip it for ThreadSanitizer builds, so a
# sanitizer that can't start on this kernel shows its error when you run the tests instead.
if(NOT MDE_TSAN)
  gtest_discover_tests(mde_tests)
endif()
