#include <chrono>
#include <functional>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <ace/ace.h>
#include <ace/core/runner.h>
#include <ace/futures/channel.h>
#include <ace/futures/get_runner.h>
#include <ace/futures/timeout.h>

struct runner_fixture : ::testing::Test {
    static ace::task dummy_task() {
        co_return;
    }

    static ace::task suspending_task(ace::bus<int>& channel) {
        co_await ace::timeout(std::chrono::milliseconds(1));
        channel << 1;
    }

    static ace::task drain_channel(ace::bus<int>& channel, std::vector<int>& output) {
        while (not channel.empty())
            output.emplace_back(co_await channel.pull());
    }

    static std::vector<int> fetch(ace::bus<int>& channel) {
        std::vector<int> output;
        ace::schedule(drain_channel(channel, output));
        ace::run();
        EXPECT_TRUE(ace::empty());
        return output;
    }
};

// Verifies that attach() queues a task and run() executes it.
TEST_F(runner_fixture, attach_and_run) {
    ace::core::runner runner;
    runner.attach(dummy_task());
    EXPECT_FALSE(runner.empty());
    EXPECT_TRUE(runner.run());
    EXPECT_TRUE(runner.empty());
}

// Verifies that a newly constructed runner reports all task pools as empty.
TEST_F(runner_fixture, empty_all_pools) {
    ace::core::runner runner;
    EXPECT_TRUE(runner.empty());
}

// Verifies the address invariant shared by the runner and its local task pool.
TEST_F(runner_fixture, local_pool_shares_runner_address) {
    ace::core::runner original;
    EXPECT_EQ(static_cast<void*>(&original), static_cast<void*>(&original._pool));

    ace::core::runner moved(std::move(original));
    EXPECT_EQ(static_cast<void*>(&moved), static_cast<void*>(&moved._pool));
}

// Verifies that queued work makes empty() false until the task is processed.
TEST_F(runner_fixture, empty_with_tasks) {
    ace::core::runner runner;
    runner.attach(dummy_task());
    EXPECT_FALSE(runner.empty());
    runner.run();
    EXPECT_TRUE(runner.empty());
}

// Verifies that run() reports no progress when the runner has no work.
TEST_F(runner_fixture, run_returns_false_when_idle) {
    ace::core::runner runner;
    EXPECT_FALSE(runner.run());
}

// Verifies that moving a runner transfers its queued task to the destination.
TEST_F(runner_fixture, runner_move) {
    ace::core::runner source;
    source.attach(dummy_task());
    EXPECT_FALSE(source.empty());

    ace::core::runner destination(std::move(source));
    EXPECT_FALSE(destination.empty());
    EXPECT_TRUE(destination.run());
    EXPECT_TRUE(destination.empty());
}

// Verifies that a newly constructed runner publishes no runnable work.
TEST_F(runner_fixture, load_empty) {
    ace::core::runner runner;
    EXPECT_EQ(0u, runner.load());
}

// External and nested local attaches each count one node until its completion.
TEST_F(runner_fixture, load_tracks_attach_completion) {
    ace::core::runner runner;
    int calls = 0;
    auto child = [&]() -> ace::task {
        ++calls;
        EXPECT_EQ(1u, runner.load());
        co_return;
    };
    auto parent = [&]() -> ace::task {
        runner.attach(child());
        // The parent still counts and the child must be queued, never run inline.
        EXPECT_EQ(2u, runner.load());
        EXPECT_EQ(0, calls);
        co_return;
    };
    runner.attach(parent());
    EXPECT_EQ(1u, runner.load());
    EXPECT_TRUE(runner.run());
    // The external queue is now exhausted. Its empty probe ends this
    // pumping round and selects the local queue for the next one.
    EXPECT_EQ(0, calls);
    EXPECT_EQ(1u, runner.load());
    EXPECT_TRUE(runner.run());
    EXPECT_EQ(1, calls);
    EXPECT_EQ(0u, runner.load());
}

