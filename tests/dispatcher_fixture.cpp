#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <ace/ace.h>
#include <ace/futures/channel.h>
#include <ace/futures/get_runner.h>
#include <ace/futures/timeout.h>
#include <ace/futures/reattach.h>

struct dispatcher_fixture : ::testing::Test {
    void TearDown() override {
        ace::cfg::g_config._runners_amount = 1;
        ace::reload();
        ace::reset_signal();
    }

    static ace::task simple_dispatched() {
        co_return;
    }

    static ace::task push_value(ace::bus<int>& channel, const int value) {
        channel << int{value};
        co_return;
    }

    static ace::task increment(std::atomic_size_t& counter) {
        counter.fetch_add(1, std::memory_order_relaxed);
        co_return;
    }

    static ace::task report_runner(
        std::vector<ace::core::runner*>& runners,
        const std::size_t index)
    {
        runners[index] = co_await ace::get_runner {};
    }

    static ace::task keep_run_active(
        std::atomic_bool& started,
        std::atomic_bool& stop)
    {
        started.store(true, std::memory_order_release);
        while (not stop.load(std::memory_order_acquire))
            co_await ace::suspend {};
    }

    template <typename T>
    static ace::task drain_channel(ace::bus<T>& channel, std::vector<T>& output) {
        while (not channel.empty())
            output.emplace_back(co_await channel.pull());
    }

    template <typename T>
    static std::vector<T> fetch(ace::bus<T>& channel) {
        std::vector<T> output;
        ace::schedule(drain_channel(channel, output));
        ace::run();
        EXPECT_TRUE(ace::empty());
        return output;
    }
};

// Verifies that schedule() and run() execute a task through the global dispatcher.
TEST_F(dispatcher_fixture, schedule_and_run) {
    ace::bus<int> channel;
    ace::schedule(push_value(channel, 42));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto result = fetch(channel);
    ASSERT_EQ(1u, result.size());
    EXPECT_EQ(42, result[0]);
}

// Verifies that the dispatcher is empty after all scheduled work completes.
TEST_F(dispatcher_fixture, empty_after_run) {
    ace::schedule(simple_dispatched());
    ace::run();
    EXPECT_TRUE(ace::empty());
}

// An idle single runner must retain a parked reader and drain a later foreign wake exactly once.
TEST_F(dispatcher_fixture, single_runner_idle_cycles_preserve_external_wakeup) {
    ace::cfg::g_config._runners_amount = 1;
    ASSERT_TRUE(ace::reload());
    ace::bus<int, 1> source;
    int received = 0;
    auto consume = [&]() -> ace::task {
        EXPECT_THROW(ace::run(), std::logic_error);
        received += co_await source.pull();
    };
    ace::schedule(consume());
    ace::run();
    ASSERT_TRUE(ace::empty());
    ace::run();
    // The parked reader has no runnable load but still pins its runner.
    ace::cfg::g_config._runners_amount = 2;
    EXPECT_FALSE(ace::reload());
    std::thread sender([&] { EXPECT_TRUE(source.push(42)); });
    sender.join();
    // Publication queues work without executing the reader on the sender.
    // A second drain must not redeliver the notification from the first.
    EXPECT_EQ(0, received);
    EXPECT_FALSE(ace::empty());
    ace::run();
    ace::run();
    EXPECT_EQ(42, received);
    ASSERT_TRUE(ace::reload());
    // Switching back to a worker pool must restore cross-runner idle detection.
    std::atomic_size_t count{};
    for (int i = 0; i < 32; ++i) ace::schedule(increment(count));
    ace::run();
    EXPECT_EQ(32u, count.load());
    EXPECT_TRUE(ace::empty());
}

// Verifies that reload() can increase the configured runner count and still execute work.
TEST_F(dispatcher_fixture, reload_increase) {
    ace::cfg::g_config._runners_amount = 2;
    ace::reload();
    ace::schedule(simple_dispatched());
    ace::run();
    EXPECT_TRUE(ace::empty());
}

