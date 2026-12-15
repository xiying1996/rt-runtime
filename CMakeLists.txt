cmake_minimum_required(VERSION 3.20)
project(rt_runtime LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

find_package(Threads REQUIRED)

add_library(rt_clock STATIC src/rt_clock.cpp)
target_include_directories(rt_clock PUBLIC include)
target_compile_options(rt_clock PRIVATE -Wall -Wextra -Wpedantic)

# 基准
add_executable(bench_ring src/bench_ring.cpp)
target_link_libraries(bench_ring PRIVATE rt_clock Threads::Threads)
target_compile_options(bench_ring PRIVATE -O3 -Wall -Wextra -Wpedantic)

add_executable(bench_async src/bench_async.cpp)
target_link_libraries(bench_async PRIVATE Threads::Threads)
target_compile_options(bench_async PRIVATE -O3 -Wall -Wextra -Wpedantic)

# 测试
add_executable(test_spsc test/test_spsc.cpp)
target_include_directories(test_spsc PRIVATE include)
target_link_libraries(test_spsc PRIVATE Threads::Threads)
target_compile_options(test_spsc PRIVATE -O2 -Wall -Wextra -Wpedantic)

enable_testing()
add_test(NAME spsc_invariants COMMAND test_spsc)
add_test(NAME async_properties
         COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test/test_bench_async.py)
