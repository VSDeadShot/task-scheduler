# Multi-Threaded Task Scheduler / Thread Pool — v1 Spec

## Problem
A from-scratch C++ thread pool / task scheduler library, built to demonstrate real systems-level understanding (concurrency, synchronization, memory management).

## Goals (v1)
- A reusable thread pool: fixed number of worker threads
- Per-thread work-stealing queues (not a single shared queue) — each worker owns a local deque; idle workers steal from the back of another thread's queue when their own is empty
- `submit(task)` API that returns a `std::future` so callers can retrieve results/exceptions. `submit()` takes a single callable (no separate arguments; capture them in a lambda) and returns `std::future<R>` for its result type `R`, `void` included. A task that throws delivers the exception through its future and never takes down its worker. Once `stop()` has begun, `submit()` from outside the pool throws `std::system_error` with `std::errc::operation_canceled`. Submissions from the pool's own workers, made by its running tasks or its `on_worker_start` hook, are still accepted while the pool drains and run before `stop()` returns. A submission from `on_worker_exit` comes after its worker has finished draining, so it is rejected the same way as one from outside the pool. A `submit()` that fails for any reason, including allocation failure, queues no task and changes no worker's state, so nothing waits for it. The round-robin position for submissions from outside the pool may still have advanced
- Thread-safe work-stealing queue (per-deque lock). The owning worker pushes to the back and pops from the front, so each queue is FIFO; idle workers steal from the back. FIFO is chosen for the workload: Slice 3 runs independent `submit()`/`std::future` tasks, and FIFO keeps early submissions from being starved by later ones. A v2 lock-free Chase-Lev deque is inherently LIFO for its owner and would revisit this ordering
- Graceful shutdown: `stop()`/destruction drains all currently-queued work before threads exit, using `std::jthread` + `std::stop_token` for cooperative cancellation signaling. Tasks that running tasks submit during the drain also run before `stop()` returns, so a task that keeps resubmitting itself keeps `stop()` from returning. `stop()` called from inside a task throws `std::system_error` with `std::errc::resource_deadlock_would_occur`, which reaches that task's future
- Correctness proven under real concurrent stress, not just single-threaded tests
- A benchmark harness comparing single-threaded vs pooled execution throughput, and (since work-stealing is now v1 scope) pooled-with-stealing vs pooled-without-stealing under uneven task distribution

