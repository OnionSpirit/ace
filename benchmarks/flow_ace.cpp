/**
 * @file flow_ace.cpp
 * @brief Run bounded processing pipelines and concurrent result aggregation through public ACE APIs.
 */
#include "flow.h"
#include <ace/ace.h>
#include <ace/futures/channel.h>
#include <ace/core/control.h>
#include <utility>

namespace {
/** @brief Keep observers for error cleanup while all borrowing pipeline and fanout tasks use one runner. */
struct runtime {
    using task_t = ace::task;
    bool failed = false;
    std::vector<ace::core::control_block_handle> tasks;

    /// @brief Configure the dispatcher before a batch allocates channels or publishes tasks.
    runtime() {
        ace::cfg::g_config._runners_amount = 1;
        if (not ace::reload()) throw std::runtime_error("ACE flow reload failed");
        ace::reset_signal();
    }

    /** @brief Match Asio's one-thread channel with ACE's bounded queue and native capacity waiters. */
    template<typename value_t, int capacity>
    struct channel {
        ace::futures::channel<value_t, ace::futures::allocation_type::e_static,
            ace::futures::access_mode::e_regular, capacity> values;
        /// @brief Keep local queue access on the runtime's single executing thread.
        explicit channel(runtime&) {}
        /// @brief Retain the complete record while a full queue parks the producer.
        auto send(value_t value) { return values.pending_push(std::move(value)); }
        /// @brief Wait for the next record without polling an empty queue.
        auto receive() { return values.pull(); }
    };

    /// @brief Observe before publication so a failed sibling cannot leave an unowned parked task.
    void launch(task_t task) {
        tasks.push_back(task.observe());
        ace::schedule(std::move(task));
    }
    /// @brief Require every fanout child to return control before computing its response.
    auto yield() { return ace::suspend{}; }
    /// @brief Drain all runnable and parked flow work through the public dispatcher.
    void run() { ace::run(); }
    /// @brief Stop the current run so the scope guard can cancel every remaining observer.
    void fail() { failed = true; ace::interrupt(); }

    /// @brief Release completed observations, or cancel parked peers before borrowed batch storage disappears.
    void finish() noexcept {
        try {
            if (failed) for (auto& task : tasks) task.cancel();
            tasks.clear();
            ace::reset_signal();
            if (not ace::empty()) ace::run();
        } catch (...) { std::terminate(); }
    }
};

/// @brief Compare low-buffering and burst-buffering processing with identical byte transformations.
void bm_pair_pipeline(benchmark::State& state) {
    if (state.range(0) == 1) paired::flow::measure_pipeline<runtime, 1>(state);
    else paired::flow::measure_pipeline<runtime, 64>(state);
}
BENCHMARK(bm_pair_pipeline)->Arg(1)->Arg(64)->UseRealTime();

/// @brief Aggregate two or eight asynchronous service results for each of 128 in-flight requests.
void bm_pair_fanout(benchmark::State& state) { paired::flow::measure_fanout<runtime>(state); }
BENCHMARK(bm_pair_fanout)->Arg(2)->Arg(8)->UseRealTime();
}