// Verifies that a standalone runner preserves and resumes a timer-suspended task.
TEST_F(runner_fixture, suspending_task_run) {
    ace::bus<int> channel;
    ace::core::runner runner;
    runner.attach(suspending_task(channel));

    // The thread-local clock advances with real time, so pumping without a
    // delay could finish before the 1 ms timer becomes eligible.
    for (int i = 0; i < 10; ++i) {
        runner.run();
        if (not channel.empty())
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    const auto result = fetch(channel);
    ASSERT_EQ(1u, result.size());
    EXPECT_EQ(1, result[0]);
}

namespace {

// Observe the public load exactly between a declined redirect and publication.
struct declined_redirect : ace::core::traits::future_traits<declined_redirect> {
    IMPORT_FUTURE_ENV(declined_redirect)
    ace::core::runner& source;
    std::size_t& observed;
    bool replace;
    declined_redirect(ace::core::runner& runner, std::size_t& load, bool replace_on_release)
        : source(runner), observed(load), replace(replace_on_release) {}

    struct replacement final : ace::runner_router {
        bool redirect(ace::omni_node) override {
            ADD_FAILURE() << "A router installed during cleanup escaped to the next dispatch";
            return false;
        }
    };

    struct router final : ace::runner_router {
        ace::core::runner& source;
        std::size_t& observed;
        ace::task::runner_router_slot_t* slot;
        bool redirected = false;
        router(ace::core::runner& runner, std::size_t& load, ace::task::runner_router_slot_t* target)
            : source(runner), observed(load), slot(target) {}
        bool redirect(ace::omni_node) override { redirected = true; return false; }
        ~router() override {
            if (not redirected) return;
            observed = source.load();
            // reset() clears the pointer before invoking the custom destructor.
            if (slot) *slot = replacement {};
        }
    };
    bool await_suspend(auto coroutine) {
        auto& slot = coroutine.promise()._runner_router;
        slot = router {source, observed, replace ? &slot : nullptr};
        return true;
    }
    void await_resume() {}
};

ace::task observe_declined_redirect(
    ace::core::runner& runner, std::size_t& observed, bool& finished, bool polling)
{
    if (polling) {
        co_await ace::futures::polling(true);
        co_await ace::suspend {};
    }
    // The first attempt also exercises the service queue when polling.
    for (bool replace : {true, false}) {
        observed = 0;
        co_await declined_redirect(runner, observed, replace);
        // Each continuation must see its own router retired before the
        // destination acquires a second reference to the runnable node.
        EXPECT_EQ(1u, observed);
        EXPECT_EQ(1u, runner.load());
    }
    finished = true;
}

} // namespace

// Verifies that a declined regular redirect never exposes a false quiescent gap.
TEST_F(runner_fixture, declined_redirect_retains_source_load) {
    ace::core::runner runner;
    std::size_t observed = 0;
    bool finished = false;
    runner.attach(observe_declined_redirect(runner, observed, finished, false));
    // runner::run() is a bounded pumping round; dispatcher::run() is the drain API.
    while (not runner.quiescent())
        runner.run();
    EXPECT_TRUE(finished);
    // The router destructor runs before reattach acquires the destination count.
    EXPECT_EQ(1u, observed);
    EXPECT_EQ(0u, runner.load());
}

// Verifies that polling redirects use the same uninterrupted load accounting.
TEST_F(runner_fixture, polling_declined_redirect_retains_source_load) {
    ace::core::runner runner;
    std::size_t observed = 0;
    bool finished = false;
    runner.attach(observe_declined_redirect(runner, observed, finished, true));
    // runner::run() is a bounded pumping round; dispatcher::run() is the drain API.
    while (not runner.quiescent())
        runner.run();
    EXPECT_TRUE(finished);
    EXPECT_EQ(1u, observed);
    EXPECT_EQ(0u, runner.load());
}

// Verifies direct yank can park and wake a channel without TLS runner setup.
TEST_F(runner_fixture, direct_yank_parks_channel_on_its_owner) {
    ace::core::runner owner;
    ace::bus<int> channel;
    int observed = 0;
    auto receive = [](ace::bus<int>& input, int& value) -> ace::task {
        value = co_await input.pull();
    };
    owner.attach(receive(channel, observed));
    ASSERT_TRUE(owner.yank());
    EXPECT_EQ(0u, owner.load());
    ASSERT_TRUE(channel.push(19));
    EXPECT_TRUE(owner.yank());
    EXPECT_EQ(19, observed);
    EXPECT_EQ(0u, owner.load());
}

namespace {

// Keep the accepted node until the test chooses which runner publishes it.
struct park_once : ace::core::traits::future_traits<park_once> {
    IMPORT_FUTURE_ENV(park_once)
    ace::omni_node& parked;
    explicit park_once(ace::omni_node& slot) : parked(slot) {}

    struct router final : ace::runner_router {
        ace::omni_node& parked;
        explicit router(ace::omni_node& slot) : parked(slot) {}
        bool redirect(ace::omni_node node) override {
            parked = node;
            return true;
        }
    };

    bool await_suspend(auto coroutine) {
        coroutine.promise()._runner_router = router{parked};
        return true;
    }
    void await_resume() {}
};

ace::task park_marker(ace::omni_node& slot, std::vector<int>& order, int id) {
    co_await park_once{slot};
    order.push_back(id);
}

ace::task record_marker(std::vector<int>& order, int id) {
    order.push_back(id);
    co_return;
}

} // namespace

// An accepting router owns the suspended node until it returns it to its runner.
TEST_F(runner_fixture, yank_with_router) {
    ace::core::runner owner;
    std::vector<int> order;
    ace::omni_node parked;
    owner.attach(park_marker(parked, order, 7));
    ASSERT_TRUE(owner.yank());
    ASSERT_TRUE(parked);
    // A parked task must neither keep the runner busy nor resume on its own.
    EXPECT_TRUE(owner.quiescent());
    EXPECT_FALSE(owner.run());
    EXPECT_TRUE(order.empty());

    ace::core::runner::reattach(parked, &owner);
    EXPECT_FALSE(parked);
    EXPECT_EQ(1u, owner.load());
    EXPECT_TRUE(owner.yank());
    EXPECT_EQ((std::vector<int>{7}), order);
    EXPECT_TRUE(owner.quiescent());
}

namespace {

struct retained_registration {
    ace::omni_node node;
    bool retired {};
    int canceled {};
    std::thread::id retired_on;
};

struct retained_wait : ace::core::traits::future_traits<retained_wait> {
    IMPORT_FUTURE_ENV(retained_wait)
    retained_registration& registration;

    explicit retained_wait(retained_registration& state) : registration(state) {}

    struct router final : ace::runner_router {
        retained_registration& registration;
        bool active {};

        explicit router(retained_registration& state) : registration(state) {}

        bool redirect(ace::omni_node node) override {
            ace::core::runner::retain_operation(node);
            registration.node = node;
            active = true;
            return true;
        }

        void cancel() override {
            ++registration.canceled;
            if (registration.node)
                ace::core::runner::resume_operation(std::exchange(registration.node, {}));
        }

        ~router() override {
            if (active) {
                registration.retired = true;
                registration.retired_on = std::this_thread::get_id();
            }
        }
    };

    bool await_suspend(auto coroutine) {
        coroutine.promise()._runner_router = router{registration};
        return true;
    }

    void await_resume() {}
};

ace::task retained_marker(retained_registration& registration, bool& resumed) {
    co_await retained_wait{registration};
    resumed = true;
}

} // namespace

// Foreign publication keeps an arbitrary operation's router alive until owner dequeue.
TEST_F(runner_fixture, retained_operation_retires_on_owner_after_foreign_publication) {
    ace::core::runner owner;
    retained_registration registration;
    bool resumed {};
    owner.attach(retained_marker(registration, resumed));
    ASSERT_TRUE(owner.yank());
    ASSERT_TRUE(registration.node);
    EXPECT_FALSE(registration.retired);
    EXPECT_TRUE(owner.quiescent());
    std::thread publisher([&] {
        ace::core::runner::resume_operation(std::exchange(registration.node, {}));
    });
    publisher.join();
    // The operation may still be canceled between notification and owner dequeue.
    EXPECT_FALSE(registration.retired);
    EXPECT_FALSE(resumed);
    ASSERT_TRUE(owner.yank());
    EXPECT_TRUE(resumed);
    EXPECT_TRUE(registration.retired);
    EXPECT_EQ(std::this_thread::get_id(), registration.retired_on);
    EXPECT_TRUE(owner.quiescent());
}

// Canceling an already-published retained operation touches its live router once.
TEST_F(runner_fixture, retained_operation_cancel_after_publication_stays_on_owner) {
    ace::core::runner owner;
    retained_registration registration;
    bool resumed {};
    auto task = retained_marker(registration, resumed);
    auto observer = task.observe();
    owner.attach(std::move(task));
    ASSERT_TRUE(owner.yank());
    std::thread publisher([&] {
        ace::core::runner::resume_operation(std::exchange(registration.node, {}));
    });
    publisher.join();
    observer.cancel();
    EXPECT_EQ(1, registration.canceled);
    EXPECT_TRUE(registration.retired);
    ASSERT_TRUE(owner.yank());
    EXPECT_FALSE(resumed);
    EXPECT_TRUE(registration.retired);
    EXPECT_EQ(std::this_thread::get_id(), registration.retired_on);
    EXPECT_TRUE(owner.quiescent());
    EXPECT_FALSE(owner.yank());
}

// Local front and back reattachments run in priority order ahead of external work.
TEST_F(runner_fixture, reattach_local_front_and_back) {
    ace::core::runner owner;
    std::vector<int> order;
    ace::omni_node first, second, priority;
    owner.attach(park_marker(first, order, 1));
    owner.attach(park_marker(second, order, 2));
    owner.attach(park_marker(priority, order, 3));
    ASSERT_TRUE(owner.run());
    ASSERT_TRUE(owner.quiescent());

    // An external marker queued first distinguishes local appends from MPSC pushes.
    owner.attach(record_marker(order, 4));
    ace::core::runner::reattach(first, &owner);
    ace::core::runner::reattach(second, &owner);
    ace::core::runner::reattach_front(priority, &owner);
    EXPECT_FALSE(first);
    EXPECT_FALSE(second);
    EXPECT_FALSE(priority);
    EXPECT_EQ(4u, owner.load());
    EXPECT_TRUE(owner.run());
    EXPECT_EQ((std::vector<int>{3, 1, 2, 4}), order);
    EXPECT_TRUE(owner.quiescent());
}

// A foreign runner publishes both wakeups into the owner's FIFO insertion queue.
TEST_F(runner_fixture, reattach_foreign_front_and_back) {
    ace::core::runner owner, publisher;
    std::vector<int> order;
    ace::omni_node first, second, local;
    owner.attach(park_marker(first, order, 1));
    owner.attach(park_marker(second, order, 2));
    owner.attach(park_marker(local, order, 3));
    ASSERT_TRUE(owner.run());
    ASSERT_TRUE(owner.quiescent());

    auto publish = [&]() -> ace::task {
        ace::core::runner::reattach(first);
        ace::core::runner::reattach_front(second);
        co_return;
    };
    publisher.attach(publish());
    std::jthread worker([&] { publisher.run(); });
    worker.join();
    EXPECT_FALSE(first);
    EXPECT_FALSE(second);
    EXPECT_TRUE(publisher.quiescent());
    EXPECT_EQ(2u, owner.load());
    EXPECT_TRUE(order.empty());

    // A later local append still runs before both cross-runner wakeups. A
    // remote front request cannot jump ahead of the first external publication.
    ace::core::runner::reattach(local, &owner);
    EXPECT_TRUE(owner.run());
    EXPECT_EQ((std::vector<int>{3, 1, 2}), order);
    EXPECT_TRUE(owner.quiescent());
}

// Both reattach paths reject a null node and a node with no coroutine.
TEST_F(runner_fixture, reattach_idle_context) {
    ace::omni_node missing;
    EXPECT_THROW(ace::core::runner::reattach(missing), std::runtime_error);
    EXPECT_THROW(ace::core::runner::reattach_front(missing), std::runtime_error);

    ace::task::runner_pool_t::node_t idle{};
    ace::omni_node node{&idle};
    // Failed publication must leave the caller's node intact.
    EXPECT_THROW(ace::core::runner::reattach(node), std::runtime_error);
    EXPECT_EQ(&idle, node.as<ace::task::runner_pool_t::node_t>());
    EXPECT_THROW(ace::core::runner::reattach_front(node), std::runtime_error);
    EXPECT_EQ(&idle, node.as<ace::task::runner_pool_t::node_t>());
}

// Each attach variant reserves one runnable slot, released by its own terminal yank.
TEST_F(runner_fixture, attach_and_attach_front_publish_each_task) {
    ace::core::runner owner;
    owner.attach(dummy_task());
    EXPECT_EQ(1u, owner.load());
    owner.attach_front(dummy_task());
    EXPECT_EQ(2u, owner.load());
    // Step separately to catch a double release hidden by a final empty check.
    ASSERT_TRUE(owner.yank());
    EXPECT_EQ(1u, owner.load());
    ASSERT_TRUE(owner.yank());
    EXPECT_EQ(0u, owner.load());
    EXPECT_TRUE(owner.empty());
}

// A canceled node is retired without entering its body and frees its frame.
TEST_F(runner_fixture, yank_non_resumable) {
    ace::core::runner owner;
    auto body = [](std::shared_ptr<int> token) -> ace::task {
        ADD_FAILURE() << "Canceled task ran with token " << *token;
        co_return;
    };
    auto token = std::make_shared<int>(42);
    std::weak_ptr<int> lifetime = token;
    auto task = body(std::move(token));
    auto observer = task.observe();
    owner.attach(std::move(task));
    observer.cancel();
    // The queued frame owns the only remaining strong reference until dequeue.
    EXPECT_FALSE(lifetime.expired());
    EXPECT_EQ(1u, owner.load());
    EXPECT_TRUE(owner.yank());
    EXPECT_TRUE(lifetime.expired());
    EXPECT_TRUE(owner.quiescent());
    EXPECT_TRUE(owner.empty());
}

// A polling task stays in the service pool across repeated incomplete polls.
TEST_F(runner_fixture, yank_polling_and_yank_service) {
    ace::core::runner owner;
    int polls = 0;
    auto service = [&]() -> ace::task {
        co_await ace::futures::polling(true);
        co_await ace::suspend{};
        ++polls;
        co_await ace::suspend{};
        ++polls;
    };
    owner.attach(service());
    ASSERT_TRUE(owner.yank());
    ASSERT_TRUE(owner.is_polling());
    EXPECT_EQ(0, polls);
    // Restrict both steps to the service pool so a regular requeue is visible.
    ASSERT_TRUE(owner.yank_service());
    EXPECT_EQ(1, polls);
    EXPECT_EQ(1u, owner.load());
    EXPECT_TRUE(owner.is_polling());
    EXPECT_TRUE(owner.yank_service());
    EXPECT_EQ(2, polls);
    EXPECT_FALSE(owner.yank_service());
    EXPECT_TRUE(owner.empty());
    EXPECT_TRUE(owner.quiescent());
}

// Empty probes return null both before and after consuming an external insertion.
TEST_F(runner_fixture, fetch_task_node_empty) {
    ace::core::runner owner;
    EXPECT_FALSE(owner.fetch_task_node());
    std::vector<int> order;
    owner.attach(record_marker(order, 5));
    // yank() consumes the fetched node and balances the published load.
    ASSERT_TRUE(owner.yank());
    EXPECT_EQ((std::vector<int>{5}), order);
    EXPECT_FALSE(owner.fetch_task_node());
    EXPECT_FALSE(owner.fetch_task_node());
    EXPECT_TRUE(owner.quiescent());
}

// One run processes exactly 128 regular ready tasks and leaves the next queued.
TEST_F(runner_fixture, run_processes_128) {
    ace::core::runner owner;
    std::vector<int> order;
    for (int id = 0; id < 129; ++id)
        owner.attach(record_marker(order, id));
    ASSERT_TRUE(owner.run());
    ASSERT_EQ(128u, order.size());
    EXPECT_EQ(1u, owner.load());
    // The boundary task must survive until the next round in FIFO order.
    EXPECT_TRUE(owner.run());
    ASSERT_EQ(129u, order.size());
    for (int id = 0; id < 129; ++id)
        EXPECT_EQ(id, order[id]);
    EXPECT_TRUE(owner.quiescent());
    EXPECT_FALSE(owner.run());
}

namespace {
ace::async<int> inspect_typed_runner(ace::core::runner*& observed) {
    observed = co_await ace::get_runner{};
    co_return 42;
}
ace::task submit_to_foreign(ace::core::runner& target, ace::core::runner*& observed, bool front) {
    if (front) target.attach_front(inspect_typed_runner(observed));
    else target.attach(inspect_typed_runner(observed));
    co_return;
}
ace::task moved_waiter(ace::core::runner*& observed, ace::bus<int>& channel, bool& finished) {
    observed = co_await ace::get_runner{};
    co_await channel.pull();
    finished = true;
}
}

// Typed carriers bind to their target when submitted externally or from another runner.
TEST_F(runner_fixture, typed_attachment_uses_target_runner) {
    for (bool front : {false, true}) {
        ace::core::runner target;
        ace::core::runner* observed = nullptr;
        if (front) target.attach_front(inspect_typed_runner(observed));
        else target.attach(inspect_typed_runner(observed));
        while (target.run()) {}
        EXPECT_EQ(&target, observed);
        observed = nullptr;
        ace::core::runner source;
        source.attach(submit_to_foreign(target, observed, front));
        while (source.run()) {}
        EXPECT_EQ(nullptr, observed);
        while (target.run()) {}
        EXPECT_EQ(&target, observed);
    }
}

// Moving queued tasks updates their identity before they register a channel wait.
TEST_F(runner_fixture, moved_runner_rebinds_waiters_and_self_move) {
    ace::bus<int> channel;
    bool finished = false;
    ace::core::runner* observed = nullptr;
    ace::core::runner source;
    source.attach(moved_waiter(observed, channel, finished));
    ace::core::runner destination(std::move(source));
    auto& same = destination;
    destination = std::move(same);
    while (destination.run()) {}
    EXPECT_EQ(&destination, observed);
    EXPECT_FALSE(finished);
    channel << 1;
    while (destination.run()) {}
    EXPECT_TRUE(finished);
    EXPECT_EQ(0u, destination.load());

    // The moved-from runner still owns a valid empty insertion queue.
    int reused = 0;
    auto increment = [](int& count) -> ace::task { ++count; co_return; };
    source.attach(increment(reused));
    source.attach(increment(reused));
    while (source.run()) {}
    EXPECT_EQ(2, reused);
    EXPECT_EQ(0u, source.load());
}

// Replacing a populated runner destroys its old queued coroutine exactly once.
TEST_F(runner_fixture, runner_move_assignment_releases_old_tasks) {
    struct token { int& destroyed; ~token() { ++destroyed; } };
    auto hold = [](std::unique_ptr<token> value) -> ace::task { co_return; };
    int destroyed = 0;
    ace::core::runner destination;
    auto parked_locally = [](std::unique_ptr<token> value) -> ace::task {
        co_await ace::suspend{};
    };
    destination.attach(parked_locally(std::make_unique<token>(destroyed)));
    // Move one task into the local queue before adding an insertion task.
    ASSERT_TRUE(destination.yank());
    destination.attach(hold(std::make_unique<token>(destroyed)));
    ace::core::runner source;
    source.attach(dummy_task());
    destination = std::move(source);
    EXPECT_EQ(2, destroyed);
    while (destination.run()) {}
    EXPECT_EQ(0u, destination.load());
}

// Destruction retires unfinished tasks from both local and service polling queues.
TEST_F(runner_fixture, destruction_releases_all_queued_tasks) {
    struct token { int& destroyed; ~token() { ++destroyed; } };
    auto hold = [](std::unique_ptr<token> value, bool polling) -> ace::task {
        if (polling) co_await ace::futures::polling(true);
        co_await ace::suspend{};
    };
    for (bool polling : {false, true}) {
        int destroyed = 0;
        {
            ace::core::runner owner;
            owner.attach(hold(std::make_unique<token>(destroyed), polling));
            ASSERT_TRUE(owner.yank());
            EXPECT_EQ(0, destroyed);
            EXPECT_FALSE(owner.empty());
        }
        EXPECT_EQ(1, destroyed);
    }
}

// Invalid task objects fail before their empty coroutine handles are dereferenced.
TEST_F(runner_fixture, idle_attachment_is_rejected) {
    ace::core::runner runner;
    EXPECT_THROW(runner.attach(ace::task{}), std::invalid_argument);
    EXPECT_THROW(runner.attach_front(ace::task{}), std::invalid_argument);
    EXPECT_THROW(ace::schedule(ace::task{}, &runner), std::invalid_argument);
    EXPECT_EQ(0u, runner.load());
}

// A failed carrier allocation leaves no runnable node and releases its moved payload.
TEST_F(runner_fixture, carrier_allocation_failure_rolls_back_attachment) {
    struct token { int& destroyed; ~token() { ++destroyed; } };
    auto valued = [](std::unique_ptr<token> value) -> ace::async<int> { co_return 42; };
    const auto saved_limit = ace::cfg::g_config._max_allocation_size;
    const auto saved_breach = ace::cfg::g_config._breach_memory_limit;
    for (bool front : {false, true}) {
        ace::core::runner runner;
        int destroyed = 0;
        auto task = valued(std::make_unique<token>(destroyed));
        ace::cfg::g_config._max_allocation_size = 1;
        ace::cfg::g_config._breach_memory_limit = false;
        if (front) EXPECT_THROW(runner.attach_front(std::move(task)), std::bad_alloc);
        else EXPECT_THROW(runner.attach(std::move(task)), std::bad_alloc);
        ace::cfg::g_config._max_allocation_size = saved_limit;
        ace::cfg::g_config._breach_memory_limit = saved_breach;
        // Destruction may happen during failed parameter initialization or task cleanup.
        task = {};
        EXPECT_EQ(1, destroyed);
        EXPECT_EQ(0u, runner.load());
        runner.attach(dummy_task());
        while (runner.run()) {}
        EXPECT_TRUE(runner.empty());
    }
}

// Attaching a task that was already driven to a wait must dispatch its existing router.
TEST_F(runner_fixture, attach_preserves_preinstalled_router) {
    for (bool front : {false, true}) {
        ace::core::runner owner;
        std::vector<int> order;
        ace::omni_node parked;
        auto task = park_marker(parked, order, 7);
        task.awake();
        if (front) owner.attach_front(std::move(task));
        else owner.attach(std::move(task));
        ASSERT_TRUE(owner.yank());
        ASSERT_TRUE(parked);
        EXPECT_TRUE(order.empty());
        ace::core::runner::reattach(parked);
        while (owner.run()) {}
        EXPECT_EQ((std::vector<int>{7}), order);
    }
}

// Cover a notification before wait, a parked worker, and the race between these paths.
TEST_F(runner_fixture, wake_epoch_survives_wait_registration) {
    ace::core::runner owner;
    // The wait state occupies a former padding slot in the public decomposition.
    [[maybe_unused]] auto& [pad0, pool, service, pad1, insert, waiting, load,
                            wake, activity, external, retained, pull] = owner;
    std::atomic_int ready {};
    std::atomic_int finished {};
    constexpr int rounds = 2000;
    std::thread worker([&] {
        for (int i = 1; i <= rounds; ++i) {
            const auto observed = owner.wake_epoch();
            ready.store(i, std::memory_order_release);
            if (i == 1) {
                // Force notify to precede the waiter's first epoch check.
                while (owner.wake_epoch() == observed) std::this_thread::yield();
            }
            owner.wait_for_work(observed);
            finished.store(i, std::memory_order_release);
        }
    });
    for (int i = 1; i <= rounds; ++i) {
        while (ready.load(std::memory_order_acquire) != i) std::this_thread::yield();
        if (i % 200 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        owner.notify_worker();
    }
    worker.join();
    EXPECT_EQ(rounds, finished.load());
}

namespace {
// Park real tasks without the dispatcher so advance() alone controls delivery time.
struct wheel_tasks {
    std::vector<int> order;
    ace::omni_node parked;
    ace::core::runner owner;

    ace::omni_node park(int id) {
        parked.reset();
        owner.attach(park_marker(parked, order, id));
        while (not owner.quiescent()) owner.run();
        EXPECT_TRUE(parked);
        return parked;
    }

    void drain() {
        while (not owner.quiescent()) owner.run();
    }
};
}

// A single jump over a wheel wrap must use the hand at the cascade, not the old hand.
TEST_F(runner_fixture, wheel_delivers_on_exact_deadline_across_wraps) {
    using namespace std::chrono_literals;
    wheel_tasks tasks;
    ace::services::hierarchical_time_wheel wheel(1ms, 4);
    // A real distant deadline keeps registration independent of host scheduling latency.
    const auto start = wheel.current_time() + 1min;
    auto* anchor = wheel.subscribe_at(tasks.park(0), start);
    ASSERT_NE(nullptr, anchor);
    EXPECT_EQ(0u, wheel.advance(start - 1ns));
    EXPECT_EQ(1u, wheel.advance(start));
    tasks.drain();
    // Advance off the origin, then exercise both sides of two cascade boundaries.
    const auto origin = start + 1ms;
    EXPECT_EQ(0u, wheel.advance(origin));
    constexpr int ticks[] = {1, 3, 4, 5, 15, 16, 17, 63, 64, 65};
    for (int tick : ticks)
        ASSERT_NE(nullptr, wheel.subscribe_at(tasks.park(tick), origin + tick * 1ms));
    for (int tick : ticks) {
        const auto due = origin + tick * 1ms;
        EXPECT_EQ(0u, wheel.advance(due - 1ns)) << tick;
        EXPECT_EQ(1u, wheel.advance(due)) << tick;
        tasks.drain();
    }
    // Drain late deliveries on a failing build before checking the final list.
    wheel.advance(origin + 1s);
    tasks.drain();
    EXPECT_TRUE(wheel.empty());
    EXPECT_EQ((std::vector<int>{0, 1, 3, 4, 5, 15, 16, 17, 63, 64, 65}), tasks.order);
}

// A non-unit tick can contain several deadlines in reverse registration order.
TEST_F(runner_fixture, wheel_partial_slot_and_cancellation) {
    using namespace std::chrono_literals;
    wheel_tasks tasks;
    ace::services::hierarchical_time_wheel wheel(10ms, 4);
    const auto start = wheel.current_time() + 1min;
    wheel.subscribe_at(tasks.park(7), start + 7ms);
    auto* canceled = wheel.subscribe_at(tasks.park(5), start + 5ms);
    wheel.subscribe_at(tasks.park(2), start + 2ms);
    EXPECT_EQ(0u, wheel.advance(start + 1ms));
    // The node must survive every cascade with its cancellation identity intact.
    wheel.detach(canceled);
    tasks.drain();
    EXPECT_EQ(1u, wheel.advance(start + 2ms));
    tasks.drain();
    EXPECT_EQ(0u, wheel.advance(start + 7ms - 1ns));
    EXPECT_EQ(1u, wheel.advance(start + 7ms));
    wheel.advance(start + 1s);
    tasks.drain();
    EXPECT_EQ((std::vector<int>{5, 2, 7}), tasks.order);
    EXPECT_TRUE(wheel.empty());
}

// Repeating advance at the same instant must service the tail of a budget-limited slot.
TEST_F(runner_fixture, wheel_retries_same_deadline_after_budget) {
    using namespace std::chrono_literals;
    wheel_tasks tasks;
    ace::services::hierarchical_time_wheel wheel(1ms, 16);
    const auto due = wheel.current_time() + 1min;
    for (int i = 0; i < 1025; ++i) wheel.subscribe_at(tasks.park(i), due);
    EXPECT_EQ(1024u, wheel.advance(due));
    EXPECT_FALSE(wheel.empty());
    EXPECT_EQ(1u, wheel.advance(due));
    wheel.advance(due + 1s);
    wheel.advance(due + 1s);
    tasks.drain();
    EXPECT_TRUE(wheel.empty());
    ASSERT_EQ(1025u, tasks.order.size());
    for (int i = 0; i < 1025; ++i) EXPECT_EQ(i, tasks.order[i]);
}

namespace {
// A timer router may touch other timers when reattachment retires it.
struct on_expiry : ace::core::traits::future_traits<on_expiry> {
    IMPORT_FUTURE_ENV(on_expiry)
    ace::services::hierarchical_time_wheel& wheel;
    ace::services::timepoint_t due;
    const std::function<void()>& action;

    on_expiry(ace::services::hierarchical_time_wheel& clock, ace::services::timepoint_t deadline,
              const std::function<void()>& callback) : wheel(clock), due(deadline), action(callback) {}

    struct router final : ace::runner_router {
        on_expiry& wait;
        bool active {};
        explicit router(on_expiry& owner) : wait(owner) {}
        bool redirect(ace::omni_node node) override {
            active = wait.wheel.subscribe_at(node, wait.due) != nullptr;
            return true;
        }
        ~router() override {
            if (active) wait.action();
        }
    };
    bool await_suspend(auto coroutine) {
        coroutine.promise()._runner_router = router{*this};
        return true;
    }
    void await_resume() {}
};
}

// A timer cancelled by the preceding router must not also be delivered as expired.
TEST_F(runner_fixture, wheel_router_can_detach_next_timer) {
    using namespace std::chrono_literals;
    wheel_tasks tasks;
    ace::services::hierarchical_time_wheel wheel(1ms, 16);
    const auto due = wheel.current_time() + 1min;
    ace::services::timer_node* peer = nullptr;
    const std::function<void()> cancel = [&] { wheel.detach(std::exchange(peer, nullptr)); };
    auto first = [&]() -> ace::task {
        co_await on_expiry(wheel, due, cancel);
        tasks.order.push_back(1);
    };
    tasks.owner.attach(first());
    tasks.drain();
    peer = wheel.subscribe_at(tasks.park(2), due);
    wheel.subscribe_at(tasks.park(3), due);
    EXPECT_EQ(2u, wheel.advance(due));
    tasks.drain();
    EXPECT_EQ(nullptr, peer);
    EXPECT_TRUE(wheel.empty());
    EXPECT_EQ((std::vector<int>{2, 1, 3}), tasks.order);
}

// A relative timer retains the precise registration phase through a cascade.
TEST_F(runner_fixture, wheel_relative_preserves_registration_phase) {
    using namespace std::chrono_literals;
    wheel_tasks tasks;
    ace::services::hierarchical_time_wheel wheel(1ms, 4);
    auto task = tasks.park(1);
    const auto before = std::chrono::steady_clock::now();
    wheel.subscribe(task, 17ms);
    const auto after = std::chrono::steady_clock::now();
    // Bound the actual registration without assuming anything about OS wake-up latency.
    EXPECT_EQ(0u, wheel.advance(before + 17ms - 1ns));
    EXPECT_EQ(1u, wheel.advance(after + 17ms));
    wheel.advance(after + 1s);
    tasks.drain();
    EXPECT_EQ((std::vector<int>{1}), tasks.order);
    EXPECT_TRUE(wheel.empty());
}

// The registration phase must remain nonnegative even before the steady-clock epoch.
TEST_F(runner_fixture, wheel_floor_preserves_negative_phase) {
    using namespace std::chrono_literals;
    const auto before_epoch = std::chrono::steady_clock::time_point{} - 1ns;
    EXPECT_EQ(-1ms, ace::services::floor_to_tick(before_epoch).time_since_epoch());
}

// A callback during a multi-tick advance must see matching cursor and hand positions.
TEST_F(runner_fixture, wheel_router_can_register_during_jump) {
    using namespace std::chrono_literals;
    wheel_tasks tasks;
    ace::services::hierarchical_time_wheel wheel(1ms, 16);
    const auto start = wheel.current_time() + 1min;
    auto second = tasks.park(2);
    const std::function<void()> subscribe = [&] { wheel.subscribe_at(second, start + 10ms); };
    auto first = [&]() -> ace::task {
        co_await on_expiry(wheel, start + 2ms, subscribe);
        tasks.order.push_back(1);
    };
    tasks.owner.attach(first());
    tasks.drain();
    EXPECT_EQ(0u, wheel.advance(start));
    EXPECT_EQ(1u, wheel.advance(start + 5ms));
    tasks.drain();
    EXPECT_EQ(0u, wheel.advance(start + 10ms - 1ns));
    EXPECT_EQ(1u, wheel.advance(start + 10ms));
    wheel.advance(start + 1s);
    tasks.drain();
    EXPECT_TRUE(wheel.empty());
    EXPECT_EQ((std::vector<int>{1, 2}), tasks.order);
}
