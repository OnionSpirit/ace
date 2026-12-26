#include <concepts>
#include <cstdint>
#include <memory>
#include <utility>

#include "environment.h"

#include <ace/console.h>
#include <ace/futures/get_runner.h>
#include <ace/futures/polling.h>
#include <ace/futures/roaming.h>

namespace {

struct context_fixture : base_fixture {
    ace::promise<bool> simple_context_test() {
        base_fixture::once_suspend tests_future;
        co_await tests_future;
        ace::println("One suspend complete");
        co_return true;
    }

    ace::task nested_context_suspender() {
        co_await simple_context_test();
        ace::println("Nested call complete");
        co_return;
    }

    static ace::task completed_task() {
        co_return;
    }
    struct lifetime_token {
        int& destroyed;
        ~lifetime_token() { ++destroyed; }
    };

    static ace::task tracked_task(std::unique_ptr<lifetime_token> token, bool suspend) {
        if (suspend) {
            once_suspend blocker;
            co_await blocker;
        }
        co_return;
    }

    static ace::task joining_task(ace::core::control_block_handle observer, int& resumed) {
        co_await ace::core::join_handler<>{observer};
        ++resumed;
    }

    static ace::task guarded_task(std::vector<int>& callbacks) {
        auto first = co_await ace::backup([&callbacks] { callbacks.push_back(1); });
        auto second = co_await ace::backup([&callbacks] { callbacks.push_back(2); });
        once_suspend blocker;
        co_await blocker;
    }

    enum class event { canceled, released, resumed };
    using events = std::vector<event>;

    // Track the installed router only. Moving it into a slot leaves an inert temporary.
    struct traced_router final : ace::runner_router {
        // Force real nested suspension and cancellation to carry a non-inline router.
        [[maybe_unused]] std::byte payload[128] {};
        events* log;
        explicit traced_router(events& log) : log(&log) {}
        traced_router(traced_router&& other) noexcept : log(std::exchange(other.log, nullptr)) {}
        void cancel() override { log->push_back(event::canceled); }
        ~traced_router() override {
            if (log) log->push_back(event::released);
        }
    };

    struct traced_wait : ace::core::traits::future_traits<traced_wait> {
        IMPORT_FUTURE_ENV(traced_wait)
        events& log;
        explicit traced_wait(events& log) : log(log) {}
        void await_suspend(auto caller) { caller.promise()._runner_router = traced_router(log); }
        void await_resume() { log.push_back(event::resumed); }
    };

    static ace::task routed_task(events& log) {
        co_await traced_wait(log);
    }