// Verifies that reload() can decrease the configured runner count and still execute work.
TEST_F(dispatcher_fixture, reload_decrease) {
    ace::cfg::g_config._runners_amount = 1;
    ace::reload();
    ace::schedule(simple_dispatched());
    ace::run();
    EXPECT_TRUE(ace::empty());
}

// Verifies that interrupt() enqueues the concrete e_break signal exactly once.
TEST_F(dispatcher_fixture, interrupt_signal) {
    ace::interrupt();
    std::unique_ptr<ace::core::signal_handler> signal;
    ASSERT_TRUE(ace::core::dispatcher::get_sig_pipe().pop(signal));
    EXPECT_NE(nullptr, dynamic_cast<ace::core::interruption_signal*>(signal.get()));
    EXPECT_TRUE(ace::core::dispatcher::get_sig_pipe().empty());
}

// Verifies that terminate() enqueues the concrete e_shutdown signal exactly once.
TEST_F(dispatcher_fixture, terminate_signal) {
    ace::terminate();
    std::unique_ptr<ace::core::signal_handler> signal;
    ASSERT_TRUE(ace::core::dispatcher::get_sig_pipe().pop(signal));
    EXPECT_NE(nullptr, dynamic_cast<ace::core::termination_signal*>(signal.get()));
    EXPECT_TRUE(ace::core::dispatcher::get_sig_pipe().empty());
}

// Verifies that reset_signal() drains a mixed signal set and is idempotent on an empty pipe.
TEST_F(dispatcher_fixture, reset_signal_drains_all_pending_signals) {
    ace::interrupt();
    ace::terminate();
    ace::interrupt();
    ace::reset_signal();
    EXPECT_TRUE(ace::core::dispatcher::get_sig_pipe().empty());
    ace::reset_signal();
    EXPECT_TRUE(ace::core::dispatcher::get_sig_pipe().empty());
}

// Verifies that separate schedule()/run() cycles retain their observable order.
TEST_F(dispatcher_fixture, multiple_schedule_run) {
    ace::bus<int> channel;
    ace::schedule(push_value(channel, 1));
    ace::run();
    EXPECT_TRUE(ace::empty());

    ace::schedule(push_value(channel, 2));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto result = fetch(channel);
    ASSERT_EQ(2u, result.size());
    EXPECT_EQ(1, result[0]);
    EXPECT_EQ(2, result[1]);
}

// A remote publication during repeated timed waits cannot end the original wait early or lose a task.
TEST_F(dispatcher_fixture, remote_work_during_timer_waits) {
    using namespace std::chrono_literals;
    ace::cfg::g_config._runners_amount = 1;
    ASSERT_TRUE(ace::reload());
    std::atomic_size_t count{};
    std::atomic_bool started{};
    bool early = false;
    auto timer = [&]() -> ace::task {
        started.store(true);
        started.notify_one();
        for (int i = 0; i < 8; ++i) {
            const auto before = std::chrono::steady_clock::now();
            co_await ace::timeout(1ms);
            if (std::chrono::steady_clock::now() - before < 1ms) early = true;
        }
    };
    ace::schedule(timer());
    std::thread producer([&] {
        started.wait(false);
        for (int i = 0; i < 16; ++i) {
            std::this_thread::sleep_for(100us);
            ace::schedule(increment(count));
        }
    });
    ace::run();
    producer.join();
    // A heavily delayed producer may publish after the first run reached quiescence.
    if (not ace::empty()) ace::run();
    EXPECT_FALSE(early);
    EXPECT_EQ(16u, count.load());
    EXPECT_TRUE(ace::empty());
}

