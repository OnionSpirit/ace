/**
 * @file warm_ace.cpp
 * @brief Measure enqueue and drain with ACE's persistent workers already running.
 *
 * All 16384 coroutines are queued before each run. Setup warms the same workload
 * and creates N-1 workers; the benchmark thread drives runner zero. Timed work
 * includes coroutine creation, scheduling, drain and exact-once validation, but
 * excludes worker creation/join and completion-storage allocation. This compares
 * runtime scheduling policies, not interchangeable ACE and Asio APIs.
 */
#include "paired.h"
#include <ace/ace.h>
#include <algorithm>
#include <exception>
#include <vector>

namespace {

/// @brief Give each queued coroutine its own completion slot without atomic contention.
ace::task empty_task(int& completed) { ++completed; co_return; }

/**
 * @brief Keep persistent workers alive across batches and drain borrowed storage before teardown.
 *
 * The caller owns completion storage longer than this guard. An unexpected drain
 * failure during unwinding terminates rather than leaving queued references to
 * destroyed storage. Failure to restore the idle runner layout also terminates.
 * Startup failure occurs before any task borrows that storage;
 * ACE itself rolls back partially created workers.
 */
class runner_guard {
public:
    /**
     * @brief Start persistent workers before any task borrows completion storage.
     * @param count Total runners, including the benchmark thread.
     * @throws std::runtime_error if configuration is rejected; startup errors propagate.
     */
    explicit runner_guard(int count) {
        try {
            ace::cfg::g_config._runners_amount = count;
            if (not ace::reload())
                throw std::runtime_error("ACE warm runner configuration failed");
            ace::reset_signal();
            // Start the actual persistent workers before any borrowed batch is queued.
            ace::run();
        } catch (...) {
            restore();
            throw;
        }
    }

    runner_guard(const runner_guard&) = delete;
    runner_guard& operator=(const runner_guard&) = delete;

    ~runner_guard() noexcept {
        try {
            // Also covers a partially enqueued batch if schedule() threw.
            if (not ace::empty()) ace::run();
        } catch (...) {
            std::terminate();
        }
        restore();
    }

private:
    /// @brief Join the workers while the completion storage still exists.
    static void restore() noexcept {
        ace::cfg::g_config._runners_amount = 1;
        if (not ace::reload()) std::terminate();
        ace::reset_signal();
    }
};

/// @brief Require every identifier exactly once as well as an empty dispatcher.
bool checked(const std::vector<int>& completed) {
    if (not ace::empty()) return false;
    for (int value : completed) if (value != 1) return false;
    return true;
}

/// @brief Enqueue the full batch while workers are parked, then enable execution.
void batch(std::vector<int>& completed) {
    std::fill(completed.begin(), completed.end(), 0);
    for (int& value : completed) ace::schedule(empty_task(value));
    ace::run();
}

static void bm_pair_warm_queue(benchmark::State& state) {
    try {
        // Declaration order keeps borrowed slots alive through guard cleanup.
        std::vector<int> completed(paired::queued_tasks, 0);
        runner_guard runners(static_cast<int>(state.range(0)));
        batch(completed);
        if (not checked(completed)) {
            state.SkipWithError("ACE warmup task loss/duplication");
            return;
        }
        for (auto _ : state) {
            batch(completed);
            if (not checked(completed)) {
                state.SkipWithError("ACE task loss/duplication");
                break;
            }
        }
    } catch (const std::exception& error) {
        state.SkipWithError(error.what());
    } catch (...) {
        state.SkipWithError("Unknown ACE warm queue failure");
    }
    paired::items(state, paired::queued_tasks);
}

BENCHMARK(bm_pair_warm_queue)->Arg(1)->Arg(4)->Arg(8)->Arg(16)->Arg(64)->UseRealTime();
}