    static ace::task await_child(ace::task child) {
        co_await std::move(child);
    }
};

// Verifies an explicit release wakes every joiner exactly once after completion.
TEST_F(context_fixture, release_waiters) {
    ace::core::runner runner;
    auto target = completed_task();
    int first = 0;
    int second = 0;
    runner.attach(joining_task(target.observe(), first));
    runner.attach(joining_task(target.observe(), second));
    while (runner.run()) {}
    ASSERT_EQ(first, 0);
    ASSERT_EQ(second, 0);

    // Keep the owner alive so only the explicit drain can publish the parked nodes.
    target.awake();
    target.release_waiters();
    target.release_waiters();
    while (runner.run()) {}
    EXPECT_EQ(first, 1);
    EXPECT_EQ(second, 1);
    EXPECT_TRUE(runner.empty());
}

// Verifies release_router destroys the installed router once without canceling the operation.
TEST_F(context_fixture, release_router) {
    events log;
    {
        auto task = routed_task(log);
        task.awake();
        ASSERT_FALSE(task.is_resumable());
        task.release_router();
        task.release_router();
        EXPECT_TRUE(task.is_resumable());
        EXPECT_EQ(log, events{event::released});
    }
    EXPECT_EQ(log, events{event::released});
}

// Verifies destroying a suspended task cancels its router before releasing it.
TEST_F(context_fixture, async_destructor_with_router) {
    events log;
    {
        auto task = routed_task(log);
        task.awake();
        ASSERT_TRUE(log.empty());
    }
    EXPECT_EQ(log, (events{event::canceled, event::released}));
}

// Verifies destruction of an unobserved, router-free suspension releases its frame immediately.
TEST_F(context_fixture, async_destructor_no_router) {
    int destroyed = 0;
    {
        auto task = tracked_task(std::make_unique<lifetime_token>(destroyed), true);
        task.awake();
        ASSERT_TRUE(task.is_exist());
        ASSERT_EQ(destroyed, 0);
    }
    EXPECT_EQ(destroyed, 1);
}

// Verifies a completed coroutine remains ready on repeated checks without a second resume.
TEST_F(context_fixture, await_ready_done) {
    auto task = completed_task();
    task.awake();
    ASSERT_FALSE(task.is_exist());
    EXPECT_TRUE(task.await_ready());
    EXPECT_TRUE(task.await_ready());
}

// Verifies repeated readiness checks cannot resume an operation until its router is released.
TEST_F(context_fixture, await_ready_with_router) {
    events log;
    auto task = routed_task(log);
    task.awake();
    EXPECT_FALSE(task.await_ready());
    EXPECT_FALSE(task.await_ready());
    EXPECT_TRUE(log.empty());
    task.release_router();
    EXPECT_TRUE(task.await_ready());
    EXPECT_EQ(log, (events{event::released, event::resumed}));
}

// Verifies await_ready drives a lazy coroutine to its first suspension and then to completion.
TEST_F(context_fixture, await_ready_resumable) {
    int destroyed = 0;
    auto task = tracked_task(std::make_unique<lifetime_token>(destroyed), true);
    auto status = task.observe();
    EXPECT_FALSE(task.await_ready());
    EXPECT_FALSE(status.done());
    EXPECT_TRUE(task.await_ready());
    EXPECT_TRUE(status.finished());
}

// Verifies a child created outside a runner inherits the runner of its waiting parent.
TEST_F(context_fixture, await_suspend_propagates_runner) {
    ace::core::runner runner;
    ace::core::runner* observed = nullptr;
    auto child = [](ace::core::runner*& observed) -> ace::task {
        // Force the parent's await_suspend to bind the child before asking for the runner.
        co_await ace::suspend{};
        observed = co_await ace::get_runner{};
    };
    runner.attach(await_child(child(observed)));
    while (runner.run()) {}
    EXPECT_EQ(observed, &runner);
    EXPECT_TRUE(runner.empty());
}

// Verifies the waiting parent takes sole ownership of a suspended child's router.
TEST_F(context_fixture, await_suspend_steals_router) {
    events log;
    {
        auto parent = await_child(routed_task(log));
        parent.awake();
        ASSERT_TRUE(log.empty());
        // Releasing through the parent must free the child's router before either frame dies.
        parent.release_router();
        ASSERT_EQ(log, events{event::released});
        parent.awake();
        EXPECT_FALSE(parent.is_exist());
    }
    EXPECT_EQ(log, (events{event::released, event::resumed}));
}

// Verifies void await_resume completes without producing a value or altering terminal status.
TEST_F(context_fixture, await_resume_void) {
    auto task = completed_task();
    auto status = task.observe();
    ASSERT_TRUE(task.await_ready());
    static_assert(std::same_as<decltype(task.await_resume()), void>);
    task.await_resume();
    EXPECT_TRUE(status.finished());
}

// An empty or moved-from async is detectable and cannot be observed or awaited.
TEST_F(context_fixture, empty_async_rejects_observation_and_await) {
    ace::task empty;
    EXPECT_FALSE(empty.is_resumable());
    EXPECT_THROW(empty.observe(), std::invalid_argument);
    auto source = completed_task();
    auto moved = std::move(source);
    EXPECT_THROW(source.await_ready(), std::invalid_argument);

    bool caught = false;
    auto await_empty = [](ace::task& operation, bool& result) -> ace::task {
        try {
            co_await operation;
        } catch (const std::invalid_argument& error) {
            EXPECT_STREQ("cannot await an empty async", error.what());
            result = true;
        }
    };
    ace::schedule(await_empty(empty, caught));
    ace::run();
    EXPECT_TRUE(caught);
}

// Verifies typed await_resume transfers ownership of the exact value returned by the coroutine.
TEST_F(context_fixture, await_resume_typed) {
    auto produce = [](std::unique_ptr<int> value) -> ace::async<std::unique_ptr<int>> {
        co_return std::move(value);
    };
    auto input = std::make_unique<int>(42);
    auto* original = input.get();
    auto task = produce(std::move(input));
    ASSERT_TRUE(task.await_ready());
    auto result = task.await_resume();
    static_assert(std::same_as<decltype(result), std::unique_ptr<int>>);
    EXPECT_EQ(result.get(), original);
}

// Verifies get_current_pool is scoped to the active runner and clears on returning to its caller.
TEST_F(context_fixture, get_current_pool) {
    ace::core::runner runner;
    ace::runner_pool_t* observed = nullptr;
    auto inspect = [](ace::runner_pool_t*& observed) -> ace::task {
        observed = ace::task::get_current_pool();
        EXPECT_EQ(observed, ace::core::runner::get().as<ace::runner_pool_t>());
        co_return;
    };
    EXPECT_EQ(ace::task::get_current_pool(), nullptr);
    runner.attach(inspect(observed));
    while (runner.run()) {}
    EXPECT_NE(observed, nullptr);
    EXPECT_EQ(ace::task::get_current_pool(), nullptr);
}

// Verifies that an eager coroutine crosses its single busy suspension and finishes.
TEST_F(context_fixture, do_co_await_test) {
    auto r = simple_context_test();
    r._coroutine.promise()._runner =
        reinterpret_cast<ace::task::runner_pool_t*>(uintptr_t{1});
    ASSERT_TRUE(r);
    r.awake();
    ASSERT_FALSE(r);
}

// Verifies that a nested coroutine requires both suspension points to be resumed.
TEST_F(context_fixture, do_nested_suspend_test) {
    auto r = nested_context_suspender();
    r._coroutine.promise()._runner =
        reinterpret_cast<ace::task::runner_pool_t*>(uintptr_t{1});
    ASSERT_TRUE(r);
    r.awake();
    r.awake();
    ASSERT_FALSE(r);
}

// Verifies that const access can inspect a live nested coroutine without consuming it.
TEST_F(context_fixture, do_const_nested_suspend_test) {
    const auto r = nested_context_suspender();
    r._coroutine.promise()._runner =
        reinterpret_cast<ace::task::runner_pool_t*>(uintptr_t{1});
    ASSERT_TRUE(r);
    ASSERT_TRUE(r);
}

// Verifies that a default-constructed task has no coroutine state.
TEST_F(context_fixture, do_empty_context_test) {
    auto r = ace::task();
    ASSERT_FALSE(r);
}

// Verifies that a runner executes the nested coroutine and drains its queue.
TEST_F(context_fixture, do_runner_test) {
    ace::core::runner runner;
    runner.attach(nested_context_suspender());
    ASSERT_TRUE(runner.run());
    // println() schedules polling I/O, and one bounded run() call is not a
    // drain contract. Pump until both the task and its service work complete.
    while (runner.run()) {}
    // An empty runner here proves the nested suspension did not strand a task node.
    ASSERT_TRUE(runner.empty());
}

// Verifies that task_wrap converts a typed async into the task type accepted by schedule.
TEST_F(context_fixture, task_wrap_works) {
    static_assert(
        std::same_as<decltype(ace::task_wrap(std::declval<ace::async<int>>())), ace::task>,
        "task_wrap must return ace::task"
    );
    bool ran = false;
    auto typed = [](bool& ran) -> ace::async<int> {
        ran = true;
        co_return 42;
    };
    auto wrapped = ace::task_wrap(typed(ran));
    EXPECT_FALSE(ran);
    ace::schedule(std::move(wrapped));
    ace::run();
    EXPECT_TRUE(ran);
    EXPECT_TRUE(ace::empty());
}

// Verifies that automaton rules are recognized without requiring destructor cancellation.
TEST_F(context_fixture, automaton_no_cancel_in_dtor) {
    static_assert(
        ace::core::is_rule<ace::core::automaton_rule>,
        "automaton must satisfy is_rule"
    );
}

// Verifies that an empty task reports no live coroutine through is_exist().
TEST_F(context_fixture, is_exist_false_when_done) {
    ace::task t;
    EXPECT_FALSE(t.is_exist());
}

// Moving a task clears the source. Its destruction must leave the new owner's frame intact.
TEST_F(context_fixture, async_move_leaves_source_null) {
    auto t = completed_task();
    ace::task moved(std::move(t));
    // A null source prevents both task destructors from destroying the same frame.
    EXPECT_EQ(nullptr, t._coroutine);

    int destroyed = 0;
    {
        auto transfer = [](int& count) {
            auto source = tracked_task(std::make_unique<lifetime_token>(count), false);
            return ace::task{std::move(source)};
        };
        auto owner = transfer(destroyed);
        // The source is already gone. Only the returned task owns the suspended frame.
        EXPECT_EQ(0, destroyed);
        ASSERT_TRUE(owner.is_exist());
        owner.awake();
        EXPECT_TRUE(owner.observe().finished());
        EXPECT_EQ(0, destroyed);
    }
    EXPECT_EQ(1, destroyed);
}

// Verifies replacement releases each old frame exactly once across lifecycle and observer states.
TEST_F(context_fixture, async_move_assignment_releases_destination) {
    // States: absent, initially suspended, suspended in the body, and completed.
    for (int destination_state = 0; destination_state != 4; ++destination_state) {
        for (int source_state = 0; source_state != 4; ++source_state) {
            for (bool observed : {false, true}) {
                SCOPED_TRACE(::testing::Message() << destination_state << ":" << source_state << ":" << observed);
                int old_destroyed = 0;
                int new_destroyed = 0;
                {
                    ace::task destination;
                    ace::task source;
                    if (destination_state != 0)
                        destination = tracked_task(std::make_unique<lifetime_token>(old_destroyed), destination_state == 2);
                    if (source_state != 0)
                        source = tracked_task(std::make_unique<lifetime_token>(new_destroyed), source_state == 2);
                    if (destination_state >= 2) destination.awake();
                    if (source_state >= 2) source.awake();
                    {
                        ace::core::control_block_handle old_observer;
                        ace::core::control_block_handle new_observer;
                        if (observed) {
                            if (destination_state != 0) old_observer = destination.observe();
                            if (source_state != 0) new_observer = source.observe();
                        }
                        auto* result = &(destination = std::move(source));
                        EXPECT_EQ(result, &destination);
                        EXPECT_FALSE(source.track().has_value());
                        EXPECT_EQ(destination.track().has_value(), source_state != 0);
                        // Observer ownership deliberately delays frame destruction until its final release.
                        EXPECT_EQ(old_destroyed, destination_state != 0 && !observed ? 1 : 0);
                        EXPECT_EQ(new_destroyed, 0);
                        if (source_state == 3 and observed) { EXPECT_TRUE(new_observer.finished()); }
                    }
                    EXPECT_EQ(old_destroyed, destination_state != 0 ? 1 : 0);
                    EXPECT_EQ(new_destroyed, 0);
                }
                EXPECT_EQ(old_destroyed, destination_state != 0 ? 1 : 0);
                EXPECT_EQ(new_destroyed, source_state != 0 ? 1 : 0);
            }
        }
    }
}

// Verifies self-move preserves empty, suspended, completed, and observed coroutine ownership.
TEST_F(context_fixture, async_self_move_assignment_preserves_ownership) {
    for (int state = 0; state != 4; ++state) {
        int destroyed = 0;
        {
            ace::task operation;
            if (state != 0)
                operation = tracked_task(std::make_unique<lifetime_token>(destroyed), state == 2);
            if (state >= 2) operation.awake();
            ace::core::control_block_handle observer;
            if (state != 0) observer = operation.observe();
            const bool existed = operation.is_exist();
            auto& alias = operation;
            EXPECT_EQ(&(operation = std::move(alias)), &operation);
            EXPECT_EQ(operation.is_exist(), existed);
            EXPECT_EQ(operation.track().has_value(), state != 0);
            // Self-move must not run cancellation or drop the only owner reference.
            EXPECT_EQ(destroyed, 0);
            if (state == 3) { EXPECT_TRUE(observer.finished()); }
        }
        EXPECT_EQ(destroyed, state != 0 ? 1 : 0);
    }
}

// A dropped owner becomes terminal even when an observer retains the suspended locals.
TEST_F(context_fixture, owner_drop_cancels_before_final_release) {
    int destroyed = 0;
    auto task = tracked_task(std::make_unique<lifetime_token>(destroyed), true);
    auto observer = task.observe();
    task.awake();
    task = {};
    EXPECT_TRUE(observer.done());
    EXPECT_FALSE(observer.finished());
    // Drop is observable before destruction. Only the final reference releases the frame.
    EXPECT_EQ(destroyed, 0);
    observer = {};
    EXPECT_EQ(destroyed, 1);
}

// Verifies replacement destroys both live cancellation guards once in LIFO order.
TEST_F(context_fixture, async_move_assignment_fires_backups_once) {
    std::vector<int> callbacks;
    {
        auto destination = guarded_task(callbacks);
        destination.awake();
        ace::task empty;
        destination = std::move(empty);
        ace::run();
        EXPECT_EQ(callbacks, (std::vector<int>{2, 1}));
    }
    ace::run();
    // A second dispatcher drain detects duplicated callbacks during final destruction.
    EXPECT_EQ(callbacks, (std::vector<int>{2, 1}));
    EXPECT_TRUE(ace::empty());
}

// Verifies replacement wakes a waiter registered through the public observer join API.
TEST_F(context_fixture, async_move_assignment_releases_waiter) {
    int destroyed = 0;
    int resumed = 0;
    auto destination = tracked_task(std::make_unique<lifetime_token>(destroyed), true);
    ace::core::runner runner;
    runner.attach(joining_task(destination.observe(), resumed));
    runner.run();
    ASSERT_EQ(resumed, 0);
    // The joiner is now forwarded out of the runnable queue; replacement must reattach it.
    destination = ace::task{};
    while (runner.run()) {}
    EXPECT_EQ(resumed, 1);
    EXPECT_EQ(destroyed, 1);
    EXPECT_TRUE(runner.empty());
}

// Verifies that repeated observe() calls produce live handles to one control block.
TEST_F(context_fixture, observe_twice) {
    auto t = nested_context_suspender();
    if (t._coroutine) {
        auto h1 = t.observe();
        auto h2 = t.observe();
        EXPECT_FALSE(h1.is_idle());
        EXPECT_FALSE(h2.is_idle());
    }
}

// Each live frame retains one trace ID across repeated tracking and moves.
TEST_F(context_fixture, async_track) {
    auto t = simple_context_test();
    const auto trace = t.track();
    ASSERT_TRUE(trace.has_value());
    EXPECT_EQ(t.track(), trace);
    auto other = simple_context_test();
    const auto second = other.track();
    ASSERT_TRUE(second.has_value());
    // Both frames are still alive, so the allocator cannot recycle either ID.
    EXPECT_NE(*trace, *second);
    auto moved = std::move(t);
    EXPECT_EQ(moved.track(), trace);
    EXPECT_FALSE(t.track().has_value());
}

// Verifies that track() reports an error rather than touching an absent frame.
TEST_F(context_fixture, async_track_dead) {
    ace::task t;
    auto trace = t.track();
    EXPECT_FALSE(trace.has_value());
}

// Verifies that prefetch() accepts a live coroutine frame without throwing.
TEST_F(context_fixture, async_prefetch) {
    auto t = nested_context_suspender();
    if (t._coroutine) {
        EXPECT_NO_THROW(t.prefetch());
    }
}

template <typename value_t>
struct custom_eager_rule : ace::core::eager_rule<value_t> {
    // A custom router may require the owning handle at construction.
    template <typename owner, typename result, template <typename> typename rule>
    struct promise_router : ace::core::traits::promise_router<owner, result, rule> {
        using base = ace::core::traits::promise_router<owner, result, rule>;
        using base::base;
        promise_router() = delete;

