#include <algorithm>
#include <array>
#include <barrier>
#include <cerrno>
#include <chrono>
#include <functional>
#include <linux/futex.h>
#include <memory>
#include <poll.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <ace/ace.h>
#include <ace/core/runner.h>
#include <ace/futures/channel.h>
#include <ace/futures/get_runner.h>
#include <ace/futures/reattach.h>
#include <ace/futures/timeout.h>
#include <nukes/dynamic/mpmc_freelist.h>
#include <nukes/dynamic/roaming_mpsc_queue.h>

// Naming the underlying nodes early must preserve the types accepted by existing routers.
static_assert(std::is_same_v<ace::omni_node, ace::core::tools::omniptr<
    ace::runner_pool_t::node_t, ace::insert_pool_t::node_t>>);
static_assert(std::is_same_v<ace::runner_pool_t, nukes::dynamic::reg_queue<ace::task>>);
static_assert(std::is_same_v<ace::insert_pool_t, nukes::dynamic::mpsc_queue<ace::task>>);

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
    const std::function<void()>* on_release;
    explicit park_once(ace::omni_node& slot, const std::function<void()>* callback = nullptr)
        : parked(slot), on_release(callback) {}

    struct router final : ace::runner_router {
        park_once& wait;
        bool active {};
        explicit router(park_once& owner) : wait(owner) {}
        bool redirect(ace::omni_node node) override {
            wait.parked = node;
            active = true;
            return true;
        }
        ~router() override {
            if (active and wait.on_release != nullptr) (*wait.on_release)();
        }
    };

    bool await_suspend(auto coroutine) {
        coroutine.promise()._runner_router = router{*this};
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

// Both priorities reserve one runnable slot. Only local front submissions may jump the queue.
TEST_F(runner_fixture, attach_and_attach_front_publish_each_task) {
    std::vector<int> order;
    ace::core::runner owner;
    owner.attach(record_marker(order, 1));
    EXPECT_EQ(1u, owner.load());
    owner.attach_front(record_marker(order, 2));
    EXPECT_EQ(2u, owner.load());
    // Step separately to catch a double release hidden by a final empty check.
    ASSERT_TRUE(owner.yank());
    EXPECT_EQ(1u, owner.load());
    ASSERT_TRUE(owner.yank());
    EXPECT_EQ(0u, owner.load());
    EXPECT_TRUE(owner.empty());
    EXPECT_EQ((std::vector<int>{1, 2}), order);

    order.clear();
    auto publish = [&]() -> ace::task {
        owner.attach(record_marker(order, 1));
        owner.attach_front(record_marker(order, 2));
        owner.attach_front(record_marker(order, 3));
        // The publisher and the external marker still count alongside the three new tasks.
        EXPECT_EQ(5u, owner.load());
        co_return;
    };
    owner.attach(publish());
    owner.attach(record_marker(order, 4));
    // A front submission must also switch the next pull away from the external queue.
    ASSERT_TRUE(owner.run());
    EXPECT_EQ((std::vector<int>{3, 2, 1, 4}), order);
    EXPECT_TRUE(owner.quiescent());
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

// A lone service with a deadline needs one poll per round, even on an empty task queue.
TEST_F(runner_fixture, run_yields_after_lone_deadline_poll) {
    ace::core::runner owner;
    int polls = 0;
    auto service = [&]() -> ace::task {
        co_await ace::futures::polling(true);
        co_await ace::suspend{};
        for (int i = 0; i < 2; ++i) {
            ++polls;
            ace::core::detail::poll_until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            co_await ace::suspend{};
        }
    };
    owner.attach(service());
    ASSERT_TRUE(owner.yank());
    const auto previous = ace::core::detail::poll_until;
    EXPECT_TRUE(owner.run());
    EXPECT_EQ(1, polls);
    // An explicit step must still resume a service despite its earlier hint.
    EXPECT_TRUE(owner.yank());
    EXPECT_EQ(2, polls);
    EXPECT_TRUE(owner.yank_service());
    ace::core::detail::poll_until = previous;
    EXPECT_TRUE(owner.quiescent());
}

// A service that publishes work must let the round consume it before using the deadline hint.
TEST_F(runner_fixture, deadline_poll_preserves_ready_work) {
    ace::core::runner owner;
    std::vector<int> order;
    const auto previous = ace::core::detail::poll_until;
    auto service = [&]() -> ace::task {
        co_await ace::futures::polling(true);
        co_await ace::suspend{};
        owner.attach(record_marker(order, 1));
        ace::core::detail::poll_until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        co_await ace::suspend{};
        order.push_back(2);
    };
    owner.attach(service());
    EXPECT_TRUE(owner.run());
    ace::core::detail::poll_until = previous;
    EXPECT_EQ((std::vector<int>{1, 2}), order);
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

// A waiting service may back off only after ordinary external work has drained.
TEST_F(runner_fixture, external_queue_prevents_polling_backoff) {
    ace::core::runner owner;
    bool stop = false;
    auto service = [&]() -> ace::task {
        co_await ace::futures::polling(true);
        while (not stop) co_await ace::suspend{};
    };
    owner.attach(service());
    ASSERT_TRUE(owner.yank());
    ASSERT_TRUE(owner.is_polling());

    // Outside run(), attach publishes through the same queue used by a remote runner.
    // Check both sides of a round boundary without a wall-clock threshold.
    for (int i = 0; i < 129; ++i) owner.attach(dummy_task());
    EXPECT_FALSE(owner.is_polling());
    EXPECT_TRUE(owner.run());
    EXPECT_FALSE(owner.is_polling());
    while (owner.load() > 1) owner.run();
    EXPECT_TRUE(owner.is_polling());
    stop = true;
    EXPECT_TRUE(owner.run());
    EXPECT_TRUE(owner.quiescent());
}

// The first ordinary task must interrupt a registered deadline sleep.
TEST_F(runner_fixture, external_task_interrupts_clock_wait) {
    bool stop = false;
    auto service = [&]() -> ace::task {
        co_await ace::futures::polling(true);
        while (not stop) co_await ace::suspend{};
    };
    ace::core::runner owner;
    owner.attach(service());
    ASSERT_TRUE(owner.yank());
    ASSERT_TRUE(owner.is_polling());

    // Model the interval between waiter registration and ppoll. Using a distant
    // expiration distinguishes a retained notification from the timer firing on its own.
    auto& wait = owner._waiting;
    wait.timer = ::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    ASSERT_GE(wait.timer, 0);
    const itimerspec later{{}, {3600, 0}};
    ASSERT_EQ(0, ::timerfd_settime(wait.timer, 0, &later, nullptr));
    wait.alarm.store(wait.timer);
    std::thread producer([&] { owner.attach(dummy_task()); });
    producer.join();
    pollfd event{wait.timer, POLLIN, 0};
    EXPECT_EQ(1, ::poll(&event, 1, 1000));
    EXPECT_NE(0, event.revents & POLLIN);
    wait.alarm.store(-1);
    stop = true;
    while (not owner.quiescent()) owner.run();
}

// Publication between the last idle check and a coarse wait must invalidate the expected value.
TEST_F(runner_fixture, external_task_interrupts_coarse_wait) {
    ace::core::runner owner;
    std::vector<int> order;
    auto& alarm = owner._waiting.alarm;
    using state = ace::core::runner::wait_state;
    alarm.store(state::waiting);
    std::thread([&] { owner.attach(record_marker(order, 1)); }).join();
    // The kernel must see a changed word even when no waiter existed at wake time.
    EXPECT_EQ(state::notified, alarm.load());
    std::thread([&] { owner.attach(record_marker(order, 2)); }).join();
    EXPECT_EQ(state::notified, alarm.exchange(state::idle));
    while (not owner.quiescent()) owner.run();
    EXPECT_EQ((std::vector<int>{1, 2}), order);
}

// An external publication must also wake a thread already sleeping on the registered word.
TEST_F(runner_fixture, coarse_wait_wakes_on_publication) {
    using state = ace::core::runner::wait_state;
    ace::core::runner owner;
    auto& alarm = owner._waiting.alarm;
    alarm.store(state::waiting);
    std::thread sender([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        owner.attach(dummy_task());
    });
    const timespec watchdog{2, 0};
    long result;
    do {
        result = ::syscall(SYS_futex, &alarm, FUTEX_WAIT_PRIVATE, state::waiting, &watchdog, nullptr, 0);
    } while (result == -1 and errno == EINTR);
    // A publisher that ran before the syscall leaves a retained wake instead.
    const auto error = errno;
    sender.join();
    EXPECT_TRUE(result == 0 or (result == -1 and error == EAGAIN));
    EXPECT_EQ(state::notified, alarm.exchange(state::idle));
    EXPECT_TRUE(owner.yank());
    EXPECT_TRUE(owner.quiescent());
}

// A stalled reattachment must not prevent a later publisher from waking the sleeping owner.
TEST_F(runner_fixture, clock_wake_survives_pending_publication) {
    bool stop = false;
    ace::core::runner owner;
    auto& wait = owner._waiting;
    wait.timer = ::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    ASSERT_GE(wait.timer, 0);
    const itimerspec later{{}, {3600, 0}};
    ASSERT_EQ(0, ::timerfd_settime(wait.timer, 0, &later, nullptr));
    std::vector<int> order;
    ace::omni_node parked;
    const std::function<void()> publish = [&] {
        // The previous publisher has counted its node, but its router is
        // still retiring. Only the new publication can deliver this wake.
        EXPECT_EQ(2u, owner.load());
        std::thread second([&] { owner.attach(record_marker(order, 2)); });
        second.join();
        pollfd event{wait.timer, POLLIN, 0};
        EXPECT_EQ(1, ::poll(&event, 1, 1000));
        EXPECT_NE(0, event.revents & POLLIN);
    };
    auto first = [&]() -> ace::task {
        co_await park_once{parked, &publish};
        order.push_back(1);
    };
    auto service = [&]() -> ace::task {
        co_await ace::futures::polling(true);
        while (not stop) co_await ace::suspend{};
    };
    owner.attach(first());
    owner.attach(service());
    ASSERT_TRUE(owner.yank());
    ASSERT_TRUE(owner.yank());
    ASSERT_TRUE(parked);
    ASSERT_TRUE(owner.is_polling());
    wait.alarm.store(wait.timer);
    ace::core::runner::reattach(parked);
    wait.alarm.store(-1);
    stop = true;
    while (not owner.quiescent()) owner.run();
    EXPECT_EQ((std::vector<int>{2, 1}), order);
}

// The dispatcher may suppress unused notifications only for its own activity epoch.
TEST_F(runner_fixture, external_activity_epoch_observes_both_transitions) {
    std::atomic<std::uint64_t> epoch{};
    ace::core::runner owner;
    owner.bind_activity_epoch(&epoch);
    std::thread producer([&] {
        epoch.wait(0);
        // A second publication while the runner is already active is not a transition.
        owner.attach(dummy_task());
    });
    owner.attach(dummy_task());
    producer.join();
    EXPECT_EQ(1u, epoch.load());
    while (not owner.quiescent()) owner.run();
    EXPECT_EQ(2u, epoch.load());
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

// The destination may complete a whole batch after the allocating runner and thread have exited.
TEST_F(runner_fixture, migrated_nodes_outlive_source_runner) {
    const auto baseline = ace::core::nukes_node_arena::outstanding_bytes();
    {
        ace::core::runner target;
        std::vector<int> completed(1025);
        auto migrate = [](ace::core::runner* destination, int& count) -> ace::task {
            co_await ace::reattach(destination);
            ++count;
        };
        std::thread producer([&] {
            ace::core::runner source;
            for (auto& count : completed) source.attach(migrate(&target, count));
            while (source.run()) {}
            EXPECT_TRUE(source.quiescent());
        });
        producer.join();
        ASSERT_EQ(completed.size(), target.load());
        // Submitting new work must not recycle a transferred node that has yet to run.
        target.attach(dummy_task());
        while (target.run()) {}
        EXPECT_TRUE(target.quiescent());
        for (auto count : completed) ASSERT_EQ(1, count);
    }
    EXPECT_EQ(baseline, ace::core::nukes_node_arena::outstanding_bytes());
}

// Each release runs arbitrary frame cleanup outside the pool gate, before reusing its slot.
TEST_F(runner_fixture, frame_destruction_can_attach_another_task) {
    struct callback {
        ace::core::runner& owner;
        std::vector<int>& order;
        ~callback() { owner.attach(record_marker(order, 2)); }
    };
    auto hold = [](std::unique_ptr<callback> value) -> ace::task {
        value->order.push_back(1);
        co_return;
    };
    std::vector<int> order;
    ace::core::runner owner;
    owner.attach(hold(std::make_unique<callback>(owner, order)));
    while (owner.run()) {}
    EXPECT_EQ((std::vector<int>{1, 2}), order);
    EXPECT_TRUE(owner.quiescent());
}

// A failed first page leaves the insertion dummy, task ownership and runner load intact.
TEST_F(runner_fixture, failed_task_page_allocation_can_retry) {
    for (bool front : {false, true}) {
        ace::core::runner owner;
        std::vector<int> order;
        auto task = record_marker(order, 1);
        ace::core::nukes_node_arena::fail_next_node_for_testing();
        if (front) EXPECT_THROW(owner.attach_front(std::move(task)), std::bad_alloc);
        else EXPECT_THROW(owner.attach(std::move(task)), std::bad_alloc);
        ASSERT_TRUE(task.is_exist());
        EXPECT_TRUE(owner.quiescent());
        owner.attach(std::move(task));
        while (owner.run()) {}
        EXPECT_EQ((std::vector<int>{1}), order);
    }
}

// Parking and moving a queue must keep the original allocation alive until its last task retires.
TEST_F(runner_fixture, roaming_queue_releases_foreign_task_storage) {
    const auto baseline = ace::core::nukes_node_arena::outstanding_bytes();
    int destroyed = 0;
    struct token { int& total; ~token() { ++total; } };
    auto hold = [](std::unique_ptr<token>) -> ace::task { co_return; };
    {
        nukes::dynamic::roaming_mpsc_queue<ace::task> waiters;
        {
            ace::insert_pool_t source;
            for (int i = 0; i < 513; ++i) {
                ASSERT_TRUE(source.push(hold(std::make_unique<token>(destroyed))));
                auto* node = source.pop_node();
                ASSERT_NE(nullptr, node);
                waiters.push_node(node);
            }
        }
        EXPECT_EQ(0, destroyed);
        nukes::dynamic::roaming_mpsc_queue<ace::task> moved(std::move(waiters));
        ace::task next;
        ASSERT_TRUE(moved.pop(next));
        // Popping transfers the coroutine to the caller, even after its source pool retires.
        EXPECT_EQ(0, destroyed);
    }
    EXPECT_EQ(513, destroyed);
    EXPECT_EQ(baseline, ace::core::nukes_node_arena::outstanding_bytes());
}

// Ordinary, concurrent and roaming queues may return task nodes on each other's behalf.
TEST_F(runner_fixture, task_freelists_share_ownership_and_preserve_raw_payload) {
    using node = ace::insert_pool_t::node_t;
    using pool = ace::insert_pool_t::mempool_t;
    const auto baseline = ace::core::nukes_node_arena::outstanding_bytes();
    {
        pool source;
        EXPECT_TRUE(source.empty());
        node* first = nullptr;
        ASSERT_TRUE(source.capture(first));
        std::vector<int> order;
        first->_data = record_marker(order, 7);
        node* saved = nullptr;
        ASSERT_TRUE(source.capture(saved));
        first->_next.store(saved);
        ASSERT_TRUE(source.raw_release(first));
        EXPECT_FALSE(source.empty());
        pool target(std::move(source));
        node* restored = nullptr;
        ASSERT_TRUE(target.capture(restored));
        EXPECT_EQ(first, restored);
        EXPECT_EQ(saved, restored->_next.load());
        ASSERT_TRUE(restored->_data.is_exist());
        restored->_data.awake();
        EXPECT_EQ((std::vector<int>{7}), order);
        EXPECT_TRUE(target.empty());
        // Returning the first slot while a page is live must not rewind the latter.
        ASSERT_TRUE(target.release(restored));
        ASSERT_TRUE(target.capture(restored));
        EXPECT_NE(saved, restored);
        EXPECT_FALSE(restored->_data.is_exist());
        ASSERT_TRUE(target.release(restored));
        ASSERT_TRUE(target.release(saved));
        EXPECT_EQ(nullptr, saved);
        EXPECT_FALSE(target.release(saved));
        EXPECT_FALSE(target.raw_release(nullptr));
        ASSERT_TRUE(source.capture(restored));
        ASSERT_TRUE(source.release(restored));
        source = std::move(target);
        ASSERT_TRUE(source.capture(restored));
        restored->_data = dummy_task();
        ace::runner_pool_t local{};
        local.push_node(ace::omni_node(restored));
        ace::task value;
        ASSERT_TRUE(local.pop(value));
        EXPECT_TRUE(value.is_exist());
        ASSERT_TRUE(local.push(std::move(value)));
        node* returned = ace::omni_node(local.pop_node());
        nukes::dynamic::mpmc_freelist<node> receiver;
        ASSERT_TRUE(receiver.release(returned));
        EXPECT_EQ(nullptr, returned);
    }
    EXPECT_EQ(baseline, ace::core::nukes_node_arena::outstanding_bytes());
}

// A raw return keeps its live task and allocation even if the original pool disappears first.
TEST_F(runner_fixture, foreign_raw_task_survives_source_retirement) {
    using node = ace::insert_pool_t::node_t;
    using pool = ace::insert_pool_t::mempool_t;
    const auto baseline = ace::core::nukes_node_arena::outstanding_bytes();
    int destroyed = 0;
    struct token { int& total; ~token() { ++total; } };
    auto hold = [](std::unique_ptr<token>) -> ace::task { co_return; };
    {
        pool receiver;
        node* first = nullptr;
        node* second = nullptr;
        {
            pool source;
            ASSERT_TRUE(source.capture(first));
            ASSERT_TRUE(source.capture(second));
            first->_data = hold(std::make_unique<token>(destroyed));
            second->_data = hold(std::make_unique<token>(destroyed));
            second->_next.store(first);
            ASSERT_TRUE(receiver.raw_release(first));
            ASSERT_TRUE(receiver.raw_release(second));
        }
        EXPECT_EQ(0, destroyed);
        node* live = nullptr;
        ASSERT_TRUE(receiver.capture(live));
        ASSERT_EQ(second, live);
        EXPECT_EQ(first, live->_next.load());
        ASSERT_TRUE(receiver.release(live));
        EXPECT_EQ(1, destroyed);
        // The other task is still resident in receiver and must retire with it.
    }
    EXPECT_EQ(2, destroyed);
    EXPECT_EQ(baseline, ace::core::nukes_node_arena::outstanding_bytes());
}

// Local raw returns preserve the regular link and coroutine across the original pool's teardown.
TEST_F(runner_fixture, regular_raw_task_retains_original_node) {
    using node = ace::runner_pool_t::node_t;
    using pool = ace::runner_pool_t::mempool_t;
    const auto baseline = ace::core::nukes_node_arena::outstanding_bytes();
    {
        std::vector<int> order;
        pool destination;
        node* first = nullptr;
        node* second = nullptr;
        {
            pool source;
            ASSERT_TRUE(source.capture(first));
            ASSERT_TRUE(source.capture(second));
            second->_data = record_marker(order, 9);
            second->_next = first;
            ASSERT_TRUE(destination.raw_release(second));
        }
        node* live = nullptr;
        ASSERT_TRUE(destination.capture(live));
        ASSERT_EQ(second, live);
        // The raw list needs its own link so the original regular node stays intact.
        EXPECT_EQ(first, live->_next);
        live->_data.awake();
        EXPECT_EQ((std::vector<int>{9}), order);
        EXPECT_TRUE(destination.release(first));
        EXPECT_TRUE(destination.release(live));
    }
    EXPECT_EQ(baseline, ace::core::nukes_node_arena::outstanding_bytes());
}

// Concurrent first captures and page growth cannot issue the same slot to two producers.
TEST_F(runner_fixture, concurrent_task_pages_preserve_exclusive_leases) {
    using node = ace::insert_pool_t::node_t;
    constexpr std::size_t participants = 4;
    const auto baseline = ace::core::nukes_node_arena::outstanding_bytes();
    {
        ace::insert_pool_t::mempool_t pool;
        std::array<std::array<node*, 513>, participants> leases{};
        std::barrier sync(participants);
        std::array<std::thread, participants> producers;
        for (std::size_t i = 0; i < participants; ++i) {
            producers[i] = std::thread([&, i] {
                sync.arrive_and_wait();
                for (auto& ptr : leases[i]) EXPECT_TRUE(pool.capture(ptr));
                sync.arrive_and_wait();
                if (i == 0) {
                    std::vector<node*> addresses;
                    for (auto& batch : leases)
                        addresses.insert(addresses.end(), batch.begin(), batch.end());
                    std::sort(addresses.begin(), addresses.end(), std::less<node*>{});
                    EXPECT_EQ(addresses.end(), std::adjacent_find(addresses.begin(), addresses.end()));
                }
                // Let a different thread return each batch after the exclusive-lease check.
                sync.arrive_and_wait();
                for (auto& ptr : leases[(i + 1) % participants]) EXPECT_TRUE(pool.release(ptr));
            });
        }
        for (auto& thread : producers) thread.join();
        EXPECT_FALSE(pool.empty());
    }
    EXPECT_EQ(baseline, ace::core::nukes_node_arena::outstanding_bytes());
}

// Returning an entire batch may overlap another producer's first page allocation.
TEST_F(runner_fixture, last_returns_overlap_new_task_captures) {
    using node = ace::insert_pool_t::node_t;
    using pool = ace::insert_pool_t::mempool_t;
    const auto baseline = ace::core::nukes_node_arena::outstanding_bytes();
    {
        std::barrier phase(2);
        pool origin;
        std::array<node*, 257> outgoing{};
        std::array<node*, 513> incoming{};
        std::thread consumer([&] {
            pool foreign;
            for (int round = 0; round < 32; ++round) {
                phase.arrive_and_wait();
                for (auto*& ptr : outgoing) EXPECT_TRUE(foreign.release(ptr));
                phase.arrive_and_wait();
            }
        });
        for (int round = 0; round < 32; ++round) {
            origin = pool{};
            for (auto*& ptr : outgoing) EXPECT_TRUE(origin.capture(ptr));
            phase.arrive_and_wait();
            for (auto*& ptr : incoming) EXPECT_TRUE(origin.capture(ptr));
            phase.arrive_and_wait();
            // Partial reuse and new pages must produce one distinct lease for each capture.
            std::sort(incoming.begin(), incoming.end(), std::less<node*>{});
            EXPECT_EQ(incoming.end(), std::adjacent_find(incoming.begin(), incoming.end()));
            for (auto*& ptr : incoming) EXPECT_TRUE(origin.release(ptr));
        }
        consumer.join();
    }
    EXPECT_EQ(baseline, ace::core::nukes_node_arena::outstanding_bytes());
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

// Due timers must catch up with fresh submissions without starving either FIFO or delaying service polls.
TEST_F(runner_fixture, wheel_delivery_shares_a_busy_round_with_external_work) {
    using namespace std::chrono_literals;
    constexpr int batch = 128;
    // Include both sides of the half-interval threshold, keeping total work fixed.
    for (int timers : {0, 7, 8, batch}) {
        SCOPED_TRACE(timers);
        wheel_tasks tasks;
        ace::services::hierarchical_time_wheel wheel(1ms, 256);
        const auto due = wheel.current_time() + 1min;
        std::vector<ace::omni_node> pending;
        for (int i = 0; i < batch; ++i) {
            auto node = tasks.park(i);
            if (i < timers) {
                ASSERT_NE(nullptr, wheel.subscribe_at(node, due));
            } else {
                pending.push_back(node);
            }
        }

        // Publish the same local backlog at the first service poll in each case.
        // Advancing explicitly makes the test independent of host timing.
        std::vector<std::size_t> polls;
        auto service = [&]() -> ace::task {
            co_await ace::futures::polling(true);
            for (int i = 0; i < batch / 16; ++i) {
                co_await ace::suspend{};
                polls.push_back(tasks.order.size());
                if (i != 0) continue;
                EXPECT_EQ(timers, wheel.advance(due));
                for (auto& node : pending) ace::core::runner::reattach(node);
            }
        };
        tasks.owner.attach(service());
        ASSERT_TRUE(tasks.owner.yank());
        ASSERT_TRUE(tasks.owner.is_polling());
        for (int i = batch; i < 2 * batch; ++i) tasks.owner.attach(record_marker(tasks.order, i));
        EXPECT_TRUE(tasks.owner.run());
        EXPECT_EQ(batch, tasks.order.size());
        tasks.drain();
        EXPECT_TRUE(tasks.owner.empty());
        EXPECT_TRUE(wheel.empty());
        ASSERT_EQ(2 * batch, tasks.order.size());
        EXPECT_EQ((std::vector<std::size_t>{16, 32, 48, 64, 80, 96, 112, 128}), polls);

        int local = 0, external = batch, local_streak = 0;
        for (int id : tasks.order) {
            auto& next = id < batch ? local : external;
            EXPECT_EQ(next, id);
            ++next;
            local_streak = id < batch ? local_streak + 1 : 0;
            if (external < 2 * batch) {
                EXPECT_LE(local_streak, 16);
            }
        }
        EXPECT_EQ(batch, local);
        EXPECT_EQ(2 * batch, external);
        const auto outside = [&](int start) {
            const auto first = tasks.order.begin() + start;
            return std::count_if(first, first + 16, [](int id) { return id >= batch; });
        };
        // Preserve the first full turns and restore ordinary rotation in the next round.
        for (int start : {0, batch}) {
            EXPECT_EQ(16, outside(start));
            EXPECT_EQ(0, outside(start + 16));
        }
        EXPECT_EQ(16, outside(batch + 32));
        for (int start = 32; start < batch; start += 16) {
            if (timers >= 8) {
                EXPECT_EQ(6, outside(start));
            } else {
                EXPECT_EQ(start % 32 == 0 ? 16 : 0, outside(start));
            }
        }
    }
}

// A producer that refills a drained FIFO must get a full first turn even during a timer burst.
TEST_F(runner_fixture, wheel_delivery_preserves_first_turn_after_external_refill) {
    using namespace std::chrono_literals;
    // Exhaust the queue both before and exactly at the end of a short turn.
    for (int tail : {1, 6}) {
        SCOPED_TRACE(tail);
        wheel_tasks tasks;
        ace::services::hierarchical_time_wheel wheel(1ms, 256);
        const auto due = wheel.current_time() + 1min;
        for (int i = 0; i < 128; ++i) {
            ASSERT_NE(nullptr, wheel.subscribe_at(tasks.park(i), due));
        }
        std::vector<ace::omni_node> refill;
        for (int i = 0; i < 16; ++i) refill.push_back(tasks.park(200 + i));
        auto service = [&]() -> ace::task {
            co_await ace::futures::polling(true);
            co_await ace::suspend{};
            EXPECT_EQ(128u, wheel.advance(due));
            co_await ace::suspend{};
            co_await ace::suspend{};
            // An empty external pop can poll the service before the next regular
            // boundary. A null publisher selects the external path without a race.
            for (auto& node : refill) ace::core::runner::reattach(node, {});
        };
        tasks.owner.attach(service());
        ASSERT_TRUE(tasks.owner.yank());
        for (int i = 0; i < 16 + tail; ++i) tasks.owner.attach(record_marker(tasks.order, 300 + i));
        tasks.drain();
        ASSERT_EQ(128 + 16 + 16 + tail, tasks.order.size());
        const auto first = std::find(tasks.order.begin(), tasks.order.end(), 200);
        ASSERT_GE(tasks.order.end() - first, 16);
        for (int i = 0; i < 16; ++i) EXPECT_EQ(200 + i, first[i]);
    }
}

// Losing the local backlog must also cancel an early return from the external FIFO.
TEST_F(runner_fixture, wheel_delivery_restores_rotation_after_local_drain) {
    using namespace std::chrono_literals;
    for (int timers : {8, 16}) {
        SCOPED_TRACE(timers);
        wheel_tasks tasks;
        ace::services::hierarchical_time_wheel wheel(1ms, 256);
        const auto due = wheel.current_time() + 1min;
        for (int i = 0; i < timers; ++i) {
            ASSERT_NE(nullptr, wheel.subscribe_at(tasks.park(i), due));
        }
        auto service = [&]() -> ace::task {
            co_await ace::futures::polling(true);
            co_await ace::suspend{};
            EXPECT_EQ(timers, wheel.advance(due));
        };
        auto publish = [&](int id, int count) -> ace::task {
            tasks.order.push_back(id);
            for (int i = 0; i < count; ++i) tasks.owner.attach(record_marker(tasks.order, id + 100 + i));
            co_return;
        };
        tasks.owner.attach(service());
        ASSERT_TRUE(tasks.owner.yank());
        for (int i = 0; i < 16; ++i) tasks.owner.attach(record_marker(tasks.order, 100 + i));
        // Sixteen expirations exhaust the local queue at the second boundary.
        // Eight leave room for a publisher whose four children drain mid-group.
        if (timers == 8) {
            tasks.owner.attach(publish(200, 4));
            for (int i = 1; i < 8; ++i) tasks.owner.attach(record_marker(tasks.order, 200 + i));
        }
        tasks.owner.attach(publish(400, 1));
        for (int i = 1; i < 16; ++i) tasks.owner.attach(record_marker(tasks.order, 400 + i));
        tasks.drain();
        ASSERT_EQ(timers == 8 ? 53u : 49u, tasks.order.size());
        // The fresh continuation waits for the next regular boundary in both cases.
        EXPECT_EQ(500, tasks.order[48]);
    }
}

// Mixed expiry must not dictate the task and timer storage order of the next cancel batch.
TEST_F(runner_fixture, wheel_mixed_expiry_restores_batch_locality) {
    using namespace std::chrono_literals;
    wheel_tasks tasks;
    ace::services::hierarchical_time_wheel wheel(1ms, 16);
    const auto start = wheel.current_time() + 1min;
    constexpr int count = 2048;
    std::vector<void*> first_tasks, next_tasks;
    std::vector<ace::services::timer_node*> first_timers, next_timers;
    for (int i = 0; i < count; ++i) {
        auto node = tasks.park(i);
        first_tasks.push_back(node.operator->());
        first_timers.push_back(wheel.subscribe_at(node, start + (i * 13 % 16) * 1ms));
    }
    // Completing a deadline group at a time forces a known non-sequential return order.
    for (int phase = 0; phase < 16; ++phase) {
        EXPECT_EQ(count / 16, wheel.advance(start + phase * 1ms));
        tasks.drain();
    }
    ASSERT_TRUE(wheel.empty());
    ASSERT_EQ(count, tasks.order.size());
    ASSERT_NE(1, tasks.order[1]);
    tasks.order.clear();
    for (int i = 0; i < count; ++i) {
        auto node = tasks.park(i);
        next_tasks.push_back(node.operator->());
        next_timers.push_back(wheel.subscribe_at(node, start + 1min));
    }
    for (auto* timer : next_timers) wheel.detach(timer);
    tasks.drain();
    EXPECT_TRUE(wheel.empty());
    ASSERT_EQ(count, tasks.order.size());
    for (int i = 0; i < count; ++i) ASSERT_EQ(i, tasks.order[i]);
    // Address order is deterministic. A latency threshold would instead measure host load.
    EXPECT_EQ(first_tasks, next_tasks);
    EXPECT_EQ(first_timers, next_timers);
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

// The last cancellation must retire the service's sleep hint on the same thread.
TEST_F(runner_fixture, wheel_cancellation_withdraws_poll_deadline) {
    using namespace std::chrono_literals;
    wheel_tasks tasks;
    auto* timer = ace::services::clock::subscribe(tasks.park(42), 1min);
    ASSERT_NE(nullptr, timer);
    tasks.owner.run();
    // The dispatcher consumes this hint outside run(). A standalone runner
    // exposes both snapshots without relying on any particular sleep duration.
    constexpr auto unset = std::chrono::steady_clock::time_point::max();
    EXPECT_NE(unset, ace::core::detail::poll_until);
    ace::services::clock::detach(timer);
    tasks.drain();
    EXPECT_EQ(unset, ace::core::detail::poll_until);
    EXPECT_EQ((std::vector<int>{42}), tasks.order);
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

// Interleaved fractional deadlines keep their cancellation identity and FIFO ties.
TEST_F(runner_fixture, wheel_mixed_phases_keep_ties_and_cancellation) {
    using namespace std::chrono_literals;
    wheel_tasks tasks;
    ace::services::hierarchical_time_wheel wheel(1ms, 4);
    const auto due = wheel.current_time() + 1min;
    // The production clock chooses phases at registration. Set the public record
    // remainder before the first poll to reproduce a precise mixed slot without sleeps.
    auto arm = [&](int id, std::chrono::nanoseconds phase) {
        auto* entry = wheel.subscribe_at(tasks.park(id), due);
        entry->data()->_fraction = phase;
        return entry;
    };
    arm(1, 999999ns);
    auto* cancel = arm(2, 32ns);
    arm(3, 524288ns);
    arm(4, 31ns);
    arm(5, 524288ns);
    arm(6, 1ns);
    EXPECT_EQ(0u, wheel.advance(due));
    wheel.detach(cancel);
    tasks.drain();
    // Insert another deadline while the first slot still has a pending prefix.
    auto* far = wheel.subscribe_at(tasks.park(7), due + 4ms);
    EXPECT_EQ(1u, wheel.advance(due + 1ns));
    EXPECT_EQ(0u, wheel.advance(due + 30ns));
    EXPECT_EQ(1u, wheel.advance(due + 31ns));
    EXPECT_EQ(0u, wheel.advance(due + 524287ns));
    EXPECT_EQ(2u, wheel.advance(due + 524288ns));
    EXPECT_EQ(1u, wheel.advance(due + 999999ns));
    wheel.detach(far);
    tasks.drain();
    EXPECT_TRUE(wheel.empty());
    EXPECT_EQ((std::vector<int>{2, 6, 4, 3, 5, 1, 7}), tasks.order);
}

// A future prefix must not hide a second group of due records when the first poll hits its budget.
TEST_F(runner_fixture, wheel_mixed_phases_survive_release_limit) {
    using namespace std::chrono_literals;
    wheel_tasks tasks;
    ace::services::hierarchical_time_wheel wheel(1ms, 4);
    const auto due = wheel.current_time() + 1min;
    auto arm = [&](int id, std::chrono::nanoseconds phase) {
        auto* entry = wheel.subscribe_at(tasks.park(id), due);
        entry->data()->_fraction = phase;
        return entry;
    };
    // Reproduce a spread batch where later registrations expire before the first ones.
    arm(1028, 900us);
    auto* cancel = arm(1026, 800us);
    arm(1027, 700us);
    for (int id = 0; id < 1026; ++id) arm(id, 0ns);
    EXPECT_EQ(1024u, wheel.advance(due));
    wheel.detach(cancel);
    EXPECT_EQ(2u, wheel.advance(due));
    EXPECT_EQ(0u, wheel.advance(due + 699us));
    EXPECT_EQ(1u, wheel.advance(due + 700us));
    EXPECT_EQ(0u, wheel.advance(due + 800us));
    EXPECT_EQ(1u, wheel.advance(due + 900us));
    tasks.drain();
    ASSERT_EQ(1029u, tasks.order.size());
    for (int id = 0; id < 1024; ++id) EXPECT_EQ(id, tasks.order[id]);
    // Detach requeues once, before the next poll can deliver the two remaining ties.
    const std::vector<int> tail(tasks.order.begin() + 1024, tasks.order.end());
    EXPECT_EQ((std::vector<int>{1026, 1024, 1025, 1027, 1028}), tail);
    EXPECT_TRUE(wheel.empty());
}

namespace {
// A timer router may touch other timers when reattachment retires it.
struct on_expiry : ace::core::traits::future_traits<on_expiry> {
    IMPORT_FUTURE_ENV(on_expiry)
    ace::services::hierarchical_time_wheel& wheel;
    ace::services::timepoint_t due;
    const std::function<void()>& action;
    ace::services::timer_node** registration;

    on_expiry(ace::services::hierarchical_time_wheel& clock, ace::services::timepoint_t deadline,
              const std::function<void()>& callback, ace::services::timer_node** entry = nullptr)
        : wheel(clock), due(deadline), action(callback), registration(entry) {}

    struct router final : ace::runner_router {
        on_expiry& wait;
        bool active {};
        explicit router(on_expiry& owner) : wait(owner) {}
        bool redirect(ace::omni_node node) override {
            auto* entry = wait.wheel.subscribe_at(node, wait.due);
            active = entry != nullptr;
            if (wait.registration) *wait.registration = entry;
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

// Retiring a canceled timer can invoke user code which inspects or advances the same wheel.
TEST_F(runner_fixture, wheel_detach_unlinks_before_router_retirement) {
    using namespace std::chrono_literals;
    wheel_tasks tasks;
    ace::services::hierarchical_time_wheel wheel(1ms, 16);
    const auto due = wheel.current_time() + 1min;
    ace::services::timer_node* timer = nullptr;
    bool retired = false;
    const std::function<void()> inspect = [&] {
        retired = true;
        // A nested advance must not be able to publish the departing task a second time.
        ASSERT_TRUE(wheel.empty());
        EXPECT_EQ(0u, wheel.advance(due));
    };
    auto wait = [&]() -> ace::task {
        co_await on_expiry(wheel, due, inspect, &timer);
        tasks.order.push_back(1);
    };
    tasks.owner.attach(wait());
    tasks.drain();
    ASSERT_NE(nullptr, timer);
    wheel.detach(timer);
    EXPECT_TRUE(retired);
    tasks.drain();
    EXPECT_EQ((std::vector<int>{1}), tasks.order);
    EXPECT_TRUE(wheel.empty());
}

// Each expiring router sees its own registration gone and every staged neighbour still live.
TEST_F(runner_fixture, wheel_expiry_accounts_before_router_retirement) {
    using namespace std::chrono_literals;
    wheel_tasks tasks;
    ace::services::hierarchical_time_wheel wheel(1ms, 16);
    const auto due = wheel.current_time() + 1min;
    std::vector<bool> idle;
    const std::function<void()> inspect = [&] {
        idle.push_back(wheel.empty());
        // A nested advance cannot consume records already staged by the outer delivery.
        EXPECT_EQ(0u, wheel.advance(due));
    };
    auto wait = [&](int id) -> ace::task {
        co_await on_expiry(wheel, due, inspect);
        tasks.order.push_back(id);
    };
    tasks.owner.attach(wait(1));
    tasks.owner.attach(wait(2));
    tasks.drain();
    EXPECT_EQ(2u, wheel.advance(due));
    EXPECT_EQ((std::vector<bool>{false, true}), idle);
    tasks.drain();
    EXPECT_EQ((std::vector<int>{1, 2}), tasks.order);
    EXPECT_TRUE(wheel.empty());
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