// Verifies that automatic selection distributes equal initial load without index bias.
TEST_F(dispatcher_fixture, balanced_selection_uses_every_runner) {
    // Reload between power-of-two and odd sizes, including the single possible peer.
    for (std::size_t count : {2u, 3u, 4u, 7u}) {
        SCOPED_TRACE(count);
        ace::cfg::g_config._runners_amount = count;
        ASSERT_TRUE(ace::reload());
        std::vector<ace::core::runner*> runners(100 * count);
        for (std::size_t task = 0; task < runners.size(); ++task)
            ace::schedule(report_runner(runners, task));

        ace::run();

        std::multiset<ace::core::runner*> counts(runners.begin(), runners.end());
        std::set<ace::core::runner*> distinct(runners.begin(), runners.end());
        ASSERT_EQ(count, distinct.size());
        std::size_t minimum = runners.size();
        std::size_t maximum = 0;
        for (auto* runner : distinct) {
            minimum = std::min(minimum, counts.count(runner));
            maximum = std::max(maximum, counts.count(runner));
        }
        // Equal queued work should remain tightly balanced despite approximate sampling.
        EXPECT_LE(maximum - minimum, 1u);
    }
}

// Verifies that the 64-runner tie path cannot systematically exclude high indices.
TEST_F(dispatcher_fixture, balanced_selection_scales_to_sixty_four_runners) {
    ace::cfg::g_config._runners_amount = 64;
    ASSERT_TRUE(ace::reload());
    std::vector<ace::core::runner*> runners(64);
    for (std::size_t task = 0; task < runners.size(); ++task)
        ace::schedule(report_runner(runners, task));

    ace::run();
    // One complete rotating-anchor cycle must visit every equally loaded runner.
    EXPECT_EQ(64u, std::set<ace::core::runner*>(runners.begin(), runners.end()).size());
}

// Verifies that automatic scheduling avoids a runner with a large reserved queue.
TEST_F(dispatcher_fixture, selection_avoids_explicitly_overloaded_runner) {
    ace::cfg::g_config._runners_amount = 4;
    ASSERT_TRUE(ace::reload());
    std::vector<ace::core::runner*> discovered(4);
    for (std::size_t task = 0; task < discovered.size(); ++task)
        ace::schedule(report_runner(discovered, task));
    ace::run();
    std::set<ace::core::runner*> distinct(discovered.begin(), discovered.end());
    ASSERT_EQ(4u, distinct.size());
    auto* overloaded = *distinct.begin();

    for (int task = 0; task < 32; ++task)
        ace::schedule(simple_dispatched(), overloaded);
    std::vector<ace::core::runner*> selected(16);
    for (std::size_t task = 0; task < selected.size(); ++task)
        ace::schedule(report_runner(selected, task));

    ace::run();
    // Every two-choice comparison containing the loaded runner has a lighter peer.
    EXPECT_EQ(selected.end(), std::find(selected.begin(), selected.end(), overloaded));
}

// Verifies that multiple producer threads can call schedule() without losing work.
TEST_F(dispatcher_fixture, concurrent_schedule_producers_preserve_every_task) {
    ace::cfg::g_config._runners_amount = 4;
    ASSERT_TRUE(ace::reload());
    std::atomic_size_t completed = 0;
    constexpr int producers = 4;
    constexpr int tasks_per_producer = 250;
    std::vector<std::jthread> producer_threads;
    for (int producer = 0; producer < producers; ++producer) {
        producer_threads.emplace_back([&completed] {
            for (int task = 0; task < tasks_per_producer; ++task)
                ace::schedule(increment(completed));
        });
    }
    producer_threads.clear();

    ace::run();
    EXPECT_EQ(static_cast<std::size_t>(producers * tasks_per_producer), completed.load());
}