    private:
        bool read {};
        // A stateful rule can expose a single-use result through the public virtual interface.
        bool return_value(void* destination) noexcept override {
            if (std::exchange(read, true)) return false;
            return base::return_value(destination);
        }
    };
};

using custom_eager_async = ace::async<int, custom_eager_rule>;

custom_eager_async custom_rule_value() {
    co_return 42;
}

ace::task consume_custom_rule(int& result) {
    auto value = custom_rule_value();
    result = co_await value;
}

// Built-in and custom rules select a promise router implementing the control block interface.
TEST_F(context_fixture, rule_selects_promise_router) {
    using lazy = ace::async<int>;
    using eager = ace::promise<int>;
    using yielding = ace::automaton<int>;
    // A second locals object would duplicate the router and every rule-specific field.
    constexpr auto compact = []<class A>() {
        using promise = typename A::promise_type;
        return sizeof(promise) <= sizeof(typename promise::promise_traits_t)
            + sizeof(typename A::promise_locals) + alignof(promise) - 1;
    };
    static_assert(compact.operator()<lazy>());
    static_assert(compact.operator()<eager>());
    static_assert(compact.operator()<yielding>());
    // Check the whole promise too. Padding inside either base escapes the sum above.
    static_assert(sizeof(ace::task::promise_type) <= 9 * sizeof(void*));
    static_assert(sizeof(ace::promise<>::promise_type) <= 7 * sizeof(void*));
    static_assert(not std::default_initializable<custom_eager_async::promise_router>);
    static_assert(std::derived_from<lazy::promise_router, ace::core::traits::promise_router_handle>);
    static_assert(std::same_as<lazy::promise_router,
        lazy::rule_t::promise_router<lazy, int, ace::core::lazy_rule>>);
    static_assert(std::same_as<eager::promise_router,
        eager::rule_t::promise_router<eager, int, ace::core::eager_rule>>);
    static_assert(std::same_as<yielding::promise_router,
        yielding::rule_t::promise_router<yielding, int, ace::core::automaton_rule>>);
    static_assert(std::same_as<custom_eager_async::promise_router,
        custom_eager_async::rule_t::promise_router<custom_eager_async, int, custom_eager_rule>>);

    int result = 0;
    ace::schedule(consume_custom_rule(result));
    ace::run();
    // A real custom-rule coroutine exercises router construction with an incomplete owning type.
    EXPECT_EQ(result, 42);
    EXPECT_TRUE(ace::empty());

    // Both observers outlive the owner and must dispatch to the same custom router.
    auto first = custom_rule_value().observe();
    auto second = first;
    result = 0;
    ASSERT_TRUE(first.return_value(&result));
    EXPECT_EQ(result, 42);
    EXPECT_FALSE(second.return_value(&result));
    auto independent = custom_rule_value().observe();
    EXPECT_TRUE(independent.return_value(&result));
}

} // namespace

