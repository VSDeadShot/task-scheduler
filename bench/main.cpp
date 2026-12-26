#include "bench_support.hpp"

#include <benchmark/benchmark.h>

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <vector>

// Used instead of Google Benchmark's own main, which returns 0 even when a
// benchmark called SkipWithError(), and whose median and CV silently leave the
// failed repetitions out. Here any failure makes the whole run exit 1.
int main(int argc, char** argv) {
    benchmark::MaybeReenterWithoutASLR(argc, argv);

    // Repetitions of all the benchmarks are shuffled together by default, so a
    // spell of outside load is spread over every configuration instead of
    // landing on all the repetitions of one. Placed before the caller's own
    // arguments, so passing the flag again overrides it.
    char interleave[] = "--benchmark_enable_random_interleaving=true";
    std::vector<char*> args(argv, argv + argc);
    args.insert(args.begin() + 1, interleave);
    int arg_count = static_cast<int>(args.size());
    args.push_back(nullptr);

    benchmark::Initialize(&arg_count, args.data());
    if (benchmark::ReportUnrecognizedArguments(arg_count, args.data())) {
        return 1;
    }
    const std::size_t matched = benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();

    if (tsched_bench::workers_left_running) {
        // A batch timed out and its pool was leaked with its workers alive (see
        // abandon()). Returning from main would run static destructors and
        // atexit handlers alongside them, so leave without any of that:
        // _Exit() ends every thread at once. It doesn't flush, so do that first.
        // A --benchmark_out file was already closed by RunSpecifiedBenchmarks().
        std::cout.flush();
        std::cerr.flush();
        std::fflush(nullptr);
        std::_Exit(1);
    }
    if (matched == 0) {
        std::cerr << "tsched_bench: no benchmark ran\n";
        return 1;
    }
    return tsched_bench::run_failed ? 1 : 0;
}
