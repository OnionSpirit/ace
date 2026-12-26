#include <chrono>
#include <optional>
#include <utility>

#include "environment.h"

#include <ace/console.h>
#include <ace/futures/post.h>
#include <ace/futures/spawn.h>
#include <ace/futures/timeout.h>

using namespace std::chrono_literals;

namespace {

struct yield_fixture : base_fixture {
    ace::automaton<int> num_auto() {
        ace::println("Yielding value: {}", 1);
        co_yield 1;
        ace::println("Yielding value: {}", 2);
        co_yield 2;
        ace::println("Yielding value: {}", 3);
        co_yield 3;
        ace::println("Yielding value: {}", 4);
        co_yield 4;
        ace::println("Yielding value: {}", 5);
        co_return 5;
    }

    ace::task auto_user() {
        auto at = num_auto();
        ace::println("Automaton inited");
        int res = co_await at;
        ace::println("Get from automaton: {}", res);
        _int_channel << res;
        res = co_await at;
        ace::println("Get from automaton: {}", res);
        _int_channel << res;
        res = co_await at;
        ace::println("Get from automaton: {}", res);
        _int_channel << res;
        res = co_await at;
        ace::println("Get from automaton: {}", res);
        _int_channel << res;
        res = co_await at;
        ace::println("Get from automaton: {}", res);
        _int_channel << res;
    }

    static ace::automaton<int> yield_123_return_42() {
        co_yield 1;
        co_yield 2;
        co_yield 3;
        co_return 42;
    }

    static ace::automaton<int> yield_with_timeout() {
        co_yield 10;
        co_await ace::timeout(5ms);
        co_yield 20;
        co_await ace::timeout(5ms);
        co_yield 30;
        co_return 99;
    }

    struct canceled_waiter_state {
        int destroyed = 0;
        bool resumed = false;
        std::optional<int> next_value;
        std::optional<int> final_value;
    };

    static ace::automaton<int> gated_automaton(ace::bus<int>& gate) {
        co_yield co_await gate.pull();
        co_return 42;
    }

    template<bool join>
    static ace::task wait_for_automaton(
        ace::core::async_handle<int, ace::core::automaton_rule>& automaton,
        ace::bus<int>& entered,
        canceled_waiter_state& state)
    {
        struct destruction_probe {
            int& count;
            ~destruction_probe() { ++count; }
        } probe {state.destroyed};

        // spawn pins both tasks to the same runner. The driver cannot process
        // this notification until this task suspends and registers its waiter.
        entered << 1;
        if constexpr (join)
            (void)co_await automaton.join();
        else
            (void)co_await automaton.ping();
        state.resumed = true;
    }

    template<bool join>
    static ace::task cancel_pending_waiter(canceled_waiter_state& state,
                                           ace::bus<int>& gate, ace::bus<int>& entered) {
        auto automaton = co_await ace::spawn(gated_automaton(gate));
        auto waiter = co_await ace::spawn(wait_for_automaton<join>(automaton, entered, state));
        (void)co_await entered.pull();
        waiter.cancel();
        waiter.cancel();

        // Cancellation must detach only the waiter: a replacement ping must
        // still receive the first yield and the automaton's terminal result.
        gate << 17;
        state.next_value = co_await automaton.ping();
        state.final_value = co_await automaton.ping();
    }

    static auto push_to_channel(std::optional<int>&& val) -> std::optional<int> {
        _int_channel << val.value();
        val.reset();
        return val;
    }

    static ace::task spawn_and_ping_test() {
        auto handle = co_await ace::spawn(yield_123_return_42());
        (co_await handle.ping()).and_then(push_to_channel);
        (co_await handle.ping()).and_then(push_to_channel);
        (co_await handle.ping()).and_then(push_to_channel);
        (co_await handle.ping()).and_then(push_to_channel);
    }

    static ace::task spawn_and_join_test() {
        auto handle = co_await ace::spawn(yield_123_return_42());
        (co_await handle.join()).and_then(push_to_channel);
    }

    static ace::task spawn_and_ping_with_timeout_test() {
        auto handle = co_await ace::spawn(yield_with_timeout());
        (co_await handle.ping()).and_then(push_to_channel);
        (co_await handle.ping()).and_then(push_to_channel);
        (co_await handle.ping()).and_then(push_to_channel);
        (co_await handle.ping()).and_then(push_to_channel);
    }