## Non-goals (v1)
- No priority queue / task priorities (v2 stretch goal — v1 is FIFO within a given thread's queue: the owner pops tasks in the order they were pushed). No global ordering either: submissions from outside the pool are spread round-robin across workers and idle workers steal, so on a pool with more than one worker, submission order is not execution order; a single-worker pool runs tasks in submission order
- No work-helping: a task blocked on another task's future does not run queued work while it waits, so if every worker blocks that way the pool deadlocks. Tasks must not block on futures of other tasks in the same pool
- No distributed/multi-process scheduling — single-process only
- No immediate/cancel-pending shutdown mode in v1 — `std::stop_token` already gives a natural hook for this later, but graceful drain is the only shutdown path built and tested in v1

## Known limits
- `ThreadPoolShutdown.DrainTimeSubmissionsRacingStopAllRun` catches one fault only by chance, not by construction: a worker that stops counting as one of its pool's own before it has left its loop. How often a run hits that window depends on the machine (measured on 8 cores). With stealing off, the window exists only between an outside `submit()`'s reservation and its push, and the pool has no hook there to hold it open

## Locked stack
- **Language standard:** C++20 — `std::jthread` for automatic join-on-destruction and built-in `std::stop_token` support, used for both thread lifecycle and cooperative shutdown signaling
- **Build system:** CMake
- **Testing:** GoogleTest (+ gmock if mocking is ever needed)
- **Benchmarking:** Google Benchmark, fetched with CMake's FetchContent and pinned by SHA-256. Built only with `TSCHED_BUILD_BENCH=ON`, in Release without sanitizers, and never run by ctest

## Resolved design decisions
1. **Testing framework** — GoogleTest. More widely used in industry codebases than Catch2.
2. **C++ standard** — C++20. Confirm the dev machine's toolchain (compiler version) supports it cleanly before slice 1 starts.
3. **Queue design** — per-thread work-stealing queues. This is the real systems-engineering story (cache locality, contention reduction, load balancing) versus a single global queue, and makes explicit the kind of design trade-off a design review would scrutinize.
4. **Shutdown semantics** — graceful drain by default via `stop_token`, no separate cancel-now mode in v1.
5. **Benchmark workloads:** three, each run as a plain single-threaded loop and on pools of 1, 2, 4 and 8 workers with stealing on and off. (1) Tiny: 100,000 tasks of about 1 µs submitted from outside the pool, which measures scheduling overhead. (2) Uneven: Mandelbrot tiles, plus a synthetic mix where every 8th task takes 1 ms and the rest 10 µs; with 8 workers and stealing off, that mix puts every long task on one worker, so it is a deliberate worst case. (3) Recursive fork-join, completed through a counter and never by waiting on child futures. Every run is checked against the single-threaded result, and results are reported as median and coefficient of variation over at least 10 repetitions. Submit-to-start latency (p50 and p99) is measured separately
6. **Task storage and scheduling (Slice 3)** — tasks are stored as a move-only, type-erased `detail::Task` wrapping a `std::packaged_task`: C++20 has no `std::move_only_function`, and a copyable `std::function` wrapper could run a task twice. A worker's own submissions go to its own deque; all other submissions go round-robin. A worker whose deque is empty tries each other worker once, starting with the next index, then sleeps. Waking uses one pool-wide mutex guarding the queued-task count and the accepting flag, plus a `std::stop_token`-aware condition variable. A submission wakes one sleeping worker when stealing is on, since any worker can take it, and every sleeping worker when stealing is off, since only the worker it was routed to can. `submit()` builds the task first, then reserves a slot in the count, then pushes; if the push fails, the reservation is rolled back. No two locks are ever held at once

## v1 feature slices (build one at a time, confirm working before moving to the next)
1. Core thread pool skeleton: fixed worker threads, each with its own work-stealing deque, start/stop lifecycle — no task submission yet, just prove threads launch and join cleanly — **Done** (signed off 2026-09-24)
2. Thread-safe work-stealing queue (per-thread deque, steal-from-back), with unit tests specifically targeting race conditions and steal correctness (not just happy-path push/pop) — **Done** (signed off 2026-10-02)
3. `submit()` returning `std::future`, wired to the queue and worker loop, including the steal path when a worker's own queue is empty, plus the basic graceful drain: `stop()` runs every queued task before joining and rejects new submissions from outside the pool — **Done** (signed off 2026-11-20)
4. Graceful shutdown under stress via `stop_token` (drain mode only), with tests proving no task is silently dropped: many submitters racing `stop()`, tasks submitting work during the drain under load, and exactly-once across shutdown — **Done** (signed off 2026-12-10)
5. Benchmark harness + the confirmed workload, single-threaded vs pooled vs pooled-with-stealing-under-uneven-load comparison
6. Stress test: high task volume, verify no deadlocks/races via repeated runs (consider running under ThreadSanitizer)
   - Deferred from the Slice 4 code review (2026-12-10), all in test code:
     - `tests/test_support.hpp` includes the POSIX-only `<time.h>` for `process_cpu_ms()` (`clock_gettime(CLOCK_PROCESS_CPUTIME_ID)`), so every test executable that includes it builds only on POSIX, even those that never measure CPU time. Move `process_cpu_ms()` into its own header, included only by the lifecycle and alloc-failure tests
     - In `ManySubmittersRacingTwoStopsAreEachRunOrRejected`, each stopper reads the clock before its compare-exchange on `stop_entered_at`, so a stopper that read it earlier but was preempted can lose to one that read it later. The recorded "accepted after stop() began" delays are then understated and the give-up clock starts late. Keep the earlier of the two stamps (a compare-exchange loop that only replaces a later value)
     - If creating a thread throws partway, `concurrent_stops_within()` leaves the stoppers already started blocked on their latch and destroys joinable `std::thread`s (`std::terminate`); the submitters in `ManySubmittersRacingTwoStopsAreEachRunOrRejected` would likewise block on `submitters_go` and hang until the ctest timeout. On a failed creation, count down the latch slots that will never arrive, then join