namespace {
// Each suspension propagates only roaming from a typed child to its void parent.
TEST_F(context_fixture, nested_roaming_preserves_parent_flags) {
    static_assert(sizeof(ace::task::promise_type::_flags) == 1);
    auto child = []() -> ace::async<int> {
        co_await ace::roaming{true};
        co_await ace::suspend{};
        co_await ace::roaming{false};
        co_await ace::suspend{};
        co_return 42;
    };
    auto parent = [](ace::async<int> inner, int& result) -> ace::task {
        co_await ace::polling{true};
        result = co_await std::move(inner);
    };
    int result = 0;
    auto outer = parent(child(), result);
    const auto& flags = outer._coroutine.promise()._flags;
    for (bool expected : {true, false}) {
        outer.awake();
        ASSERT_TRUE(outer.is_exist());
        // Polling policies deliberately differ between the two frames.
        EXPECT_EQ(expected, flags.roaming);
        EXPECT_TRUE(flags.polling);
    }
    outer.awake();
    EXPECT_EQ(result, 42);
}

// Three nested frames can forward, release and register another router before completion.
TEST_F(context_fixture, nested_router_forwarding_reregisters) {
    events log;
    auto leaf = [](events& trace) -> ace::task {
        co_await traced_wait(trace);
        co_await traced_wait(trace);
    };
    auto outer = await_child(await_child(leaf(log)));
    outer.awake();
    EXPECT_TRUE(log.empty());
    outer.release_router();
    outer.awake();
    EXPECT_EQ(log, (events{event::released, event::resumed}));
    // The second suspension must publish a fresh router from the same live leaf frame.
    EXPECT_FALSE(outer.is_resumable());
    outer.release_router();
    outer.awake();
    EXPECT_EQ(log, (events{event::released, event::resumed,
                           event::released, event::resumed}));
}

// Canceling an outer frame destroys its forwarded router before destroying inner frames.
TEST_F(context_fixture, nested_router_forwarding_cancels_once) {
    events log;
    {
        auto outer = await_child(await_child(routed_task(log)));
        outer.awake();
        EXPECT_TRUE(log.empty());
    }
    EXPECT_EQ(log, (events{event::canceled, event::released}));
}
} // namespace

