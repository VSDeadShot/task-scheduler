// W3, recursive fork-join: the main thread submits one root task, and every task
// above the leaves submits two more, down to leaves that do the work. So nearly
// all submissions come from the pool's own workers, unlike in W1 and W2.
//
// A tree with N leaves is 2N - 1 pool tasks, because the N - 1 tasks above the
// leaves are tasks too. So the pool's overhead per task is the extra time divided
// by 2N - 1, not by N. The plain loop does only the leaves' work, with no tree.
// Items per second counts leaves in both.
//
// No task ever waits for another. The pool doesn't run queued work while a task
// waits, so tasks that waited for their children's futures would sooner or later
// block every worker and deadlock it (see the non-goals in SPEC.md). Here a parent
// submits its children, stores their futures, counts itself done and returns,
// which frees its worker. Only the main thread waits, for the whole tree.
//
// Reading the numbers:
// - With stealing off, the whole tree runs on one worker whatever the pool's size:
//   a worker's own submissions go on its own deque, and nobody else may take them.
//   So that half of the comparison can't beat one worker, by construction.
// - The leaf size sets how much of the time is the pool's own cost. Leaves of 1 us
//   are there to show that cost, so losing to the plain loop is a legitimate
//   result; at 100 us it should hardly show.
// - Every task decrements the one shared completion counter. With 1 us leaves,
//   8 workers and stealing on, replacing it with padded per-worker counters
//   changed the time by 0.1 % (95 % interval -0.6 to 0.8 %), so contention for it
//   is not a visible part of the results.
//
// What is timed, the reference machine and when a gap between stealing on and off
// counts as a finding: see tiny_tasks_bench.cpp.

#include "bench_support.hpp"

#include "tsched/thread_pool.hpp"

#include <benchmark/benchmark.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <string>
#include <utility>

namespace {

using namespace std::chrono_literals;

constexpr int kBatchesPerRepetition = 5;
// A batch normally takes well under a second.
constexpr auto kBatchLimit = 30s;

// Nodes are numbered from 1, and node n's children are 2n and 2n + 1. So in a tree
// with N leaves (a power of two) the leaves are nodes N to 2N - 1.
struct Tree {
    std::size_t leaves;
    int rounds_per_leaf;

