#include <chrono>

#include "environment.h"

#include <ace/futures/get_runner.h>
#include <ace/futures/reattach.h>
#include <ace/futures/polling.h>
#include <ace/futures/post.h>
#include <ace/futures/roaming.h>
#include <ace/futures/spawn.h>
#include <ace/futures/timeout.h>

namespace {

struct spawn_extra_fixture : base_fixture {};

struct roaming_probe : ace::core::traits::future_traits<roaming_probe> {
    bool observed = false;
    IMPORT_FUTURE_ENV(roaming_probe)

    bool await_suspend(auto coroutine) {
        observed = coroutine.promise()._flags.roaming;
        return false;
    }
    bool await_resume() const noexcept { return observed; }
};

ace::task push_marker(ace::bus<int>& channel, int marker) {
    channel << marker;
    co_return;
}

ace::task delayed_marker(ace::bus<int>& channel, int marker) {
    co_await ace::timeout(std::chrono::milliseconds(500));
    channel << marker;
}

ace::task spawn_and_join_driver(ace::bus<int>& channel) {
    auto handle = co_await ace::spawn(push_marker(channel, 42));
    while (not handle.done())
        co_await ace::timeout(std::chrono::milliseconds(1));
    channel << 1;
}

ace::task cancel_and_join_driver(ace::bus<int>& channel) {
    auto handle = co_await ace::spawn(delayed_marker(channel, 99));
    handle.cancel();
    const bool joined = co_await handle.join();
    channel << (joined ? 1 : 0);
}

ace::task handle_done_driver(ace::bus<int>& channel) {
    auto handle = co_await ace::spawn(push_marker(channel, 7));
    while (not handle.done())
        co_await ace::timeout(std::chrono::milliseconds(1));
    channel << 1;
}

ace::task spawn_returns_handle_driver(ace::bus<int>& channel) {
    auto handle = co_await ace::spawn(push_marker(channel, 1));
    while (not handle.done())
        co_await ace::timeout(std::chrono::milliseconds(1));
    channel << 2;
}

ace::task post_priority_driver(ace::bus<int>& channel) {
    co_await ace::spawn(push_marker(channel, 1));
    co_await ace::post(push_marker(channel, 2));
    co_await ace::timeout(std::chrono::milliseconds(10));
    channel << 3;
}

ace::task roaming_driver(ace::bus<int>& channel, bool enabled) {
    co_await ace::roaming(enabled);
    channel << static_cast<int>(co_await roaming_probe {});
}

ace::task polling_driver(const bool enabled) {
    co_await ace::polling(enabled);
    co_await ace::suspend {};
}

// Verifies that a spawned task completes and its handle becomes done.
TEST_F(spawn_extra_fixture, spawn_and_join) {
    ace::bus<int> channel;
    ace::schedule(spawn_and_join_driver(channel));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(channel);
    ASSERT_EQ(2u, values.size());
    // The child marker must precede the driver's done marker.
    EXPECT_EQ(42, values[0]);
    EXPECT_EQ(1, values[1]);
}

// Verifies that joining a canceled spawned task reports unsuccessful completion.
TEST_F(spawn_extra_fixture, join_after_cancel) {
    ace::bus<int> channel;
    ace::schedule(cancel_and_join_driver(channel));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(channel);
    ASSERT_EQ(1u, values.size());
    // Zero records that cancel prevented the child from reaching co_return.
    EXPECT_EQ(0, values[0]);
}

// Verifies that async_handle::done becomes true after the child reaches co_return.
TEST_F(spawn_extra_fixture, handle_done) {
    ace::bus<int> channel;
    ace::schedule(handle_done_driver(channel));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(channel);
    ASSERT_EQ(2u, values.size());
    EXPECT_EQ(7, values[0]);
    // This marker is emitted only after done() changes to true.
    EXPECT_EQ(1, values[1]);
}

// Verifies that spawn returns a usable handle without suspending its caller permanently.
TEST_F(spawn_extra_fixture, spawn_returns_handle) {
    ace::bus<int> channel;
    ace::schedule(spawn_returns_handle_driver(channel));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(channel);
    ASSERT_EQ(2u, values.size());
}

// Verifies that post inserts its task ahead of a spawn task on the same runner.
TEST_F(spawn_extra_fixture, post_uses_attach_front) {
    ace::bus<int> channel;
    ace::schedule(post_priority_driver(channel));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(channel);
    ASSERT_EQ(3u, values.size());
    // post uses attach_front, while spawn appends to the regular queue.
    EXPECT_EQ(2, values[0]);
    EXPECT_EQ(1, values[1]);
    EXPECT_EQ(3, values[2]);
}

// Verifies that enabling roaming is an immediately usable coroutine operation.
TEST_F(spawn_extra_fixture, roaming_true) {
    ace::bus<int> channel;
    ace::schedule(roaming_driver(channel, true));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(channel);
    ASSERT_EQ(1u, values.size());
    EXPECT_EQ(1, values[0]);
}

// Verifies that disabling roaming is an immediately usable coroutine operation.
TEST_F(spawn_extra_fixture, roaming_false) {
    ace::bus<int> channel;
    ace::schedule(roaming_driver(channel, false));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(channel);
    ASSERT_EQ(1u, values.size());
    EXPECT_EQ(0, values[0]);
}

// Verifies that polling=true moves a suspended task into the service pool.
TEST_F(spawn_extra_fixture, polling_true) {
    ace::core::runner runner;
    runner.attach(polling_driver(true));
    ASSERT_TRUE(runner.yank());
    EXPECT_TRUE(runner.is_polling());
    EXPECT_TRUE(runner.yank_service());
    EXPECT_TRUE(runner.empty());
}

// Verifies that polling=false keeps a suspended task in the normal task pool.
TEST_F(spawn_extra_fixture, polling_false) {
    ace::core::runner runner;
    runner.attach(polling_driver(false));
    ASSERT_TRUE(runner.yank());
    EXPECT_FALSE(runner.is_polling());
    // The insertion/local selector flips source on the first empty probe.
    EXPECT_FALSE(runner.yank());
    EXPECT_TRUE(runner.yank());
    EXPECT_TRUE(runner.empty());
}

// Explicit migration republishes one parent node and spawn inherits its new runner.
TEST_F(spawn_extra_fixture, reattach_then_spawn_on_specific_runner) {
    ace::core::runner source, destination;
    ace::core::runner* before = nullptr;
    ace::core::runner* after = nullptr;
    ace::core::runner* inherited = nullptr;
    bool joined = false;
    auto child = [&]() -> ace::task {
        inherited = co_await ace::get_runner{};
    };
    auto parent = [&]() -> ace::task {
        before = co_await ace::get_runner{};
        co_await ace::reattach(&destination);
        after = co_await ace::get_runner{};
        auto handle = co_await ace::spawn(child());
        joined = co_await handle.join();
    };
    source.attach(parent());
    while (not source.quiescent()) source.run();
    // Only the source has run. The router must already have transferred
    // ownership, but neither the continuation nor the child may have run.
    EXPECT_EQ(&source, before);
    EXPECT_EQ(nullptr, after);
    EXPECT_EQ(nullptr, inherited);
    EXPECT_EQ(1u, destination.load());
    while (not destination.quiescent()) destination.run();

    EXPECT_EQ(&destination, after);
    EXPECT_EQ(&destination, inherited);
    EXPECT_TRUE(joined);
    EXPECT_TRUE(source.empty());
    EXPECT_TRUE(destination.empty());
}

// Canceling a migrated, parked task on its new runner removes its channel waiter.
TEST_F(spawn_extra_fixture, reattach_with_cancel) {
    ace::core::runner source, destination;
    ace::bus<int> channel;
    ace::core::runner* parked_on = nullptr;
    ace::core::runner* canceled_on = nullptr;
    bool completed = false;
    auto migrate = [&]() -> ace::task {
        co_await ace::reattach(&destination);
        parked_on = co_await ace::get_runner{};
        (void)co_await channel.pull();
        completed = true;
    };
    auto task = migrate();
    auto cancel = task.observe();
    const auto status = cancel;
    source.attach(std::move(task));
    while (not source.quiescent()) source.run();
    while (not destination.quiescent()) destination.run();
    ASSERT_EQ(&destination, parked_on);
    ASSERT_FALSE(status.done());

    // Run cancellation on the new owner only after the channel has parked the task.
    auto stop = [&]() -> ace::task {
        canceled_on = co_await ace::get_runner{};
        cancel.cancel();
    };
    destination.attach(stop());
    while (not destination.quiescent()) destination.run();
    EXPECT_EQ(&destination, canceled_on);
    EXPECT_TRUE(status.done());
    EXPECT_FALSE(status.finished());
    EXPECT_TRUE(channel.push(19));
    EXPECT_FALSE(destination.run());
    EXPECT_FALSE(source.run());
    EXPECT_FALSE(completed);
    EXPECT_EQ((std::vector<int>{19}), fetch(channel));
}

// A polling task routes its timer through the clock before resuming as a service.
TEST_F(spawn_extra_fixture, polling_with_timeout) {
    using clock = std::chrono::steady_clock;
    constexpr auto interval = std::chrono::milliseconds(2);
    ace::core::runner owner;
    clock::duration elapsed{};
    bool resumed = false;
    bool completed = false;
    auto poll = [&]() -> ace::task {
        co_await ace::polling(true);
        co_await ace::suspend{};
        const auto start = clock::now();
        co_await ace::timeout(interval);
        elapsed = clock::now() - start;
        resumed = true;
        co_await ace::suspend{};
        completed = true;
    };
    owner.attach(poll());
    ASSERT_TRUE(owner.yank());
    EXPECT_TRUE(owner.is_polling());
    ASSERT_TRUE(owner.yank_service());
    // The timer router owns the suspended task. The clock starts as regular
    // work, so it alone contributes load and a service-only pull cannot run it.
    EXPECT_FALSE(owner.yank_service());
    EXPECT_EQ(1u, owner.load());
    EXPECT_FALSE(completed);
    while (not resumed and not owner.quiescent()) owner.yank();
    ASSERT_TRUE(resumed);
    EXPECT_GE(elapsed, interval);
    // The timer wakeup must preserve the flag for the next suspension.
    EXPECT_TRUE(owner.is_polling());
    EXPECT_FALSE(completed);
    EXPECT_TRUE(owner.yank_service());
    EXPECT_TRUE(completed);
    EXPECT_TRUE(owner.empty());
}

ace::automaton<int> directly_attached_values() {
    co_yield 11;
    co_yield 22;
    co_return 33;
}

ace::task consume_directly_attached(ace::core::async_handle<int, ace::core::automaton_rule> handle,
                                  std::vector<int>& values) {
    for (int index = 0; index != 3; ++index) {
        auto value = co_await handle.ping();
        if (value) values.push_back(*value);
    }
}

ace::task drive_direct_attachment(ace::core::runner& owner, bool front,
                                  std::vector<int>& values) {
    auto sequence = directly_attached_values();
    auto handle = [&] {
        ace::core::async_handle<int, ace::core::automaton_rule> source(sequence.observe());
        // Destroy the moved-from handle before attachment. It must not cancel the sequence.
        return decltype(source){std::move(source)};
    }();
    // attach_front publishes into the active runner's owner-thread queue.
    if (front) owner.attach_front(std::move(sequence));
    else owner.attach(std::move(sequence));
    co_await consume_directly_attached(std::move(handle), values);
}

// Verifies that both runner attachment paths preserve automaton yields and its final value.
TEST_F(spawn_extra_fixture, direct_automaton_attachment_paths) {
    for (bool front : {false, true}) {
        ace::core::runner owner;
        std::vector<int> values;
        owner.attach(drive_direct_attachment(owner, front, values));
        // A bounded pump makes a lost yield waiter fail without hanging the suite.
        for (int round = 0; round != 1000 and not owner.empty(); ++round) owner.run();
        EXPECT_TRUE(owner.empty());
        EXPECT_EQ((std::vector<int>{11, 22, 33}), values);
    }
}

} // namespace
