/**
 * @file timers_ace.h
 * @brief Exercise the same ACE cancellation path in timed runs and allocation failure tests.
 */
#ifndef ACE_BENCHMARKS_TIMERS_ACE_H
#define ACE_BENCHMARKS_TIMERS_ACE_H

#include "timer_churn.h"
#include <ace/ace.h>
#include <ace/futures/timeout.h>
#include <exception>
#include <stdexcept>
#include <utility>
#include <vector>

namespace paired::timers {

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

    /**
     * @brief Let failed registrations report their exceptions before canceling pending waits.
     * @param result Phase boundaries and failure state shared by this batch.
     * @details The last external task can overtake a locally requeued registration
     * failure. Yield to the same runner's FIFO once so that cancellation cannot
     * destroy a failed wait before its catch block runs. Charge this turn to arm.
     */
    ace::task cancel(churn& result) {
        co_await ace::suspend{};
        result.armed = churn::clock::now();
        if (result.started != static_cast<int>(handles.size())) result.failed = true;
        for (auto& handle : handles) handle.cancel();
        result.canceled = churn::clock::now();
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

} // namespace paired::timers

#endif
