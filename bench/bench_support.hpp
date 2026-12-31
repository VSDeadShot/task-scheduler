#pragma once

#include <benchmark/benchmark.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace tsched_bench {

// Both are only touched by the main thread, which runs every benchmark.
inline bool run_failed = false;            // main() exits 1
inline bool workers_left_running = false;  // main() exits without destroying statics

// Fails this benchmark and, through run_failed, the whole run. Printed here too:
// the console shows only the aggregates, which leave failed repetitions out.
inline void fail(benchmark::State& state, const std::string& message) {
    run_failed = true;
    std::cerr << "tsched_bench FAILED: " << state.name() << ": " << message << '\n';
    state.SkipWithError(message);
}

// Call first in every benchmark; returns true if it should not run. After one
// failure the rest are pointless, and a leaked pool may still be using the CPU.
inline bool skip_after_failure(benchmark::State& state) {
    if (run_failed) {
        state.SkipWithError("not run: an earlier benchmark failed");
    }
    return run_failed;
}

// About 1 us on the reference machine.
inline constexpr int kRoundsPerMicrosecond = 850;

// The same integer work as W1's task, for a chosen number of rounds. Each round
// needs the one before it, so it can't be vectorised or skipped. Never inlined,
// so the plain loops and the pool run the same machine code.
[[gnu::noinline]] inline std::uint64_t spin_work(std::uint64_t index, int rounds) {
    std::uint64_t x = index + 1;
    for (int round = 0; round < rounds; ++round) {
        x *= 0x9E3779B97F4A7C15u;
        x ^= x >> 29;
    }
    return x;
}

// Tells the main thread when the last task of a batch has finished its work.
// Every task calls done() as its last step. All but the last only decrement a
// shared atomic; the last one also takes the mutex and wakes the main thread.
//
// Not a std::latch, because its wait() has no time limit: a task the pool lost
// would hang the benchmark instead of failing it.
//
// Once wait_until() returns true, the main thread sees everything every task
// wrote before its done(). Each decrement is a release, and since each is a
// read-modify-write, the last one, which is also an acquire, synchronizes with
// all of them. The last task then passes that on to the main thread through
// mutex_.
class Countdown {
public:
    // Only between batches, when no task can still call done().
    void reset(std::size_t count) {
        remaining_.store(count, std::memory_order_relaxed);
        finished_ = false;
        error_ = nullptr;
    }

    void done() {
        if (remaining_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            std::lock_guard lock{mutex_};
            finished_ = true;
            finished_cv_.notify_one();
        }
    }

    // Instead of done(), by a task that failed in a way that leaves the batch
    // unable to finish. Wakes the main thread at once rather than at its deadline.
    void give_up(std::exception_ptr error) {
        std::lock_guard lock{mutex_};
        error_ = std::move(error);
        finished_cv_.notify_one();
    }

    // False if the deadline passed or a task gave up first.
    bool wait_until(std::chrono::steady_clock::time_point deadline) {
        std::unique_lock lock{mutex_};
        finished_cv_.wait_until(lock, deadline, [this] { return finished_ || error_ != nullptr; });
        return finished_;
    }

    // Why a batch did not finish. Safe while its tasks are still running.
    std::string unfinished_reason() {
        std::exception_ptr error;
        {
            std::lock_guard lock{mutex_};
            error = error_;
        }
        const std::string left = std::to_string(remaining_.load(std::memory_order_relaxed)) + " tasks not done";
        if (error == nullptr) {
            return "batch did not finish in time: " + left;
        }
        try {
            std::rethrow_exception(error);
        } catch (const std::exception& exception) {
            return "a task gave up: " + std::string{exception.what()} + "; " + left;
        } catch (...) {
            return "a task gave up: not a std::exception; " + left;
        }
    }

private:
    alignas(64) std::atomic<std::size_t> remaining_{0};
    alignas(64) std::mutex mutex_;
    std::condition_variable finished_cv_;
    bool finished_ = false;     // guarded by mutex_
    std::exception_ptr error_;  // guarded by mutex_
};

// Everything a batch's tasks can reach, plus their futures. Tasks may point into
// it, so it must outlive every one of them: destroy the pool first or, if some
// tasks may still run, abandon() both.
struct Batch {
    explicit Batch(std::size_t task_count) : futures(task_count) {}

    Countdown countdown;
    std::vector<std::future<std::uint64_t>> futures;
};

struct BatchCheck {
    std::string problem;    // empty if every task finished with the right result
    bool all_done = false;  // no task will touch the batch again
};

// Collects every result and checks that every task finished, none threw and the
// results add up to `expected_total`. `finished` is what
// Countdown::wait_until() returned.
//
// A task the pool destroyed without running shows up here as an exception: its
// future becomes ready holding std::future_error (broken_promise).
inline BatchCheck check_batch(Batch& batch, bool finished, std::chrono::steady_clock::time_point deadline,
                              std::uint64_t expected_total) {
    std::uint64_t total = 0;
    std::size_t not_ready = 0;
    std::size_t threw = 0;
    std::string first_exception;
    for (std::size_t index = 0; index < batch.futures.size(); ++index) {
        std::future<std::uint64_t>& future = batch.futures[index];
        // The last tasks' futures become ready just after they call done(), so
        // this may have to wait briefly. Past the deadline it only looks.
        if (future.wait_until(deadline) != std::future_status::ready) {
            ++not_ready;
            continue;
        }
        std::string exception;
        try {
            total += future.get();
            continue;
        } catch (const std::exception& error) {
            exception = error.what();
        } catch (...) {
            exception = "not a std::exception";
        }
        if (threw++ == 0) {
            first_exception = "task " + std::to_string(index) + ": " + exception;
        }
    }

    BatchCheck check;
    check.all_done = finished && not_ready == 0;
    if (!check.all_done || threw > 0) {
        std::string& problem = check.problem;
        problem = finished ? "batch finished, but " : "batch did not finish in time: ";
        problem += std::to_string(not_ready) + " futures not ready, " + std::to_string(threw) + " tasks threw";
        if (threw > 0) {
            problem += " (first: " + first_exception + ")";
        }
    } else if (total != expected_total) {
        check.problem = "wrong total: got " + std::to_string(total) + ", expected " + std::to_string(expected_total);
    }
    return check;
}

// Settings W2 and W3 share; W1 sets the same ones itself. Fixed counts, so every
// run does the same work. Process CPU time covers every thread.
inline void common_settings(benchmark::Benchmark* bench, int batches_per_repetition) {
    bench->Iterations(batches_per_repetition)
        ->Repetitions(10)
        ->DisplayAggregatesOnly()
        ->MeasureProcessCPUTime()
        ->UseRealTime()
        ->Unit(benchmark::kMillisecond);
}

// For a batch whose tasks are not all done. Its pool's stop(), and so its destructor, may
// never return, and its workers may still run tasks that use the batch. So
// neither is ever destroyed: both stay allocated, and usable by the workers,
// until main() ends the process with _Exit().
template <typename Pool>
void abandon(std::unique_ptr<Pool> pool, std::unique_ptr<Batch> batch) {
    workers_left_running = true;
    static_cast<void>(pool.release());
    static_cast<void>(batch.release());
}

}  // namespace tsched_bench