// Verifies that schedule() publishes work while another thread is inside run().
TEST_F(dispatcher_fixture, concurrent_schedule_during_run_executes_before_quiescence) {
    ace::cfg::g_config._runners_amount = 4;
    ASSERT_TRUE(ace::reload());
    std::atomic_bool started = false;
    std::atomic_bool stop = false;
    std::atomic_size_t completed = 0;
    ace::schedule(keep_run_active(started, stop));
    std::jthread runtime([] { ace::run(); });
    while (not started.load(std::memory_order_acquire))
        std::this_thread::yield();

    constexpr int scheduled = 500;
    for (int task = 0; task < scheduled; ++task)
        ace::schedule(increment(completed));
    stop.store(true, std::memory_order_release);
    runtime.join();

    // The active sentinel prevents quiescence until every concurrent publication is visible.
    EXPECT_EQ(static_cast<std::size_t>(scheduled), completed.load());
}

// A worker finishing its previous round must leave later submissions for the next run().
TEST_F(dispatcher_fixture, submissions_between_runs_wait_for_next_run) {
    ace::cfg::g_config._runners_amount = 2;
    ASSERT_TRUE(ace::reload());
    std::vector<ace::core::runner*> owners(2);
    ace::schedule(report_runner(owners, 0));
    ace::schedule(report_runner(owners, 1));
    ace::run();
    ASSERT_NE(owners[0], owners[1]);
    const auto* main = ace::core::dispatcher::local_service_runner();
    auto* worker = owners[0] == main ? owners[1] : owners[0];

    std::atomic_bool allowed = false;
    std::atomic_size_t early{}, completed{};
    auto check = [&]() -> ace::task {
        if (not allowed.load()) ++early;
        ++completed;
        co_return;
    };
    constexpr std::size_t rounds = 4096;
    for (std::size_t i = 0; i < rounds; ++i) {
        // Prepare the frame up front to publish immediately after the worker's
        // load reaches zero, while its old pull loop may still have budget.
        auto next = check();
        ace::schedule(simple_dispatched(), worker);
        ace::run();
        allowed.store(false);
        ace::schedule(std::move(next), worker);
        std::this_thread::yield();
        allowed.store(true);
        ace::run();
    }
    EXPECT_EQ(0u, early.load());
    EXPECT_EQ(rounds, completed.load());
    EXPECT_TRUE(ace::empty());
}

// In a fresh Meson test process, an invalid initial count must still leave a usable main runner.
TEST_F(dispatcher_fixture, zero_initial_count_keeps_main_runner) {
    ace::cfg::g_config._runners_amount = 0;
    EXPECT_FALSE(ace::reload());
    // Automatic scheduling needs a valid destination even before any successful reload.
    std::atomic_size_t completed{};
    ace::schedule(increment(completed));
    ace::run();
    EXPECT_EQ(1u, completed.load());
    EXPECT_TRUE(ace::empty());
}

// Verifies that zero-runner reload is rejected without corrupting the old dispatcher.
TEST_F(dispatcher_fixture, reload_zero_is_transactional) {
    ace::cfg::g_config._runners_amount = 2;
    ASSERT_TRUE(ace::reload());
    ace::cfg::g_config._runners_amount = 0;
    EXPECT_FALSE(ace::reload());

    std::vector<ace::core::runner*> runners(2);
    ace::schedule(report_runner(runners, 0));
    ace::schedule(report_runner(runners, 1));
    ace::run();
    // Both old runners remaining observable proves that rejection did not partially commit.
    EXPECT_EQ(2u, std::set<ace::core::runner*>(runners.begin(), runners.end()).size());
}