// A failed first join registration must reattach the waiter and allow a fresh attempt.
TEST_F(context_fixture, join_queue_allocation_failure_is_catchable) {
    auto target = completed_task();
    ace::core::runner runner;
    bool caught = false;
    bool joined = false;
    auto join = [&]() -> ace::task {
        ace::core::join_handler<> wait(target.observe());
        try {
            joined = co_await wait;
        } catch (const std::bad_alloc&) {
            caught = true;
        }
        if (caught) joined = co_await wait;
    };
    auto waiter = join();
    // Install the router before denying allocation specifically for the waiters queue.
    waiter.awake();
    runner.attach(std::move(waiter));
    auto& config = ace::cfg::g_config;
    const auto saved = config;
    config._max_allocation_size = 1;
    config._breach_memory_limit = false;
    EXPECT_TRUE(runner.yank());
    config = saved;
    while (runner.run()) {}
    EXPECT_TRUE(caught);
    EXPECT_FALSE(joined);
    target.awake();
    target.release_waiters();
    while (runner.run()) {}
    EXPECT_TRUE(joined);
    EXPECT_TRUE(runner.empty());
}

// A second join reuses the first queue even when the arena cannot allocate a replacement.
TEST_F(context_fixture, join_reuses_queue_with_exhausted_arena) {
    ace::core::runner runner;
    auto target = completed_task();
    int resumed = 0;
    runner.attach(joining_task(target.observe(), resumed));
    while (runner.run()) {}
    ASSERT_EQ(0, resumed);

    auto waiter = joining_task(target.observe(), resumed);
    // Install the second router first so the limit isolates queue registration.
    waiter.awake();
    runner.attach(std::move(waiter));
    auto& config = ace::cfg::g_config;
    const auto saved = config;
    config._max_allocation_size = 1;
    config._breach_memory_limit = false;
    EXPECT_TRUE(runner.yank());
    config = saved;
    EXPECT_TRUE(runner.empty());
    EXPECT_EQ(0, resumed);

    target.awake();
    target.release_waiters();
    while (runner.run()) {}
    EXPECT_EQ(2, resumed);
    EXPECT_TRUE(runner.empty());
}

