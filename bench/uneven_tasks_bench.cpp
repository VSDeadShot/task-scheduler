// W2, uneven tasks: two workloads whose tasks differ widely in cost, submitted by
// one thread outside the pool.
//
// - Mandelbrot: 1024 square tiles of one image. A tile inside the set costs about
//   a thousand times as much as one far outside it. Round-robin submission
//   already spreads the costly tiles quite evenly over the workers, so a small
//   gap between stealing on and off, or none, is a legitimate result.
// - Skewed: every 8th task takes about 1 ms and the rest about 10 us. A deliberate
//   worst case for a pool that doesn't steal: 8 is a multiple of 2, 4 and 8, so
//   with any of those worker counts round-robin puts every long task on the same
//   worker. With stealing off, that worker alone needs almost as long as the
//   plain loop.
//
// Task sizes: with 8 workers, one thread outside the pool needs up to about
// 2.4 us per submit() (measured with W1), so tasks must average more than about
// 19 us for it to keep all 8 busy. These average about 400 us and 150 us, so
// unlike W1 this measures how the work is spread, not how fast it is submitted.
//
// What is timed, what finish detection adds, the reference machine and when a gap
// between stealing on and off counts as a finding: see tiny_tasks_bench.cpp.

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

constexpr int kBatchesPerRepetition = 2;
// A batch normally takes about half a second at most.
constexpr auto kBatchLimit = 30s;

constexpr std::size_t kImageSize = 1024;  // pixels, both ways
constexpr std::size_t kTileSize = 32;     // pixels, both ways
constexpr std::size_t kTilesPerRow = kImageSize / kTileSize;
constexpr std::size_t kTiles = kTilesPerRow * kTilesPerRow;
constexpr int kMaxIterations = 1000;
static_assert(kImageSize % kTileSize == 0);

constexpr std::size_t kSkewedTasks = 2000;
constexpr std::size_t kLongTaskEvery = 8;
constexpr int kLongRounds = 1000 * tsched_bench::kRoundsPerMicrosecond;
constexpr int kShortRounds = 10 * tsched_bench::kRoundsPerMicrosecond;
// Otherwise the pool's round-robin position would start the next batch on another
// worker, and the long tasks would no longer all go to the same one.
static_assert(kSkewedTasks % 8 == 0, "the number of skewed tasks must be a multiple of 8");

// One tile of the 3 x 3 square centred on -0.75 + 0i. Returns a checksum of the
// iteration count of every pixel, each multiplied by an odd number that depends on
// the pixel's position. Never inlined, so the plain loop and the pool run the same
// machine code, and so get the same floating-point results.
[[gnu::noinline]] std::uint64_t mandelbrot_tile(std::size_t tile) {
    const std::size_t left = tile % kTilesPerRow * kTileSize;
    const std::size_t top = tile / kTilesPerRow * kTileSize;
    constexpr double kPixel = 3.0 / static_cast<double>(kImageSize);
    std::uint64_t checksum = 0;
    for (std::size_t y = top; y < top + kTileSize; ++y) {
        for (std::size_t x = left; x < left + kTileSize; ++x) {
            const double c_re = -2.25 + (static_cast<double>(x) + 0.5) * kPixel;
            const double c_im = -1.5 + (static_cast<double>(y) + 0.5) * kPixel;
            double re = 0;
            double im = 0;
            int iterations = 0;
            while (iterations < kMaxIterations && re * re + im * im <= 4.0) {
                const double next_re = re * re - im * im + c_re;
                im = 2 * re * im + c_im;
                re = next_re;
                ++iterations;
            }
            const std::uint64_t weight = (y * kImageSize + x) * 0x9E3779B97F4A7C15u | 1u;
            checksum += static_cast<std::uint64_t>(iterations + 1) * weight;
        }
    }
    return checksum;
}

std::uint64_t skewed_task(std::size_t index) {
    return tsched_bench::spin_work(index, index % kLongTaskEvery == 0 ? kLongRounds : kShortRounds);
}

using Task = std::uint64_t (*)(std::size_t index);

// Wraps around, which is fine: the sum doesn't depend on the order of the tasks.
template <Task kTask, std::size_t kCount>
std::uint64_t plain_loop_total() {
    std::uint64_t total = 0;
    for (std::size_t index = 0; index < kCount; ++index) {
        total += kTask(index);
    }
    return total;
}

template <Task kTask, std::size_t kCount>
std::uint64_t expected_total() {
    static const std::uint64_t total = plain_loop_total<kTask, kCount>();
    return total;
}

template <Task kTask, std::size_t kCount>
void run_single_thread(benchmark::State& state) {
    if (tsched_bench::skip_after_failure(state)) {
        return;
    }
    const std::uint64_t expected = expected_total<kTask, kCount>();
    for (auto _ : state) {
        const std::uint64_t total = plain_loop_total<kTask, kCount>();
        if (total != expected) {
            tsched_bench::fail(state, "the plain loop gave two different totals");
            break;
        }
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(kCount));
}

// Arguments: number of workers, and stealing (0 or 1).
template <Task kTask, std::size_t kCount>
void run_pool(benchmark::State& state) {
    if (tsched_bench::skip_after_failure(state)) {
        return;
    }
    const std::uint64_t expected = expected_total<kTask, kCount>();
    // The batch is declared first so that the pool is destroyed first.
    auto batch = std::make_unique<tsched_bench::Batch>(kCount);
    auto pool = std::make_unique<tsched::ThreadPool>(static_cast<std::size_t>(state.range(0)),
                                                     tsched::ThreadPool::Hooks{},
                                                     tsched::PoolOptions{.stealing = state.range(1) != 0});
    for (auto _ : state) {
        state.PauseTiming();
        batch->countdown.reset(kCount);
        const auto deadline = std::chrono::steady_clock::now() + kBatchLimit;
        state.ResumeTiming();

        for (std::size_t index = 0; index < kCount; ++index) {
            batch->futures[index] = pool->submit([countdown = &batch->countdown, index] {
                const std::uint64_t result = kTask(index);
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
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(kCount));
}

void W2_MandelbrotSingleThread(benchmark::State& state) { run_single_thread<mandelbrot_tile, kTiles>(state); }
void W2_MandelbrotPool(benchmark::State& state) { run_pool<mandelbrot_tile, kTiles>(state); }
void W2_SkewedSingleThread(benchmark::State& state) { run_single_thread<skewed_task, kSkewedTasks>(state); }
void W2_SkewedPool(benchmark::State& state) { run_pool<skewed_task, kSkewedTasks>(state); }

void single_thread_settings(benchmark::Benchmark* bench) {
    tsched_bench::common_settings(bench, kBatchesPerRepetition);
}

void pool_settings(benchmark::Benchmark* bench) {
    bench->ArgNames({"workers", "stealing"})->ArgsProduct({{1, 2, 4, 8}, {0, 1}});
    tsched_bench::common_settings(bench, kBatchesPerRepetition);
}

BENCHMARK(W2_MandelbrotSingleThread)->Apply(single_thread_settings);
BENCHMARK(W2_MandelbrotPool)->Apply(pool_settings);
BENCHMARK(W2_SkewedSingleThread)->Apply(single_thread_settings);
BENCHMARK(W2_SkewedPool)->Apply(pool_settings);

}  // namespace