// A failed first construction must leave the singleton available to concurrent publishers.
TEST_F(dispatcher_fixture, failed_start_allows_concurrent_retry) {
    // This exceeds vector<runner>::max_size(), so the constructor fails before allocating storage.
    ace::cfg::g_config._runners_amount = std::numeric_limits<std::size_t>::max();
    ASSERT_FALSE(ace::reload());
    ace::cfg::g_config._runners_amount = 1;

    constexpr int producers = 4;
    std::barrier start(producers);
    std::atomic_bool aborted{};
    std::atomic_size_t completed{};
    std::vector<std::jthread> threads;
    threads.reserve(producers);
    try {
        for (int i = 0; i < producers; ++i) {
            threads.emplace_back([&] {
                auto task = increment(completed);
                start.arrive_and_wait();
                if (not aborted.load()) ace::schedule(std::move(task));
            });
        }
    } catch (...) {
        // A jthread stop request cannot release a barrier missing its last participants.
        aborted.store(true);
        for (auto i = threads.size(); i < producers; ++i) start.arrive_and_drop();
        throw;
    }
    threads.clear();
    // All producers must have published to the same dispatcher observed by run().
    ace::run();
    EXPECT_EQ(static_cast<std::size_t>(producers), completed.load());
    EXPECT_TRUE(ace::empty());
}

// Verifies that reload rejects pending work and preserves it for the old configuration.
TEST_F(dispatcher_fixture, reload_busy_is_transactional) {
    ace::cfg::g_config._runners_amount = 2;
    ASSERT_TRUE(ace::reload());
    ace::bus<int> completed;
    ace::schedule(push_value(completed, 7));
    ace::cfg::g_config._runners_amount = 4;
    EXPECT_FALSE(ace::reload());

    ace::run();
    const auto values = fetch(completed);
    ASSERT_EQ(1u, values.size());
    EXPECT_EQ(7, values[0]);
}

namespace {

void fail_second_worker(const std::size_t index) {
    if (index == 2) {
        // An incorrectly enabled first worker has time to execute queued tasks.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
    }
}

struct worker_start_override {
    worker_start_override() { ace::core::dispatcher::set_worker_start_for_testing(fail_second_worker); }
    ~worker_start_override() { ace::core::dispatcher::set_worker_start_for_testing(nullptr); }
};

ace::task worker_start_task(std::atomic_size_t& started, std::atomic_size_t& finished) {
    ++started;
    // A task must not create a TLS clock on a worker that startup will destroy.
    co_await ace::futures::timeout(std::chrono::milliseconds(1));
    ++finished;
}

} // namespace

// Verifies failed worker startup executes no tasks and a retry completes each once.
TEST_F(dispatcher_fixture, partial_worker_start_failure_preserves_tasks_for_retry) {
    ace::cfg::g_config._runners_amount = 1;
    ASSERT_TRUE(ace::reload());
    ace::cfg::g_config._runners_amount = 4;
    ASSERT_TRUE(ace::reload());
    std::atomic_size_t started = 0;
    std::atomic_size_t finished = 0;
    for (int i = 0; i < 4; ++i)
        ace::schedule(worker_start_task(started, finished));
    {
        const worker_start_override injected_failure;
        EXPECT_THROW(ace::run(), std::system_error);
    }
    EXPECT_EQ(0u, started.load());
    EXPECT_EQ(0u, finished.load());
    EXPECT_FALSE(ace::empty());
    ace::run();
    EXPECT_EQ(4u, started.load());
    EXPECT_EQ(4u, finished.load());
    EXPECT_TRUE(ace::empty());
}

namespace {
ace::task migrate_last_task(
    ace::core::runner* first, ace::core::runner* second, bool polling,
    std::atomic_size_t& completed)
{
    co_await ace::futures::polling(polling);
    for (int i = 0; i < 200; ++i) {
        co_await ace::reattach(second);
        co_await ace::reattach(first);
    }
    ++completed;
}
} // namespace

// Verifies one run waits for the last migrating regular or polling task to finish.
TEST_F(dispatcher_fixture, last_task_migration_completes_in_one_run) {
    ace::cfg::g_config._runners_amount = 2;
    ASSERT_TRUE(ace::reload());
    std::vector<ace::core::runner*> discovered(2);
    for (std::size_t i = 0; i < discovered.size(); ++i)
        ace::schedule(report_runner(discovered, i));
    ace::run();
    ASSERT_NE(discovered[0], discovered[1]);
    for (const bool polling : {false, true}) {
        std::atomic_size_t completed = 0;
        ace::schedule(migrate_last_task(discovered[0], discovered[1], polling, completed), discovered[0]);
        ace::run();
        // No second run or channel drain may conceal an early quiescence return.
        EXPECT_EQ(1u, completed.load());
        EXPECT_TRUE(ace::empty());
    }
}

