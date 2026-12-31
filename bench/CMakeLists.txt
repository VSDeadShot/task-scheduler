# Benchmark numbers are only worth reading from an optimised, uninstrumented
# build, so anything else is refused here rather than measured by mistake.
if(NOT TSCHED_SANITIZER STREQUAL "")
  message(FATAL_ERROR "TSCHED_BUILD_BENCH can't be combined with TSCHED_SANITIZER ('${TSCHED_SANITIZER}')")
endif()
if(NOT CMAKE_BUILD_TYPE STREQUAL "Release")
  message(FATAL_ERROR "TSCHED_BUILD_BENCH needs CMAKE_BUILD_TYPE=Release; got '${CMAKE_BUILD_TYPE}'")
endif()

include(FetchContent)
FetchContent_Declare(googlebenchmark
  URL https://github.com/google/benchmark/archive/refs/tags/v1.10.0.tar.gz
  URL_HASH SHA256=acc5c7c0fbed855c4aaa2d7c3c36fb82b0c15c28f4e151e3f679c2fc0aa404af
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googlebenchmark)

# Deliberately not registered with ctest: a benchmark is run by hand, on a quiet
# machine. main.cpp replaces benchmark_main (see there for why).
add_executable(tsched_bench main.cpp tiny_tasks_bench.cpp uneven_tasks_bench.cpp fork_join_bench.cpp)
target_link_libraries(tsched_bench PRIVATE tsched::tsched benchmark::benchmark tsched_warnings)
