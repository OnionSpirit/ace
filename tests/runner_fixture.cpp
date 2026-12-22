#include <chrono>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <ace/ace.h>
#include <ace/core/runner.h>
#include <ace/futures/channel.h>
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

// Verifies that attach publishes runnable load and terminal execution removes it.
TEST_F(runner_fixture, load_tracks_attach_completion) {
    ace::core::runner runner;
    runner.attach(dummy_task());
    EXPECT_EQ(1u, runner.load());
    EXPECT_TRUE(runner.run());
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
    declined_redirect(ace::core::runner& runner, std::size_t& load)
        : source(runner), observed(load) {}

    struct router final : ace::runner_router {
        ace::core::runner& source;
        std::size_t& observed;
        bool redirected = false;
        router(ace::core::runner& runner, std::size_t& load)
            : source(runner), observed(load) {}
        bool redirect(ace::omni_node) override { redirected = true; return false; }
        ~router() override {
            if (redirected)
                observed = source.load();
        }
    };
    bool await_suspend(auto coroutine) {
        coroutine.promise()._runner_router = router {source, observed};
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
    co_await declined_redirect(runner, observed);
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
