/**
 * @file timers_ace.cpp
 * @brief Measure complete warmed ACE timer batches through timeout and the public dispatcher API.
 */
#include "timers.h"
#include "timer_post.h"
#include <ace/ace.h>
#include <ace/futures/timeout.h>
#include <exception>

namespace {

/** @brief Drain borrowed completion slots before teardown, including a partially scheduled batch. */
class runner_scope {
public:
    /// @brief Select one runner before any coroutine borrows result storage.
    runner_scope() {
        ace::cfg::g_config._runners_amount = 1;
        if (not ace::reload()) throw std::runtime_error("ACE timer runner configuration failed");
        ace::reset_signal();
    }

    runner_scope(const runner_scope&) = delete;
    runner_scope& operator=(const runner_scope&) = delete;

    /// @brief Finish queued waits while their results are alive and leave the dispatcher idle.
    ~runner_scope() noexcept {
        try {
            if (not ace::empty()) ace::run();
        } catch (...) {
            std::terminate();
        }
        if (not ace::reload()) std::terminate();
        ace::reset_signal();
    }
};

/** @brief Preserve one identifier and detect early delivery against the original relative request. */
template<bool spread>
ace::task wait_timer(int id, paired::timers::batch& results) {
    try {
        const auto duration = paired::timers::delay<spread>(id);
        const auto start = std::chrono::steady_clock::now();
        co_await ace::timeout(duration);
        auto& value = results.samples[id];
        value.late_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start - duration).count();
        ++value.completed;
    } catch (...) {
        results.failed = true;
    }
}

/** @brief Include native coroutine creation, registration, waiting and validation in each timed batch. */
template<bool spread>
void measure_timers(benchmark::State& state) {
    const int count = static_cast<int>(state.range(0));
    paired::timers::statistics measured;
    try {
        paired::timers::batch results(count);
        // The guard drains pending tasks before their borrowed result slots are destroyed.
        runner_scope runtime;
        auto run_batch = [&] {
            results.reset();
            for (int id = 0; id < count; ++id) ace::schedule(wait_timer<spread>(id, results));
            ace::run();
            return ace::empty();
        };
        paired::timers::statistics warmup;
        if (not run_batch() or not warmup.collect(results)) {
            state.SkipWithError("ACE timer warmup failed, incomplete, duplicated or early");
            return;
        }
        for (auto _ : state) {
            if (not run_batch() or not measured.collect(results)) {
                state.SkipWithError("ACE timer batch failed, incomplete, duplicated or early");
                break;
            }
        }
    } catch (const std::exception& error) {
        state.SkipWithError(error.what());
    }
    measured.report(state, count);
}

/// @brief Expose uniform one-millisecond timer populations without changing the original timer pair.
void bm_pair_timer_batch(benchmark::State& state) { measure_timers<false>(state); }

/// @brief Exercise mixed one-to-sixteen-millisecond deadlines in varied registration order.
void bm_pair_timer_spread(benchmark::State& state) { measure_timers<true>(state); }

using paired::timers::churn;

/** @brief Keep one observer per task until all timeouts are armed on the same runner. */
struct cancel_batch {
    std::vector<ace::core::control_block_handle> handles;
    runner_scope runtime; ///< Drain any outstanding tasks before freeing their observers.

    explicit cancel_batch(int count) : handles(count) {}

    /// @brief A canceled ACE frame releases its locals without continuing past the await.
    static ace::task wait(churn& result, int id) {
        struct guard {
            int& count;
            ~guard() { ++count; }
        } retired{result.retired[id]};
        ++result.started;
        try {
            co_await ace::expire(result.expires(id));
        } catch (...) {
            // Both a registration failure and normal expiry invalidate this batch.
        }
        result.failed = true;
    }

    /// @brief A final FIFO task requests every cancellation before the runner drains wakeups.
    ace::task cancel(churn& result) {
        result.armed = churn::clock::now();
        if (result.started != static_cast<int>(handles.size())) result.failed = true;
        for (auto& handle : handles) handle.cancel();
        result.canceled = churn::clock::now();
        co_return;
    }

    /// @brief Include observer creation and final frame reclamation in total elapsed time.
    void run(churn& result) {
        try {
            for (int id = 0; id < static_cast<int>(handles.size()); ++id) {
                auto task = wait(result, id);
                handles[id] = task.observe();
                ace::schedule(std::move(task));
            }
            ace::schedule(cancel(result));
            result.start = churn::clock::now();
            ace::run();
        } catch (...) {
            for (auto& handle : handles) handle.cancel();
            throw;
        }
        if (not ace::empty()) result.failed = true;
    }
};

/// @brief Compare complete batches of waits canceled through task observers.
void bm_pair_timer_churn(benchmark::State& state) { paired::timers::measure_churn<cancel_batch>(state); }

ACE_REGISTER_TIMER_BENCHMARKS();

namespace submissions = paired::timer_post;

/** @brief Keep the single-runner dispatcher alive until all borrowed observations are released. */
struct post_batch {
    runner_scope runtime;

    /// @brief Trigger the helper from the timer coroutine and validate the original wait request.
    static ace::task wait(submissions::batch& results) {
        try {
            results.start();
            co_await ace::timeout(submissions::duration);
            results.finish_timer();
        } catch (...) {
            results.failed.store(true, std::memory_order_relaxed);
        }
    }

    /// @brief Enter one externally submitted task and retain its original identifier.
    static ace::task delivery(submissions::batch& results, int id, submissions::clock::time_point published) {
        results.deliver(id, published);
        co_return;
    }

    /// @brief Queue the timer before creating the external publisher.
    void begin(submissions::batch& results) { ace::schedule(wait(results)); }

    /// @brief Publish one coroutine from the helper using ACE's thread-safe scheduling entry point.
    void post(submissions::batch& results, int id, submissions::clock::time_point published) {
        ace::schedule(delivery(results, id, published));
    }

    /// @brief Finish every currently queued task while borrowed observations are still alive.
    void drain() { if (not ace::empty()) ace::run(); }
};

/// @brief Compare complete batches while reporting latency of sixteen external coroutine deliveries.
void bm_pair_timer_post(benchmark::State& state) { submissions::measure<post_batch>(state); }
BENCHMARK(bm_pair_timer_post)->UseRealTime();
}