    std::size_t tasks() const { return 2 * leaves - 1; }
    std::uint64_t leaf_work(std::size_t node) const { return tsched_bench::spin_work(node, rounds_per_leaf); }
};

// Fewer leaves the longer each takes, so a batch stays between about 30 and 120 ms
// of leaf work.
Tree tree_for(std::int64_t leaf_us) {
    const std::size_t leaves = leaf_us == 1 ? 32768 : leaf_us == 10 ? 8192 : 1024;
    return Tree{leaves, static_cast<int>(leaf_us) * tsched_bench::kRoundsPerMicrosecond};
}

// Wraps around, which is fine: the sum doesn't depend on the order of the tasks.
std::uint64_t plain_loop_total(const Tree& tree) {
    std::uint64_t total = 0;
    for (std::size_t node = tree.leaves; node < 2 * tree.leaves; ++node) {
        total += tree.leaf_work(node);
    }
    return total;
}

std::uint64_t expected_total(std::int64_t leaf_us) {
    static std::map<std::int64_t, std::uint64_t> totals;  // main thread only
    const auto found = totals.find(leaf_us);
    if (found != totals.end()) {
        return found->second;
    }
    return totals[leaf_us] = plain_loop_total(tree_for(leaf_us));
}

std::uint64_t run_node(const Tree& tree, tsched::ThreadPool* pool, tsched_bench::Batch* batch, std::size_t node);

// Each future has one slot and one writer: the main thread for the root, and the
// parent for every other node. No task reads any of them.
void submit_node(const Tree& tree, tsched::ThreadPool* pool, tsched_bench::Batch* batch, std::size_t node) {
    batch->futures[node - 1] =
        pool->submit([tree, pool, batch, node] { return run_node(tree, pool, batch, node); });
}

// The body of every task. Only leaves return a value to add up.
std::uint64_t run_node(const Tree& tree, tsched::ThreadPool* pool, tsched_bench::Batch* batch, std::size_t node) {
    std::uint64_t result = 0;
    if (node >= tree.leaves) {
        result = tree.leaf_work(node);
    } else {
        try {
            submit_node(tree, pool, batch, 2 * node);
            submit_node(tree, pool, batch, 2 * node + 1);
        } catch (...) {
            // The missing subtree would never be counted down, so the batch can't
            // finish: say so now instead of letting the main thread time out.
            batch->countdown.give_up(std::current_exception());
            return 0;
        }
    }
    // Last, and after both children's futures are stored: that order is what lets
    // the main thread read every slot once the countdown is over (see Countdown).
    batch->countdown.done();
    return result;
}

// Argument: leaf size in us.
void W3_ForkJoinSingleThread(benchmark::State& state) {
    if (tsched_bench::skip_after_failure(state)) {
        return;
    }
    const Tree tree = tree_for(state.range(0));
    const std::uint64_t expected = expected_total(state.range(0));
    for (auto _ : state) {
        const std::uint64_t total = plain_loop_total(tree);
        if (total != expected) {
            tsched_bench::fail(state, "the plain loop gave two different totals");
            break;
        }
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(tree.leaves));
}

// Arguments: leaf size in us, number of workers, and stealing (0 or 1).
void W3_ForkJoinPool(benchmark::State& state) {
    if (tsched_bench::skip_after_failure(state)) {
        return;
    }
    const Tree tree = tree_for(state.range(0));
    const std::uint64_t expected = expected_total(state.range(0));
    const std::string setup = "leaf_us:" + std::to_string(state.range(0)) +
                              " workers:" + std::to_string(state.range(1)) +
                              " stealing:" + std::to_string(state.range(2)) + ": ";
    // The batch is declared first so that the pool is destroyed first.
    auto batch = std::make_unique<tsched_bench::Batch>(tree.tasks());
    auto pool = std::make_unique<tsched::ThreadPool>(static_cast<std::size_t>(state.range(1)),
                                                     tsched::ThreadPool::Hooks{},
                                                     tsched::PoolOptions{.stealing = state.range(2) != 0});
    for (auto _ : state) {
        state.PauseTiming();
        batch->countdown.reset(tree.tasks());
        const auto deadline = std::chrono::steady_clock::now() + kBatchLimit;
        state.ResumeTiming();

        try {
            submit_node(tree, pool.get(), batch.get(), 1);
        } catch (const std::exception& error) {
            // Nothing was queued, so no task can touch the batch.
            tsched_bench::fail(state, setup + "could not submit the root: " + error.what());
            break;
        }
        const bool finished = batch->countdown.wait_until(deadline);

        state.PauseTiming();
        if (!finished) {
            // Not check_batch(): tasks may still be storing futures, so reading
            // them here would be a data race.
            tsched_bench::fail(state, setup + batch->countdown.unfinished_reason());
            tsched_bench::abandon(std::move(pool), std::move(batch));
            break;
        }
        // Gets every future, the root's included, before anything is destroyed.
        const tsched_bench::BatchCheck check = tsched_bench::check_batch(*batch, finished, deadline, expected);
        if (!check.problem.empty()) {
            tsched_bench::fail(state, setup + check.problem);
            if (!check.all_done) {
                tsched_bench::abandon(std::move(pool), std::move(batch));
            }
            break;
        }
        state.ResumeTiming();
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(tree.leaves));
}

void single_thread_settings(benchmark::Benchmark* bench) {
    bench->ArgName("leaf_us")->Arg(1)->Arg(10)->Arg(100);
    tsched_bench::common_settings(bench, kBatchesPerRepetition);
}

void pool_settings(benchmark::Benchmark* bench) {
    bench->ArgNames({"leaf_us", "workers", "stealing"})->ArgsProduct({{1, 10, 100}, {1, 2, 4, 8}, {0, 1}});
    tsched_bench::common_settings(bench, kBatchesPerRepetition);
}

BENCHMARK(W3_ForkJoinSingleThread)->Apply(single_thread_settings);
BENCHMARK(W3_ForkJoinPool)->Apply(pool_settings);

}  // namespace