// An explicit target bypasses balancing and pending tasks keep the dispatcher nonempty.
TEST_F(dispatcher_fixture, schedule_specific_runner_and_pending_work) {
    ace::cfg::g_config._runners_amount = 2;
    ASSERT_TRUE(ace::reload());
    auto* const target = ace::core::dispatcher::local_service_runner();
    ASSERT_TRUE(ace::empty());
    std::vector<ace::core::runner*> observed(8);
    for (std::size_t i = 0; i < observed.size(); ++i)
        ace::schedule(report_runner(observed, i), target);

    // Every task must stay on the selected runner despite the idle alternative.
    EXPECT_FALSE(ace::empty());
    EXPECT_EQ(observed.size(), target->load());
    ace::run();
    for (auto* runner : observed)
        EXPECT_EQ(target, runner);
    EXPECT_TRUE(ace::empty());
}

// Reloading an unchanged count preserves all configured runner identities.
TEST_F(dispatcher_fixture, reload_same) {
    ace::cfg::g_config._runners_amount = 3;
    ASSERT_TRUE(ace::reload());
    auto discover = [] {
        std::vector<ace::core::runner*> observed(3);
        for (std::size_t i = 0; i < observed.size(); ++i)
            ace::schedule(report_runner(observed, i));
        ace::run();
        return std::set<ace::core::runner*>(observed.begin(), observed.end());
    };
    const auto before = discover();
    ASSERT_EQ(3u, before.size());
    EXPECT_TRUE(ace::reload());
    // Selection order may change, but a no-op must keep every target valid.
    EXPECT_EQ(before, discover());
}

// Persistent workers process new batches after idle rounds on the same thread.
TEST_F(dispatcher_fixture, worker_round_lifecycle) {
    ace::cfg::g_config._runners_amount = 2;
    ASSERT_TRUE(ace::reload());
    std::vector<ace::core::runner*> targets(2);
    ace::schedule(report_runner(targets, 0));
    ace::schedule(report_runner(targets, 1));
    ace::run();
    ASSERT_NE(targets[0], targets[1]);
    auto* const main = ace::core::dispatcher::local_service_runner();
    auto* const worker = targets[0] == main ? targets[1] : targets[0];

    auto record = [](std::thread::id& id, int& round) -> ace::task {
        static thread_local int batches = 0;
        id = std::this_thread::get_id();
        round = ++batches;
        co_return;
    };
    std::thread::id first;
    for (int batch = 1; batch <= 4; ++batch) {
        // A run with no work gives the worker an idle cycle. The thread-local
        // counter also detects recreation if the OS happens to reuse the id.
        ace::run();
        ASSERT_TRUE(worker->quiescent());
        std::thread::id id;
        int round = 0;
        ace::schedule(record(id, round), worker);
        ace::run();
        EXPECT_TRUE(ace::empty());
        EXPECT_NE(std::this_thread::get_id(), id);
        if (batch == 1) first = id;
        EXPECT_EQ(first, id);
        EXPECT_EQ(batch, round);
    }
}

