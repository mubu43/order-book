cmake_minimum_required(VERSION 3.16)
project(order_book CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Compiler flags
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -march=native -flto -DNDEBUG")
set(CMAKE_CXX_FLAGS_DEBUG "-g -O0 -fsanitize=address,undefined -fno-omit-frame-pointer")

# All headers are in include/
include_directories(${CMAKE_SOURCE_DIR}/include)

# Main demo/benchmark
add_executable(matching_engine_demo src/main.cpp)
target_link_libraries(matching_engine_demo PRIVATE pthread)

# Order generator tool
add_executable(order_generator tools/order_generator.cpp)
target_link_libraries(order_generator PRIVATE pthread)

# Replay/determinism test tool
add_executable(replay_test tools/replay_test.cpp)
target_link_libraries(replay_test PRIVATE pthread)

# Google Benchmark (optional)
find_package(benchmark QUIET)
if(benchmark_FOUND)
    add_executable(order_book_bench bench/order_book_bench.cpp)
    target_link_libraries(order_book_bench PRIVATE benchmark::benchmark pthread)
    message(STATUS "Google Benchmark found — building order_book_bench")
else()
    message(STATUS "Google Benchmark not found — skipping bench target")
endif()
