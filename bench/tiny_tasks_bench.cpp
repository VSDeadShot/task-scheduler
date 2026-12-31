// W1, tiny tasks: 100,000 tasks of about 1 us each, submitted by one thread
// outside the pool. The tasks are so short that this mostly measures what the
// pool itself costs, so losing to the plain loop is a legitimate result.
//
// What is timed: from the first submit() until the main thread has been woken by
// the last task finishing. Building and stopping the pool, and checking the
// results, are not.
//
// What finish detection adds to that: one atomic decrement per task, on a cache
// line all workers share, and one mutex lock, notify and wake-up per batch. It
// is the same code for every pool configuration, but the decrement costs more
// the more workers contend for it. The plain loop does none of it.
//
// Reading the numbers:
// - The reference machine is an Intel Core Ultra 7 256V: 4 P-cores and 4
//   low-power E-cores, no hyper-threading, running under WSL2, which shows them
//   as 8 equal CPUs and decides where threads run. Workers 5 to 8 can only add
//   slower cores, and 8 workers plus the submitting thread are 9 threads on 8
//   CPUs. Flat scaling past 4 workers is therefore not evidence of a pool bug.
// - With one worker, stealing on and off should behave the same (nobody to steal
//   from, one thread to wake), so the gap between those two is noise. A gap
//   between stealing on and off elsewhere counts as a finding only if it is
//   larger than that one-worker gap and larger than the spread of both
//   configurations being compared. Spread means the interquartile range of the
//   repetitions, so one slow repetition can't hide a finding. Report the minimum
//   and maximum next to it, so that repetition stays visible. The console shows
//   none of these; take them from the repetitions in the --benchmark_out file.

#include "bench_support.hpp"

#include "tsched/thread_pool.hpp"

#include <benchmark/benchmark.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace {

using namespace std::chrono_literals;

constexpr std::size_t kTasks = 100'000;
constexpr int kRounds = 850;  // about 1 us on the reference machine
constexpr int kBatchesPerRepetition = 5;
constexpr int kRepetitions = 10;
// A batch normally takes well under a second.
constexpr auto kBatchLimit = 30s;

// The same fixed amount of integer work for every index. Each round needs the
// one before it, so it can't be vectorised or skipped. Never inlined, so the
// plain loop and the pool run the same machine code.
[[gnu::noinline]] std::uint64_t tiny_task(std::uint64_t index) {
    std::uint64_t x = index + 1;
    for (int round = 0; round < kRounds; ++round) {
        x *= 0x9E3779B97F4A7C15u;
        x ^= x >> 29;
    }
    return x;
}

// Wraps around, which is fine: the sum doesn't depend on the order of the tasks.
std::uint64_t plain_loop_total() {
    std::uint64_t total = 0;
    for (std::size_t index = 0; index < kTasks; ++index) {
        total += tiny_task(index);
    }
    return total;
}

std::uint64_t expected_total() {
    static const std::uint64_t total = plain_loop_total();
    return total;
}

void W1_TinySingleThread(benchmark::State& state) {
    if (tsched_bench::skip_after_failure(state)) {
        return;
    }
    const std::uint64_t expected = expected_total();
    for (auto _ : state) {
        const std::uint64_t total = plain_loop_total();
        if (total != expected) {
            tsched_bench::fail(state, "the plain loop gave two different totals");
            break;
        }
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(kTasks));
}

// Arguments: number of workers, and stealing (0 or 1).
void W1_TinyPool(benchmark::State& state) {
    if (tsched_bench::skip_after_failure(state)) {
        return;
    }
    const std::uint64_t expected = expected_total();
    // The batch is declared first so that the pool is destroyed first.
    auto batch = std::make_unique<tsched_bench::Batch>(kTasks);
    auto pool = std::make_unique<tsched::ThreadPool>(static_cast<std::size_t>(state.range(0)),
                                                     tsched::ThreadPool::Hooks{},
                                                     tsched::PoolOptions{.stealing = state.range(1) != 0});
    for (auto _ : state) {
        state.PauseTiming();
        batch->countdown.reset(kTasks);
        const auto deadline = std::chrono::steady_clock::now() + kBatchLimit;
        state.ResumeTiming();

        for (std::size_t index = 0; index < kTasks; ++index) {
            batch->futures[index] = pool->submit([countdown = &batch->countdown, index] {
                const std::uint64_t result = tiny_task(index);
                countdown->done();
                return result;
            });
        }
        const bool finished = batch->countdown.wait_until(deadline);

        state.PauseTiming();
        const tsched_bench::BatchCheck check = tsched_bench::check_batch(*batch, finished, deadline, expected);
        if (!check.problem.empty()) {
            tsched_bench::fail(state, "workers:" + std::to_string(state.range(0)) +
                                          " stealing:" + std::to_string(state.range(1)) + ": " + check.problem);
            if (!check.all_done) {
                tsched_bench::abandon(std::move(pool), std::move(batch));
            }
            break;
        }
        state.ResumeTiming();
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(kTasks));
}

// Fixed counts, so every run does the same work. Process CPU time covers every
// thread, so it also shows CPU the workers burn without finishing more tasks.
void common_settings(benchmark::Benchmark* bench) {
    bench->Iterations(kBatchesPerRepetition)
        ->Repetitions(kRepetitions)
        ->DisplayAggregatesOnly()
        ->MeasureProcessCPUTime()
        ->UseRealTime()
        ->Unit(benchmark::kMillisecond);
}

BENCHMARK(W1_TinySingleThread)->Apply(common_settings);
BENCHMARK(W1_TinyPool)
    ->ArgNames({"workers", "stealing"})
    ->ArgsProduct({{1, 2, 4, 8}, {0, 1}})
    ->Apply(common_settings);

}  // namespace