// Four scheduled tasks overlap on four distinct threads, including the run caller.
TEST_F(dispatcher_fixture, multi_runner_parallelism) {
    ace::cfg::g_config._runners_amount = 4;
    ASSERT_TRUE(ace::reload());
    std::mutex mutex;
    std::condition_variable ready;
    std::set<std::thread::id> threads;
    bool timed_out = false;
    auto rendezvous = [&]() -> ace::task {
        std::unique_lock lock(mutex);
        threads.insert(std::this_thread::get_id());
        ready.notify_all();
        // Requiring all tasks to be inside together rules out serial execution
        // on rotating threads. A bounded wait reports a regression without hanging.
        if (not ready.wait_for(lock, std::chrono::seconds(5), [&] {
            return threads.size() == 4 or timed_out;
        })) {
            timed_out = true;
            ready.notify_all();
        }
        co_return;
    };
    for (int i = 0; i < 4; ++i)
        ace::schedule(rendezvous());
    ace::run();

    EXPECT_FALSE(timed_out);
    EXPECT_EQ(4u, threads.size());
    EXPECT_TRUE(threads.contains(std::this_thread::get_id()));
    EXPECT_TRUE(ace::empty());
}

// A count change requested inside run is rejected, then applied from config once idle.
TEST_F(dispatcher_fixture, dispatcher_reload_during_run) {
    ace::cfg::g_config._runners_amount = 1;
    ASSERT_TRUE(ace::reload());
    auto* const original = ace::core::dispatcher::local_service_runner();
    bool accepted = true;
    ace::core::runner* resumed = nullptr;
    auto attempt = [&]() -> ace::task {
        accepted = ace::reload();
        resumed = co_await ace::get_runner{};
    };
    ace::schedule(attempt(), original);
    ace::cfg::g_config._runners_amount = 3;
    ace::run();
    EXPECT_FALSE(accepted);
    EXPECT_EQ(original, resumed);
    EXPECT_TRUE(ace::empty());

    // Retry the same configured count without modifying it after the rejection.
    ASSERT_TRUE(ace::reload());
    std::vector<ace::core::runner*> observed(3);
    for (std::size_t i = 0; i < observed.size(); ++i)
        ace::schedule(report_runner(observed, i));
    ace::run();
    EXPECT_EQ(3u, std::set<ace::core::runner*>(observed.begin(), observed.end()).size());
}

// A timer created before migration is armed on the destination and wakes there.
TEST_F(dispatcher_fixture, reattach_during_timeout) {
    ace::cfg::g_config._runners_amount = 2;
    ASSERT_TRUE(ace::reload());
    std::vector<ace::core::runner*> targets(2);
    ace::schedule(report_runner(targets, 0));
    ace::schedule(report_runner(targets, 1));
    ace::run();
    ASSERT_NE(targets[0], targets[1]);

    using clock = std::chrono::steady_clock;
    constexpr auto interval = std::chrono::milliseconds(2);
    std::thread::id source, destination, resumed;
    ace::core::runner* after_timer = nullptr;
    clock::duration elapsed{};
    auto migrate = [&]() -> ace::task {
        // A parked coroutine cannot issue reattach. Exercise the source clock,
        // then carry an unarmed future across the handoff before awaiting it.
        co_await ace::timeout(interval);
        source = std::this_thread::get_id();
        ace::timeout next{interval};
        co_await ace::reattach(targets[1]);
        destination = std::this_thread::get_id();
        const auto start = clock::now();
        co_await next;
        elapsed = clock::now() - start;
        resumed = std::this_thread::get_id();
        after_timer = co_await ace::get_runner{};
    };
    ace::schedule(migrate(), targets[0]);
    ace::run();
    EXPECT_NE(source, destination);
    EXPECT_EQ(destination, resumed);
    EXPECT_EQ(targets[1], after_timer);
    EXPECT_GE(elapsed, interval);
    EXPECT_TRUE(ace::empty());
}

