#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <vector>

#include "environment.h"

#include <ace/futures/backup.h>
#include <ace/futures/spawn.h>

namespace {

struct backup_fixture : base_fixture {};

ace::promise<void> guarded_eager(std::vector<int>& order, bool detach = false) {
    auto first = co_await ace::backup([&order] { order.push_back(1); });
    auto second = co_await ace::backup([&order] { order.push_back(2); });
    if (detach) second.detach();
    co_await std::suspend_always {};
}

ace::promise<void> guarded_completion(std::vector<int>& order) {
    auto guard = co_await ace::backup([&order] { order.push_back(1); });
    co_return;
}

ace::promise<void> guarded_scope(std::vector<int>& order) {
    {
        auto guard = co_await ace::backup([&order] { order.push_back(1); });
    }
    co_await std::suspend_always {};
}

ace::promise<void> discarded_guard(std::vector<int>& order) {
    (void)co_await ace::backup([&order] { order.push_back(1); });
    co_await std::suspend_always {};
}

ace::promise<void> guarded_status(std::vector<ace::core::promise_lifecycle>& states) {
    auto guard = co_await ace::backup([&states](ace::core::promise_lifecycle status) {
        states.push_back(status);
    });
    co_await std::suspend_always {};
}

ace::promise<void> guarded_move_only(int& result) {
    auto guard = co_await ace::backup([value = std::make_unique<int>(42), &result] {
        result = *value;
    });
    co_await std::suspend_always {};
}

ace::task delayed_payload(std::vector<int>& order) {
    base_fixture::once_suspend blocker;
    co_await blocker;
    order.push_back(7);
}

ace::promise<void> guarded_task(std::vector<int>& order, bool detach = false) {
    auto guard = co_await ace::backup(delayed_payload(order));
    if (detach) guard.detach();
    co_await std::suspend_always {};
}

ace::promise<void> guarded_task_factory(int& result) {
    auto guard = co_await ace::backup([value = std::make_unique<int>(42), &result]() -> ace::task {
        base_fixture::once_suspend blocker;
        co_await blocker;
        result = *value;
    });
    co_await std::suspend_always {};
}

ace::promise<void> guarded_status_task(int& result) {
    auto guard = co_await ace::backup([value = std::make_unique<int>(23), &result](
            ace::core::promise_lifecycle status) -> ace::task {
        base_fixture::once_suspend blocker;
        co_await blocker;
        if (status == ace::core::e_canceled) result = *value;
    });
    co_await std::suspend_always {};
}

ace::promise<void> guarded_throwing_callback(std::vector<int>& order) {
    auto first = co_await ace::backup([&order] { order.push_back(1); });
    auto second = co_await ace::backup([&order] {
        order.push_back(2);
        throw std::runtime_error("intentional cleanup error");
    });
    auto third = co_await ace::backup([&order] { order.push_back(3); });
    co_await std::suspend_always {};
}

ace::promise<void> guarded_exception(std::vector<int>& order) {
    auto guard = co_await ace::backup([&order] { order.push_back(1); });
    throw std::runtime_error("intentional task error");
    co_return;
}

ace::automaton<int> guarded_automaton(std::vector<int>& order) {
    auto guard = co_await ace::backup([&order] { order.push_back(1); });
    co_yield 10;
    co_return 42;
}

ace::task spawned_child(std::vector<int>& order) {
    auto guard = co_await ace::backup([&order] { order.push_back(1); });
    co_await std::suspend_always {};
}

ace::task cancel_spawned(std::vector<int>& order) {
    auto handle = co_await ace::spawn(spawned_child(order));
    base_fixture::once_suspend blocker;
    co_await blocker;
    handle.cancel();
    EXPECT_FALSE(co_await handle.join());
}

// Canceling an eager task runs local callbacks once, in reverse construction order.
TEST_F(backup_fixture, backup_cancel_fires_lifo) {
    std::vector<int> order;
    {
        auto owner = guarded_eager(order);
        owner.observe().cancel();
        // Cancellation leaves locals alive until the owning frame is released.
        EXPECT_TRUE(order.empty());
    }
    EXPECT_EQ((std::vector<int>{2, 1}), order);
}

// Dropping an incomplete owner treats the frame as canceled for its local guards.
TEST_F(backup_fixture, backup_destroy_incomplete_fires) {
    std::vector<int> order;
    { auto owner = guarded_eager(order); }
    EXPECT_EQ((std::vector<int>{2, 1}), order);
}

// Successful completion destroys local guards without invoking their callbacks.
TEST_F(backup_fixture, backup_normal_completion_no_fire) {
    std::vector<int> order;
    { auto owner = guarded_completion(order); }
    EXPECT_TRUE(order.empty());
}

// Leaving a guard's scope while running disarms it through ordinary destruction.
TEST_F(backup_fixture, backup_scope_exit_no_fire) {
    std::vector<int> order;
    { auto owner = guarded_scope(order); }
    EXPECT_TRUE(order.empty());
}

// Discarding an await result destroys its temporary guard immediately while running.
TEST_F(backup_fixture, backup_discarded_result_no_fire) {
    std::vector<int> order;
    { auto owner = discarded_guard(order); }
    EXPECT_TRUE(order.empty());
}

// A borrowed guard rejects construction in storage owned by the caller.
TEST_F(backup_fixture, backup_rejects_nonlocal_storage) {
    std::vector<int> order;
    auto owner = delayed_payload(order);
    auto command = ace::backup([] {});
    using guard_t = decltype(command.await_resume());
    static_assert(not std::is_move_constructible_v<guard_t>);
    static_assert(not std::is_copy_constructible_v<guard_t>);
    // Split the public awaiter protocol so the result would be constructed on
    // this ordinary stack, outside the coroutine whose state it would borrow.
    ASSERT_FALSE(command.await_suspend(owner._coroutine));
    EXPECT_THROW(static_cast<void>(command.await_resume()), std::invalid_argument);
}

// Detaching one guard suppresses it while preserving other local callbacks.
TEST_F(backup_fixture, backup_detach_suppresses_callback) {
    std::vector<int> order;
    { auto owner = guarded_eager(order, true); }
    EXPECT_EQ((std::vector<int>{1}), order);
}

// A callback accepting lifecycle receives the terminal cancellation status.
TEST_F(backup_fixture, backup_receives_canceled_status) {
    std::vector<ace::core::promise_lifecycle> states;
    { auto owner = guarded_status(states); }
    ASSERT_EQ(1u, states.size());
    EXPECT_EQ(ace::core::e_canceled, states[0]);
}

// Callback storage accepts move-only captures without type-erased allocation.
TEST_F(backup_fixture, backup_move_only_callback) {
    int result = 0;
    { auto owner = guarded_move_only(result); }
    EXPECT_EQ(42, result);
}

// An external observer delays cleanup until the suspended frame is actually destroyed.
TEST_F(backup_fixture, observer_separates_backup_from_frame_destruction) {
    std::vector<int> order;
    ace::core::control_block_handle held;
    {
        auto owner = guarded_eager(order);
        held = owner.observe();
        held.cancel();
        held = owner.observe();
    }
    EXPECT_TRUE(held.done());
    EXPECT_TRUE(order.empty());
    held = {};
    EXPECT_EQ((std::vector<int>{2, 1}), order);
}

// The final observer may release the frame on a foreign thread without owning its guard.
TEST_F(backup_fixture, backup_final_release_on_foreign_thread) {
    std::vector<int> order;
    ace::core::control_block_handle held;
    {
        auto owner = guarded_eager(order);
        held = owner.observe();
    }
    EXPECT_TRUE(order.empty());
    // The intrusive observer is copyable, so transfer access through join
    // instead of making a capture that would keep another reference alive.
    std::thread([&held] { held = {}; }).join();
    EXPECT_EQ((std::vector<int>{2, 1}), order);
}

// Synchronous local guards need no arena storage beyond the parent coroutine frame.
TEST_F(backup_fixture, synchronous_backup_has_no_extra_arena_allocation) {
    std::thread([] {
        auto& arena = ace::core::arena::get_instance();
        const auto before = arena.stats();
        std::vector<int> order;
        {
            auto owner = guarded_eager(order);
            EXPECT_EQ(before.op_counter + 1, arena.stats().op_counter);
        }
        EXPECT_EQ(before.in_use_bytes, arena.stats().in_use_bytes);
        EXPECT_EQ((std::vector<int>{2, 1}), order);
    }).join();
}

// Task payloads are scheduled by frame destruction and can suspend before cleanup.
TEST_F(backup_fixture, backup_task_payload_awaited) {
    std::vector<int> order;
    { auto owner = guarded_task(order); }
    EXPECT_TRUE(order.empty());
    ace::run();
    EXPECT_EQ((std::vector<int>{7}), order);
    EXPECT_TRUE(ace::empty());
}

// A detached task payload is destroyed without ever being scheduled.
TEST_F(backup_fixture, backup_detach_suppresses_task) {
    std::vector<int> order;
    { auto owner = guarded_task(order, true); }
    ace::run();
    EXPECT_TRUE(order.empty());
}

// A coroutine callback owns its move-only closure until its suspended task completes.
TEST_F(backup_fixture, backup_coroutine_callback_keeps_closure_alive) {
    int result = 0;
    { auto owner = guarded_task_factory(result); }
    EXPECT_EQ(0, result);
    ace::run();
    EXPECT_EQ(42, result);
}

// A suspended coroutine callback retains its closure and receives the cancellation status.
TEST_F(backup_fixture, backup_coroutine_callback_receives_status) {
    int result = 0;
    { auto owner = guarded_status_task(result); }
    ace::run();
    EXPECT_EQ(23, result);
}

// Throwing synchronous callbacks report their error while older guards still execute.
TEST_F(backup_fixture, backup_throwing_callback_preserves_remaining_guards) {
    std::vector<int> order;
    { auto owner = guarded_throwing_callback(order); }
    EXPECT_EQ((std::vector<int>{3, 2, 1}), order);
}

// Exception unwinding leaves cancellation-only backups inactive.
TEST_F(backup_fixture, backup_exception_does_not_fire) {
    std::vector<int> order;
    { auto owner = guarded_exception(order); }
    EXPECT_TRUE(order.empty());
}

// Canceling an automaton suspended at co_yield invokes its local guard at destruction.
TEST_F(backup_fixture, backup_in_automaton_cancel) {
    std::vector<int> order;
    {
        auto owner = guarded_automaton(order);
        EXPECT_EQ(10, owner.awake());
        owner.observe().cancel();
    }
    EXPECT_EQ((std::vector<int>{1}), order);
}

// A spawned task uses the same local cleanup path when its public handle cancels it.
TEST_F(backup_fixture, backup_cancel_via_spawn_handle) {
    std::vector<int> order;
    ace::schedule(cancel_spawned(order));
    ace::run();
    EXPECT_EQ((std::vector<int>{1}), order);
    EXPECT_TRUE(ace::empty());
}

// Exhausting the arena after registration leaves synchronous local cleanup available.
TEST_F(backup_fixture, exhausted_arena_destruction_preserves_sync_backup) {
    ASSERT_EXIT({
        auto& config = ace::cfg::g_config;
        config._max_allocation_size = 0;
        config._breach_memory_limit = false;
        std::vector<int> order;
        {
            auto owner = guarded_eager(order);
            config._max_allocation_size = 1;
        }
        config._max_allocation_size = 0;
        std::_Exit(order == std::vector<int>({2, 1}) ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
}

// Async callbacks reserve their execution frame before the arena can become exhausted.
TEST_F(backup_fixture, exhausted_arena_destruction_preserves_async_backup) {
    ASSERT_EXIT({
        auto& config = ace::cfg::g_config;
        config._max_allocation_size = 0;
        config._breach_memory_limit = false;
        int result = 0;
        {
            auto owner = guarded_task_factory(result);
            config._max_allocation_size = 1;
        }
        config._max_allocation_size = 0;
        ace::run();
        std::_Exit(result == 42 ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
}

} // namespace
