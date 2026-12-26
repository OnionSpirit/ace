/**
 * @file timer_post.h
 * @brief Compare external task delivery while a single runner waits for a timer.
 *
 * A helper submits sixteen numbered coroutines during one ten-millisecond
 * request. Each timed batch includes helper construction and joining, task
 * publication, timer waiting, completion draining and validation. Delivery
 * counters measure entry into the submitted coroutine from the timestamp
 * captured immediately before publication.
 */
#ifndef ACE_BENCHMARKS_TIMER_POST_H
#define ACE_BENCHMARKS_TIMER_POST_H

#include "paired.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <thread>

namespace paired::timer_post {

using clock = std::chrono::steady_clock;
inline constexpr int count = 16;
inline constexpr auto duration = std::chrono::milliseconds(10);

/** @brief Keep each delivery observable without a shared counter on the runtime thread. */
struct sample {
    int completed = 0;
    std::int64_t delay_ns = 0;
};

/**
 * @brief Own observations until the helper joins and all runtime tasks are drained.
 * @details Only the runtime thread writes samples and timer observations. The
 * helper publishes failures atomically and reads the request time after the
 * start gate's release/acquire handoff.
 */
struct batch {
    std::array<sample, count> samples {};
    std::atomic_int gate {}; ///< Zero waits, one starts publication, minus one aborts an unused helper.
    std::atomic_bool failed {};
    clock::time_point requested {};
    int timer_completed = 0;
    std::int64_t timer_late_ns = 0;

    /// @brief Reuse observations only after the preceding helper and tasks have finished.
    void reset() {
        samples = {};
        gate.store(0, std::memory_order_relaxed);
        failed.store(false, std::memory_order_relaxed);
        requested = {};
        timer_completed = 0;
        timer_late_ns = 0;
    }

    /// @brief Publish the timer request before the helper starts its first submission gap.
    void start() {
        requested = clock::now();
        gate.store(1, std::memory_order_release);
        gate.notify_one();
    }

    /// @brief Wake a helper if timer setup failed before publishing its request.
    void abort_wait() {
        int waiting = 0;
        if (gate.compare_exchange_strong(waiting, -1, std::memory_order_release)) gate.notify_one();
    }

    /// @brief Observe completion against the original request to reject an early timer.
    void finish_timer() {
        timer_late_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            clock::now() - requested - duration).count();
        ++timer_completed;
    }

    /**
     * @brief Record task entry from the timestamp captured before its publication.
     * @param id Identifier in [0, count), assigned only once by the helper.
     * @param published Monotonic timestamp copied into the submitted coroutine.
     */
    void deliver(int id, clock::time_point published) {
        auto& value = samples[id];
        value.delay_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - published).count();
        ++value.completed;
    }

    /// @brief Require a complete timer and sixteen unique deliveries after all threads finish.
    bool valid() const {
        if (failed.load(std::memory_order_relaxed) or timer_completed != 1 or timer_late_ns < 0) return false;
        for (const auto& value : samples)
            if (value.completed != 1 or value.delay_ns < 0) return false;
        return true;
    }
};

/**
 * @brief Join the producer before any borrowed runtime or observation storage is destroyed.
 * @tparam runtime_t Runtime exposing a thread-safe post(batch, id, timestamp).
 */
template<typename runtime_t>
class producer {
    batch& results;
    std::jthread helper;

public:
    /**
     * @brief Start one external publisher with identical gaps for both frameworks.
     * @param runtime Destination runtime, kept alive until this helper is joined.
     * @param values Batch storage, kept alive through the helper and all deliveries.
     */
    producer(runtime_t& runtime, batch& values) : results(values), helper([&runtime, &values] {
        values.gate.wait(0, std::memory_order_acquire);
        if (values.gate.load(std::memory_order_acquire) != 1) return;
        try {
            for (int id = 0; id < count; ++id) {
                std::this_thread::sleep_for(std::chrono::microseconds(100 + (id * 73) % 201));
                const auto published = clock::now();
                // A heavily delayed helper no longer measures a pending-timer workload.
                if (published >= values.requested + duration) {
                    values.failed.store(true, std::memory_order_relaxed);
                    return;
                }
                runtime.post(values, id, published);
            }
        } catch (...) {
            values.failed.store(true, std::memory_order_relaxed);
        }
    }) {}

    /// @brief Release an unused start gate and join before the runtime can finish teardown.
    ~producer() { join(); }

    /// @brief Finish publication even when the event loop returns before the helper is scheduled.
    void join() {
        results.abort_wait();
        if (helper.joinable()) helper.join();
    }
};

/** @brief Summarize per-delivery latency while preserving complete batch elapsed time. */
struct statistics {
    double total_ns = 0;
    std::int64_t maximum_ns = 0;
    std::int64_t batches = 0;

    /// @brief Accept only validated batches so incomplete publication cannot improve the result.
    bool collect(const batch& values) {
        if (not values.valid()) return false;
        for (const auto& value : values.samples) {
            total_ns += value.delay_ns;
            maximum_ns = std::max(maximum_ns, value.delay_ns);
        }
        ++batches;
        return true;
    }

    /// @brief Report mean latency and the high-water mark over this benchmark repetition.
    void report(benchmark::State& state) const {
        if (batches) state.counters["mean_post_ns"] = total_ns / (batches * count);
        state.counters["max_post_ns"] = static_cast<double>(maximum_ns);
        items(state, count);
    }
};

/**
 * @brief Warm once and time complete timer-plus-publication batches on one runtime thread.
 * @tparam runtime_t Adapter that keeps queued tasks alive through its final drain.
 * @param state Benchmark state retaining real elapsed time for the complete batch.
 */
template<typename runtime_t>
void measure(benchmark::State& state) {
    statistics measured;
    try {
        batch results;
        runtime_t runtime;
        auto run = [&] {
            results.reset();
            runtime.begin(results);
            {
                producer<runtime_t> helper(runtime, results);
                runtime.drain();
                helper.join();
            }
            // A delayed helper may enqueue after the first event-loop run ends.
            runtime.drain();
            return results.valid();
        };
        if (not run()) {
            state.SkipWithError("invalid timer/post warmup or submission outside the timer window");
            return;
        }
        for (auto _ : state) {
            if (not run() or not measured.collect(results)) {
                state.SkipWithError("invalid timer/post batch or submission outside the timer window");
                break;
            }
        }
    } catch (const std::exception& error) {
        state.SkipWithError(error.what());
        return;
    }
    measured.report(state);
}
}
#endif