// Migrated AND/OR observers must complete on the parent runner before it can destroy their frames.
TEST_F(dispatcher_fixture, composed_observers_return_after_explicit_migration) {
    ace::cfg::g_config._runners_amount = 3;
    ASSERT_TRUE(ace::reload());
    std::vector<ace::core::runner*> targets(3);
    for (std::size_t i = 0; i < targets.size(); ++i)
        ace::schedule(report_runner(targets, i));
    ace::run();
    ASSERT_NE(targets[0], targets[1]);
    ASSERT_NE(targets[0], targets[2]);
    ASSERT_NE(targets[1], targets[2]);

    int completed = 0;
    auto run = [&]() -> ace::task {
        for (int i = 0; i < 50; ++i) {
            co_await (ace::reattach(targets[1]) and ace::reattach(targets[2]));
            co_await (ace::reattach(targets[1]) and ace::reattach(targets[2]) and ace::reattach(targets[0]));
            // The losing OR branch may still be travelling to a foreign queue.
            co_await (ace::reattach(targets[1]) or ace::reattach(targets[2]));
            co_await (ace::reattach(targets[1]) or ace::reattach(targets[2]) or ace::reattach(targets[0]));
            if (co_await ace::get_runner{} == targets[0]) ++completed;
        }
    };
    ace::schedule(run(), targets[0]);
    ace::run();
    // Lost completion would leave the parent parked despite an idle dispatcher.
    EXPECT_EQ(completed, 50);
    EXPECT_TRUE(ace::empty());
}

namespace {
ace::task nested_hops(ace::core::runner* origin, ace::core::runner* target,
                      int depth, int& completed) {
    if (depth > 0) {
        co_await nested_hops(origin, target, depth - 1, completed);
    } else {
        for (int i = 0; i < 128; ++i) {
            co_await ace::reattach(target);
            EXPECT_EQ(target, co_await ace::get_runner{});
            co_await ace::reattach(origin);
            EXPECT_EQ(origin, co_await ace::get_runner{});
        }
    }
    // A forwarded router must restore the active runner at every level.
    EXPECT_EQ(origin, co_await ace::get_runner{});
    ++completed;
}
}

// Repeated nested waits must survive both sleeping workers and rapid cross-runner handoffs.
TEST_F(dispatcher_fixture, nested_migration_after_idle) {
    ace::cfg::g_config._runners_amount = 2;
    ASSERT_TRUE(ace::reload());
    std::vector<ace::core::runner*> targets(2);
    for (std::size_t i = 0; i < targets.size(); ++i)
        ace::schedule(report_runner(targets, i));
    ace::run();
    ASSERT_NE(targets[0], targets[1]);
    for (int i = 0; i < 8; ++i) {
        int completed = 0;
        // Allow idle workers to enter the blocking path, then alternate the origin.
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        auto* origin = targets[i % 2];
        ace::schedule(nested_hops(origin, targets[1 - i % 2], 16, completed), origin);
        ace::run();
        EXPECT_EQ(17, completed);
        EXPECT_TRUE(ace::empty());
    }
}

// Shutdown may publish cleanup to a different queue while discarding a suspended owner.
TEST_F(dispatcher_fixture, shutdown_discards_queued_cleanup_before_runner_destruction) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    ASSERT_EXIT({
        ace::cfg::g_config._runners_amount = 2;
        if (not ace::reload()) std::_Exit(1);
        std::vector<ace::core::runner*> owners(2);
        ace::schedule(report_runner(owners, 0));
        ace::schedule(report_runner(owners, 1));
        ace::run();
        if (owners[0] == owners[1]) std::_Exit(2);
        auto guarded = []() -> ace::task {
            auto mark = co_await ace::backup([] {
                try {
                    // The discarded node is still counted. Reentry here would
                    // wait for its own destruction and restart stopped workers.
                    ace::run();
                } catch (const std::logic_error&) {
                    std::fputs("owner released\n", stderr);
                }
            });
            auto cleanup = co_await ace::backup(simple_dispatched());
            co_await ace::suspend{};
        };
        auto task = guarded();
        task.awake();
        // Queue the suspended frame on the last runner, leaving the first idle.
        // Normal exit invokes the dispatcher destructor without another run().
        ace::schedule(std::move(task), std::max(owners[0], owners[1]));
        std::exit(0);
    }, ::testing::ExitedWithCode(0), "owner released");
}