namespace {

// A second consumer must own the next router even if the previous consumer is still observed.
TEST_F(context_fixture, automaton_routes_only_to_current_consumer) {
    auto producer = [](events& log, bool cancel_first) -> ace::automaton<int> {
        if (cancel_first) {
            co_await ace::suspend{};
        } else {
            co_yield 1;
        }
        co_await traced_wait(log);
        co_return 2;
    };
    auto consume = [](ace::automaton<int>& source, int& value) -> ace::task {
        value = co_await source;
    };
    for (bool cancel_first : {false, true}) {
        SCOPED_TRACE(cancel_first);
        events log;
        auto source = producer(log, cancel_first);
        int value = 0;
        auto first = consume(source, value);
        auto retained = first.observe();
        first.awake();
        if (cancel_first) first.observe().cancel();
        else first.awake();
        ASSERT_TRUE(retained.done());
        ASSERT_EQ(cancel_first ? 0 : 1, value);
        first = {};
        auto second = consume(source, value);
        second.awake();
        // Keep the old frame alive to turn a stale write into observable misrouting.
        second.release_router();
        ASSERT_EQ((events{event::released}), log);
        second.awake();
        EXPECT_EQ((events{event::released, event::resumed}), log);
        EXPECT_EQ(2, value);
    }
}

} // namespace