    static ace::task post_and_ping_test() {
        auto handle = co_await ace::post(yield_123_return_42());
        (co_await handle.ping()).and_then(push_to_channel);
        (co_await handle.ping()).and_then(push_to_channel);
        (co_await handle.ping()).and_then(push_to_channel);
        (co_await handle.ping()).and_then(push_to_channel);
    }

    static ace::task spawn_cancel_ping_nullopt() {
        auto handle = co_await ace::spawn(yield_123_return_42());
        handle.cancel();
        auto result = co_await handle.ping();
        if (not result.has_value())
            _int_channel << -1;
    }

    static ace::task spawn_move_handle() {
        auto h1 = co_await ace::spawn(yield_123_return_42());
        auto val = (co_await h1.ping()).value();
        _int_channel << val;
        auto h2 = std::move(h1);
        val = (co_await h2.ping()).value();
        _int_channel << val;
    }

    void TearDown() override {
        ace::cfg::g_config._runners_amount = 1;
        ace::reload();
    }

    static inline ace::bus<int> _int_channel {};
};

// Verifies direct automaton awaiting yields four values and its final return value.
TEST_F(yield_fixture, do_automaton_tests) {
    ace::schedule(auto_user());
    ace::run();
    ASSERT_TRUE(ace::empty());
    const auto res = fetch(_int_channel);
    ASSERT_EQ(res.size(), 5u);
    EXPECT_EQ(res[0], 1);
    EXPECT_EQ(res[1], 2);
    EXPECT_EQ(res[2], 3);
    EXPECT_EQ(res[3], 4);
    EXPECT_EQ(res[4], 5);
}

// Verifies that repeated ping() returns all yields followed by the final value.
TEST_F(yield_fixture, spawn_automaton_ping) {
    ace::schedule(spawn_and_ping_test());
    ace::run();
    ASSERT_TRUE(ace::empty());
    const auto res = fetch(_int_channel);
    ASSERT_EQ(res.size(), 4u);
    // This order distinguishes the three co_yield values from co_return 42.
    EXPECT_EQ(res[0], 1);
    EXPECT_EQ(res[1], 2);
    EXPECT_EQ(res[2], 3);
    EXPECT_EQ(res[3], 42);
}

// Verifies that automaton join consumes its first yield and then cancels the automaton.
TEST_F(yield_fixture, spawn_automaton_join) {
    ace::schedule(spawn_and_join_test());
    ace::run();
    ASSERT_TRUE(ace::empty());
    const auto res = fetch(_int_channel);
    ASSERT_EQ(res.size(), 1u);
    // A single first value proves join did not continue through later yields.
    EXPECT_EQ(res[0], 1);
}

// Verifies that an automaton spawned with post() supports the same ping sequence.
TEST_F(yield_fixture, post_automaton_ping) {
    ace::schedule(post_and_ping_test());
    ace::run();
    ASSERT_TRUE(ace::empty());
    const auto res = fetch(_int_channel);
    ASSERT_EQ(res.size(), 4u);
    EXPECT_EQ(res[0], 1);
    EXPECT_EQ(res[1], 2);
    EXPECT_EQ(res[2], 3);
    EXPECT_EQ(res[3], 42);
}

// Verifies that ping() returns nullopt after explicit automaton cancellation.
TEST_F(yield_fixture, spawn_automaton_cancel_ping_nullopt) {
    ace::schedule(spawn_cancel_ping_nullopt());
    ace::run();
    ASSERT_TRUE(ace::empty());
    const auto res = fetch(_int_channel);
    ASSERT_EQ(res.size(), 1u);
    // The helper emits -1 only for the expected nullopt result.
    EXPECT_EQ(res[0], -1);
}

// Verifies that moving an automaton handle preserves access to subsequent yields.
TEST_F(yield_fixture, spawn_automaton_move_handle) {
    ace::schedule(spawn_move_handle());
    ace::run();
    ASSERT_TRUE(ace::empty());
    const auto res = fetch(_int_channel);
    ASSERT_EQ(res.size(), 2u);
    EXPECT_EQ(res[0], 1);
    EXPECT_EQ(res[1], 2);
}

// Verifies that ping() crosses ordinary timeout awaits between automaton yields.
TEST_F(yield_fixture, spawn_automaton_ping_with_timeout) {
    ace::schedule(spawn_and_ping_with_timeout_test());
    ace::run();
    ASSERT_TRUE(ace::empty());
    const auto res = fetch(_int_channel);
    ASSERT_EQ(res.size(), 4u);
    EXPECT_EQ(res[0], 10);
    EXPECT_EQ(res[1], 20);
    EXPECT_EQ(res[2], 30);
    EXPECT_EQ(res[3], 99);
}

// Verifies repeated cancellation of a pending ping destroys its waiter exactly
// once without resuming it or consuming the automaton's next value.
TEST_F(yield_fixture, cancel_pending_ping_releases_waiter) {
    canceled_waiter_state state;
    // Channels require 64-byte alignment and must outlive every scheduled user.
    // Keep them on the ordinary stack, outside the 16-byte-aligned frame.
    ace::bus<int> gate;
    ace::bus<int> entered;
    ace::schedule(cancel_pending_waiter<false>(state, gate, entered));
    ace::run();
    EXPECT_TRUE(ace::empty());
    // Empty runnable queues alone do not prove the suspended frame was freed.
    EXPECT_EQ(state.destroyed, 1);
    EXPECT_FALSE(state.resumed);
    EXPECT_EQ(state.next_value, std::optional<int> {17});
    EXPECT_EQ(state.final_value, std::optional<int> {42});
}

// Verifies canceling a pending join releases its waiter exactly once and leaves
// the automaton available for subsequent ping calls instead of canceling it.
TEST_F(yield_fixture, cancel_pending_join_releases_waiter) {
    canceled_waiter_state state;
    // Channels require 64-byte alignment and must outlive every scheduled user.
    // Keep them on the ordinary stack, outside the 16-byte-aligned frame.
    ace::bus<int> gate;
    ace::bus<int> entered;
    ace::schedule(cancel_pending_waiter<true>(state, gate, entered));
    ace::run();
    EXPECT_TRUE(ace::empty());
    // The destruction probe detects lost ownership even when LSan is absent.
    EXPECT_EQ(state.destroyed, 1);
    EXPECT_FALSE(state.resumed);
    EXPECT_EQ(state.next_value, std::optional<int> {17});
    EXPECT_EQ(state.final_value, std::optional<int> {42});
}

// Verifies join returns nullopt if another ping consumes the yield it observed as pending.
TEST_F(yield_fixture, automaton_join_returns_nullopt_when_pending_yield_was_consumed) {
    auto automaton = yield_123_return_42();
    const auto control = automaton.observe();
    ace::core::async_handle<int, ace::core::automaton_rule> handle {control};

    // Drive the lazy automaton through its public runner interface until its
    // first yield is pending.  No awaiter protocol is skipped in this test.
    automaton.awake();
    auto pending_join = handle.join();
    ASSERT_TRUE(pending_join.await_ready());

    // A second valid ready/resume pair consumes the exact yield observed by
    // join.  This reproduces the B16 gap without manually calling
    // await_resume() on an awaiter that asked to suspend.
    auto competing_ping = handle.ping();
    ASSERT_TRUE(competing_ping.await_ready());
    EXPECT_EQ(std::optional<int> {1}, competing_ping.await_resume());

    // B16 requires the failed yield read to produce nullopt rather than the
    // uninitialised local value in automaton_join_handler::await_resume().
    EXPECT_EQ(std::nullopt, pending_join.await_resume());
    // join cancels every non-terminal automaton after its read attempt.
    EXPECT_TRUE(handle.done());
}

} // namespace

namespace {

// A yield after a caught failure must replace the completed child's polling registration.
TEST_F(yield_fixture, yield_after_nested_exception_can_resume) {
    auto failure = []() -> ace::async<int> {
        throw 37;
        co_return 0;
    };
    auto producer = [&]() -> ace::automaton<int> {
        int result = 0;
        try {
            result = co_await failure();
        } catch (int value) {
            result = value;
        }
        co_yield result;
        co_return 51;
    };
    auto source = producer();
    auto consume = [&]() -> ace::task {
        const int yielded = co_await source;
        EXPECT_EQ(37, yielded);
        // An immediately ready child has already been destroyed before this resume.
        const int final = co_await source;
        EXPECT_EQ(51, final);
    };
    auto parent = consume();
    for (int step = 0; step < 4 && parent.is_exist(); ++step) parent.awake();
    EXPECT_TRUE(parent.observe().finished());
}

} // namespace
