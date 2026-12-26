#include <concepts>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <variant>

#include "environment.h"

namespace {

struct compose_extra_fixture : base_fixture {
    ace::core::runner runner;

    // Let observers park on empty channels before the test chooses which branch to wake.
    void drain() {
        while (runner.run()) {}
        EXPECT_TRUE(runner.empty());
    }

    static ace::task wait_for_input(ace::bus<int>& gate) {
        (void)co_await gate.pull();
    }

    static ace::async<int> pull_value(ace::bus<int>* channel) {
        co_return co_await channel->pull();
    }

    template<bool typed_first>
    void check_mixed_race() {
        for (bool typed_wins : {false, true}) {
            ace::bus<int> data, gate;
            std::optional<int> result = -1;
            auto race = [&]() -> ace::task {
                if constexpr (typed_first) {
                    auto value = co_await (data.pull() or wait_for_input(gate));
                    static_assert(std::same_as<decltype(value), std::optional<int>>);
                    result = value;
                } else {
                    auto value = co_await (wait_for_input(gate) or data.pull());
                    static_assert(std::same_as<decltype(value), std::optional<int>>);
                    result = value;
                }
            };
            runner.attach(race());
            drain();
            EXPECT_EQ(result, -1);
            // Zero distinguishes an engaged optional from the void winner's nullopt.
            (typed_wins ? data : gate) << 0;
            drain();
            EXPECT_EQ(result, typed_wins ? std::optional{0} : std::nullopt);
        }
    }

    template<bool typed_first>
    void check_mixed_join() {
        for (bool typed_ready_first : {false, true}) {
            ace::bus<int> data, gate;
            std::optional<int> result;
            auto join = [&]() -> ace::task {
                if constexpr (typed_first) {
                    auto value = co_await (data.pull() and wait_for_input(gate));
                    static_assert(std::same_as<decltype(value), int>);
                    result = value;
                } else {
                    auto value = co_await (wait_for_input(gate) and data.pull());
                    static_assert(std::same_as<decltype(value), int>);
                    result = value;
                }
            };
            runner.attach(join());
            (typed_ready_first ? data : gate) << 17;
            drain();
            EXPECT_FALSE(result.has_value());
            (typed_ready_first ? gate : data) << 23;
            drain();
            EXPECT_EQ(result, typed_ready_first ? 17 : 23);
        }
    }

    // Delegate parking to a real channel and observe the coroutine that awaits this operand.
    struct observed_pull : ace::core::traits::busy_future_traits<observed_pull> {
        IMPORT_BUSY_FUTURE_ENV(observed_pull)
        decltype(std::declval<ace::bus<int>&>().pull()) input;
        ace::core::control_block_handle& observer;

        observed_pull(ace::bus<int>& gate, ace::core::control_block_handle& observer)
            : input(gate.pull()), observer(observer) {}
        bool await_ready() override { return input.await_ready(); }
        bool await_suspend(auto caller) {
            observer = ace::core::control_block_handle(caller);
            return input.await_suspend(caller);
        }
        void await_resume() { (void)input.await_resume(); }
    };
};

ace::task race_inputs(ace::bus<int>& left, ace::bus<int>& right, ace::bus<int>& output) {
    auto winner = co_await (left.pull() or right.pull());
    EXPECT_EQ(0u, winner.index());
    if (winner.index() == 0) output << std::get<0>(winner);
}

ace::task await_both(ace::bus<int>& left, ace::bus<int>& right, ace::bus<int>& output) {
    auto [first, second] = co_await (left.pull() and right.pull());
    output << (first * 10 + second);
}

ace::task open_branches(ace::bus<int>& left, ace::bus<int>& right, ace::bus<int>& output) {
    right << 2;
    co_await ace::suspend{};
    EXPECT_TRUE(output.empty());
    left << 1;
}

ace::task pipe_completion_marker(ace::bus<int>& channel, ace::bus<int>& input) {
    auto record = [&channel](int value) { channel << (value + 1); };
    input << 41;
    co_await (input.pull() >> record);
}

// Verifies the only ready branch wins and cancellation leaves the other channel usable.
TEST_F(compose_extra_fixture, or_await_left_wins) {
    ace::bus<int> left, right, output;
    left << 17;
    ace::schedule(race_inputs(left, right, output));
    ace::run();
    EXPECT_TRUE(ace::empty());
    EXPECT_EQ((std::vector<int>{17}), fetch(output));
    right << 23;
    EXPECT_EQ((std::vector<int>{23}), fetch(right));
}

// Verifies the right operand wins at index one even when both result types are identical.
TEST_F(compose_extra_fixture, or_await_right_wins) {
    ace::bus<int> left, right;
    std::variant<int, int> result;
    auto race = [&]() -> ace::task {
        result = co_await (left.pull() or right.pull());
    };
    right << 42;
    runner.attach(race());
    drain();
    ASSERT_EQ(result.index(), 1u);
    EXPECT_EQ(std::get<1>(result), 42);
    EXPECT_TRUE(right.empty());
}

// Verifies a race between void operations returns the integer index of the first to finish.
TEST_F(compose_extra_fixture, or_await_void_void) {
    for (int winner : {0, 1}) {
        ace::bus<int> left, right;
        int index = -1;
        auto race = [&]() -> ace::task {
            auto result = co_await (wait_for_input(left) or wait_for_input(right));
            static_assert(std::same_as<decltype(result), int>);
            index = result;
        };
        runner.attach(race());
        drain();
        EXPECT_EQ(index, -1);
        (winner == 0 ? left : right) << 1;
        drain();
        EXPECT_EQ(index, winner);
    }
}

// Verifies a typed left winner returns an engaged optional and a void right winner returns nullopt.
TEST_F(compose_extra_fixture, or_await_typed_void) {
    check_mixed_race<true>();
}

// Verifies a void left winner returns nullopt and a typed right winner returns an engaged optional.
TEST_F(compose_extra_fixture, or_await_void_typed) {
    check_mixed_race<false>();
}

// Verifies a heterogeneous race preserves the type, index and value of either winning operand.
TEST_F(compose_extra_fixture, or_await_typed_typed) {
    for (bool left_wins : {false, true}) {
        ace::bus<int> left;
        ace::bus<long> right;
        std::variant<int, long> winner;
        auto race = [&]() -> ace::task {
            auto value = co_await (left.pull() or right.pull());
            static_assert(std::same_as<decltype(value), std::variant<int, long>>);
            winner = value;
        };
        runner.attach(race());
        drain();
        if (left_wins) left << 17;
        else right << 23L;
        drain();
        ASSERT_EQ(winner.index(), left_wins ? 0u : 1u);
        if (left_wins) EXPECT_EQ(std::get<int>(winner), 17);
        else EXPECT_EQ(std::get<long>(winner), 23L);
    }
}

// Verifies the winning observer terminates successfully and the parked loser is canceled.
TEST_F(compose_extra_fixture, or_await_cancel_observer) {
    ace::bus<int> left, right;
    ace::core::control_block_handle loser, winner;
    int result = -1;
    auto race = [&]() -> ace::task {
        result = co_await (observed_pull(left, loser) or observed_pull(right, winner));
    };
    runner.attach(race());
    drain();
    ASSERT_FALSE(loser.is_idle());
    ASSERT_FALSE(winner.is_idle());
    EXPECT_FALSE(loser.done());
    EXPECT_FALSE(winner.done());
    right << 1;
    drain();
    EXPECT_EQ(result, 1);
    EXPECT_TRUE(winner.finished());
    EXPECT_TRUE(loser.done());
    EXPECT_FALSE(loser.finished());
    // A canceled observer must not consume later traffic on its former channel.
    left << 2;
    drain();
    EXPECT_EQ(fetch(left), (std::vector<int>{2}));
}

// Verifies canceling a suspended race stops both registered observers and skips the continuation.
TEST_F(compose_extra_fixture, or_await_router_cancel) {
    ace::bus<int> left, right;
    ace::core::control_block_handle first, second;
    int destroyed = 0;
    bool resumed = false;
    auto race = [&]() -> ace::task {
        struct scope_probe {
            int& count;
            ~scope_probe() { ++count; }
        } probe{destroyed};
        (void)co_await (observed_pull(left, first) or observed_pull(right, second));
        resumed = true;
    };
    auto operation = race();
    auto cancellation = operation.observe();
    runner.attach(std::move(operation));
    drain();
    // Both registrations must be live before cancellation to exercise the race router.
    ASSERT_FALSE(first.is_idle());
    ASSERT_FALSE(second.is_idle());
    EXPECT_FALSE(first.done());
    EXPECT_FALSE(second.done());
    EXPECT_EQ(destroyed, 0);
    cancellation.cancel();
    drain();
    // Both observer handles can be terminal even if the router leaked the parent node.
    EXPECT_EQ(destroyed, 1);
    EXPECT_TRUE(first.done());
    EXPECT_TRUE(second.done());
    EXPECT_FALSE(first.finished());
    EXPECT_FALSE(second.finished());
    left << 7;
    right << 9;
    drain();
    EXPECT_FALSE(resumed);
    EXPECT_EQ(fetch(left), (std::vector<int>{7}));
    EXPECT_EQ(fetch(right), (std::vector<int>{9}));
}

// Verifies that an and-composition resumes only after both branches deliver.
TEST_F(compose_extra_fixture, and_await_both_succeed) {
    ace::bus<int> channel;
    ace::bus<int> left, right;
    ace::schedule(await_both(left, right, channel));
    ace::schedule(open_branches(left, right, channel));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(channel);
    ASSERT_EQ(1u, values.size());
    EXPECT_EQ(12, values[0]);
}

// Verifies typed-and-void waits for both operands and returns only the left value.
TEST_F(compose_extra_fixture, and_await_typed_void) {
    check_mixed_join<true>();
}

// Verifies void-and-typed waits for both operands and returns only the right value.
TEST_F(compose_extra_fixture, and_await_void_typed) {
    check_mixed_join<false>();
}

// Verifies a heterogeneous join retains tuple order when the right operand finishes first.
TEST_F(compose_extra_fixture, and_await_typed_typed) {
    ace::bus<int> left;
    ace::bus<long> right;
    std::optional<std::tuple<int, long>> result;
    auto join = [&]() -> ace::task {
        auto value = co_await (left.pull() and right.pull());
        static_assert(std::same_as<decltype(value), std::tuple<int, long>>);
        result = value;
    };
    runner.attach(join());
    right << 23L;
    drain();
    EXPECT_FALSE(result.has_value());
    left << 17;
    drain();
    EXPECT_EQ(result, (std::tuple{17, 23L}));
}

// Verifies a three-way join waits for the middle operand even after the last observer finishes.
TEST_F(compose_extra_fixture, and_await_composed_3) {
    ace::bus<int> left, middle, right;
    std::optional<std::tuple<int, int, int>> result;
    auto join = [&]() -> ace::task {
        auto value = co_await (left.pull() and middle.pull() and right.pull());
        static_assert(std::same_as<decltype(value), std::tuple<int, int, int>>);
        result = value;
    };
    runner.attach(join());
    right << 3;
    drain();
    EXPECT_FALSE(result.has_value());
    left << 1;
    drain();
    EXPECT_FALSE(result.has_value());
    middle << 2;
    drain();
    EXPECT_EQ(result, (std::tuple{1, 2, 3}));
}

// Verifies a void sender invokes its zero-argument responder once and only after completion.
TEST_F(compose_extra_fixture, operator_pipe_void) {
    ace::bus<int> gate;
    int calls = 0;
    auto pipe = [&]() -> ace::task {
        auto respond = [&] { ++calls; };
        co_await (wait_for_input(gate) >> respond);
    };
    runner.attach(pipe());
    drain();
    EXPECT_EQ(calls, 0);
    gate << 1;
    drain();
    EXPECT_EQ(calls, 1);
}

// Verifies direct compose forwards the sender value and returns the responder's transformed result.
TEST_F(compose_extra_fixture, compose_function) {
    ace::bus<int> input;
    std::optional<long> result;
    auto run = [&]() -> ace::task {
        auto respond = [](int value) { return 2L * value; };
        result = co_await ace::core::compose(input.pull(), respond);
    };
    runner.attach(run());
    drain();
    EXPECT_FALSE(result.has_value());
    input << 21;
    drain();
    EXPECT_EQ(result, 42L);
}

// Verifies a pipe pushes its sender's value into a channel before the responder pulls it back.
TEST_F(compose_extra_fixture, pipe_with_channel) {
    ace::bus<int> source, channel;
    std::optional<int> result;
    auto pipe = [&]() -> ace::task {
        // Only pass the channel downstream so the responder must read the actual payload.
        auto push = [&](int value) {
            channel << value;
            return &channel;
        };
        result = co_await (source.pull() >> push >> pull_value);
    };
    runner.attach(pipe());
    drain();
    EXPECT_FALSE(result.has_value());
    source << 37;
    drain();
    EXPECT_EQ(result, 37);
    EXPECT_TRUE(source.empty());
    EXPECT_TRUE(channel.empty());
}

// Verifies the completion path used by the operator-pipe scenario.
TEST_F(compose_extra_fixture, operator_pipe) {
    ace::bus<int> channel;
    ace::bus<int> input;
    ace::schedule(pipe_completion_marker(channel, input));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(channel);
    ASSERT_EQ(1u, values.size());
    EXPECT_EQ(42, values[0]);
}


// A saved pipe owns its temporary pull operation and move-only capturing callable.
TEST_F(compose_extra_fixture, saved_pipe_owns_temporary_operands) {
    ace::bus<int> input;
    int result = 0;
    auto run = [&]() -> ace::task {
        auto operation = input.pull() >> [offset = std::make_unique<int>(40)](int value) {
            return value + *offset;
        };
        co_await ace::suspend{};
        result = co_await operation;
    };
    runner.attach(run());
    drain();
    input << 2;
    drain();
    EXPECT_EQ(result, 42);
}

// Binary and variadic compositions transfer move-only payloads to their consumer.
TEST_F(compose_extra_fixture, compositions_move_results) {
    ace::bus<std::unique_ptr<int>> a, b, c;
    int result = 0;
    auto run = [&]() -> ace::task {
        auto pair = co_await (a.pull() and b.pull());
        result += *std::get<0>(pair) + *std::get<1>(pair);
        auto race = co_await (a.pull() or b.pull() or c.pull());
        static_assert(std::same_as<decltype(race), std::variant<std::unique_ptr<int>>>);
        result += *std::get<0>(race);
        auto binary = co_await (a.pull() or b.pull());
        std::visit([&](auto& value) { result += *value; }, binary);
        auto triple = co_await (a.pull() and b.pull() and c.pull());
        result += *std::get<0>(triple) + *std::get<1>(triple) + *std::get<2>(triple);
    };
    runner.attach(run());
    drain();
    a << std::make_unique<int>(1);
    b << std::make_unique<int>(2);
    drain();
    c << std::make_unique<int>(3);
    drain();
    a << std::make_unique<int>(4);
    drain();
    a << std::make_unique<int>(5);
    b << std::make_unique<int>(6);
    c << std::make_unique<int>(7);
    drain();
    EXPECT_EQ(result, 28);
}


struct exhausted_router_wait : ace::core::traits::future_traits<exhausted_router_wait> {
    IMPORT_FUTURE_ENV(exhausted_router_wait)
    bool await_suspend(auto caller) {
        auto& config = ace::cfg::g_config;
        const auto limit = config._max_allocation_size;
        const auto breach = config._breach_memory_limit;
        config._max_allocation_size = ace::core::arena::get_instance().stats().in_use_bytes;
        config._breach_memory_limit = false;
        try {
            caller.promise()._runner_router = ace::runner_router{};
        } catch (...) {
            config._max_allocation_size = limit;
            config._breach_memory_limit = breach;
            throw;
        }
        config._max_allocation_size = limit;
        config._breach_memory_limit = breach;
        return false;
    }
    int await_resume() { return 0; }
};

// A router allocation failure inside an observer must wake its caller and cancel parked siblings.
TEST_F(compose_extra_fixture, operand_router_failure_reaches_caller) {
    for (int mode = 0; mode < 4; ++mode) {
        ace::bus<int> a, b;
        int caught = 0;
        auto run = [&]() -> ace::task {
            exhausted_router_wait wait;
            try {
                if (mode == 0) co_await (wait and a.pull());
                if (mode == 1) co_await (wait or a.pull());
                if (mode == 2) co_await (wait and a.pull() and b.pull());
                if (mode == 3) co_await (wait or a.pull() or b.pull());
            } catch (const std::bad_alloc&) {
                ++caught;
            }
        };
        auto task = run();
        auto parent = task.observe();
        runner.attach(std::move(task));
        drain();
        EXPECT_EQ(caught, 1) << mode;
        // A stranded caller would otherwise keep references to the local channels.
        if (not parent.done()) parent.cancel();
        drain();
        a << 1;
        b << 2;
        drain();
        EXPECT_EQ(caught, 1) << mode;
    }
}

struct counted_ready : ace::core::traits::future_traits<counted_ready> {
    IMPORT_FUTURE_ENV(counted_ready)
    int& starts;
    explicit counted_ready(int& count) : starts(count) {}
    bool await_ready() override { ++starts; return true; }
    bool await_suspend(auto) { return false; }
    int await_resume() { return 1; }
};

// Allocation failures cancel observers published before a later observer allocation fails.
TEST_F(compose_extra_fixture, publication_failure_cancels_observers) {
    const auto saved_limit = ace::cfg::g_config._max_allocation_size;
    const bool saved_breach = ace::cfg::g_config._breach_memory_limit;
    int failures = 0;
    for (int mode = 0; mode < 4; ++mode) {
        for (std::size_t allowance = 128; allowance <= 4096; allowance += 128) {
            int starts = 0;
            bool failed = false;
            auto run = [&]() -> ace::task {
                counted_ready a(starts), b(starts), c(starts);
                auto& arena = ace::core::arena::get_instance();
                ace::cfg::g_config._max_allocation_size = arena.stats().in_use_bytes + allowance;
                ace::cfg::g_config._breach_memory_limit = false;
                try {
                    if (mode == 0) co_await (a and b);
                    if (mode == 1) co_await (a or b);
                    if (mode == 2) co_await (a and b and c);
                    if (mode == 3) co_await (a or b or c);
                } catch (const std::bad_alloc&) {
                    failed = true;
                }
                ace::cfg::g_config._max_allocation_size = saved_limit;
                ace::cfg::g_config._breach_memory_limit = saved_breach;
            };
            runner.attach(run());
            drain();
            if (failed) {
                ++failures;
                // Published observers must be canceled before touching unwound operand storage.
                EXPECT_EQ(starts, 0);
            }
        }
    }
    EXPECT_GT(failures, 0);
}


struct rvalue_responder {
    int operator()(int value) && { return value + 1; }
    int operator()(int) & = delete;
};

int increment_pipe_value(int value) { return value + 1; }
ace::async<int> increment_pipe_async(int value) { co_return value + 1; }

// Rvalue-only callables and explicitly selected function overloads retain their interfaces.
TEST_F(compose_extra_fixture, pipe_preserves_responder_category_and_templates) {
    ace::bus<int> input;
    int result = 0;
    auto run = [&]() -> ace::task {
        result += co_await (input.pull() >> rvalue_responder{});
        using sender_t = decltype(input.pull());
        result += co_await ace::core::compose<sender_t, int, int>(input.pull(), increment_pipe_value);
        result += co_await ace::core::compose<sender_t, int, int, ace::core::lazy_rule>(
            input.pull(), increment_pipe_async);
    };
    runner.attach(run());
    drain();
    for (int value : {1, 2, 3}) {
        input << value;
        drain();
    }
    EXPECT_EQ(result, 9);
}

// A void winner in a mixed variadic race produces the explicit monostate alternative.
TEST_F(compose_extra_fixture, mixed_variadic_or_reports_void_winner) {
    ace::bus<int> first, middle, last;
    bool observed_void = false;
    auto run = [&]() -> ace::task {
        auto value = co_await (first.pull() or wait_for_input(middle) or last.pull());
        observed_void = std::holds_alternative<std::monostate>(value);
    };
    runner.attach(run());
    drain();
    middle << 1;
    drain();
    EXPECT_TRUE(observed_void);
}


struct immovable_pipe_input : ace::core::traits::future_traits<immovable_pipe_input> {
    IMPORT_FUTURE_ENV(immovable_pipe_input)
    immovable_pipe_input() = default;
    immovable_pipe_input(const immovable_pipe_input&) = delete;
    immovable_pipe_input(immovable_pipe_input&&) = delete;
    bool await_ready() override { return true; }
    bool await_suspend(auto) { return false; }
    int await_resume() { return 41; }
};

// A directly awaited immovable temporary remains alive through its full expression.
TEST_F(compose_extra_fixture, pipe_borrows_immovable_temporary) {
    int result = 0;
    auto run = [&]() -> ace::task {
        result = co_await (immovable_pipe_input{} >> rvalue_responder{});
    };
    runner.attach(run());
    drain();
    EXPECT_EQ(result, 42);
}

// A callable returning async retains the nested async result for a second await.
TEST_F(compose_extra_fixture, pipe_callable_keeps_nested_async_result) {
    ace::bus<int> input;
    int result = 0;
    auto run = [&]() -> ace::task {
        auto nested = co_await (input.pull() >> [](int value) { return increment_pipe_async(value); });
        static_assert(std::same_as<decltype(nested), ace::async<int>>);
        result = co_await nested;
    };
    runner.attach(run());
    drain();
    input << 41;
    drain();
    EXPECT_EQ(result, 42);
}

struct pipe_lifetime_token {
    int& destroyed;
    ~pipe_lifetime_token() { ++destroyed; }
};

// Canceling while the sender is suspended destroys the owned responder exactly once.
TEST_F(compose_extra_fixture, pipe_cancellation_releases_owned_responder) {
    ace::bus<int> input;
    int destroyed = 0;
    bool called = false;
    auto run = [&]() -> ace::task {
        auto operation = input.pull() >> [token = std::make_unique<pipe_lifetime_token>(destroyed), &called](int) {
            called = true;
        };
        co_await operation;
    };
    auto task = run();
    auto state = task.observe();
    runner.attach(std::move(task));
    drain();
    state.cancel();
    drain();
    EXPECT_EQ(destroyed, 1);
    EXPECT_FALSE(called);
}

struct suspended_pipe_context {
    ace::bus<int>& gate;
    int& destroyed;
};

ace::async<int> suspended_pipe_responder(suspended_pipe_context* context) {
    pipe_lifetime_token token{context->destroyed};
    co_return co_await context->gate.pull();
}

// Canceling an asynchronous responder releases its frame and suspended registration.
TEST_F(compose_extra_fixture, pipe_cancellation_releases_suspended_responder) {
    ace::bus<suspended_pipe_context*> input;
    ace::bus<int> gate;
    int destroyed = 0;
    suspended_pipe_context context{gate, destroyed};
    bool completed = false;
    auto run = [&]() -> ace::task {
        (void)co_await (input.pull() >> suspended_pipe_responder);
        completed = true;
    };
    auto task = run();
    auto state = task.observe();
    runner.attach(std::move(task));
    drain();
    input << &context;
    drain();
    EXPECT_EQ(destroyed, 0);
    state.cancel();
    drain();
    EXPECT_EQ(destroyed, 1);
    EXPECT_FALSE(completed);
}

ace::async<int> failing_composed_child(ace::bus<int>& gate, bool suspended) {
    if (suspended) (void)co_await gate.pull();
    throw std::runtime_error("composed child failure");
    co_return 42;
}

// Exceptions from coroutine bodies reach composition callers and detach parked siblings.
TEST_F(compose_extra_fixture, nested_coroutine_failure_reaches_composition_caller) {
    for (bool suspended : {false, true}) {
        for (int mode = 0; mode < 4; ++mode) {
            SCOPED_TRACE(suspended);
            SCOPED_TRACE(mode);
            ace::bus<int> gate, first, second;
            int caught = 0;
            bool normal_return = false;
            bool continued = false;
            auto operation = [&]() -> ace::task {
                try {
                    if (mode == 0)
                        (void)co_await (failing_composed_child(gate, suspended) and first.pull());
                    if (mode == 1)
                        (void)co_await (failing_composed_child(gate, suspended) or first.pull());
                    if (mode == 2)
                        (void)co_await (failing_composed_child(gate, suspended) and first.pull() and second.pull());
                    if (mode == 3)
                        (void)co_await (failing_composed_child(gate, suspended) or first.pull() or second.pull());
                    normal_return = true;
                } catch (const std::runtime_error& error) {
                    EXPECT_STREQ("composed child failure", error.what());
                    ++caught;
                }
                continued = true;
            };
            auto parent = operation();
            auto state = parent.observe();
            runner.attach(std::move(parent));
            drain();
            if (suspended) {
                EXPECT_EQ(0, caught);
                gate << 9;
                drain();
            }
            EXPECT_EQ(1, caught);
            EXPECT_FALSE(normal_return);
            EXPECT_TRUE(continued);
            EXPECT_TRUE(state.finished());
            // Cancel a stranded caller before destroying its channels if this regression fails.
            if (not state.done()) state.cancel();
            drain();
            first << 17;
            second << 23;
            drain();
            EXPECT_FALSE(first.empty());
            EXPECT_FALSE(second.empty());
            EXPECT_EQ(1, caught);
        }
    }
}

// A coroutine failure in a pipe reaches its caller without invoking the downstream callable.
TEST_F(compose_extra_fixture, nested_coroutine_failure_skips_pipe_callable) {
    for (bool suspended : {false, true}) {
        SCOPED_TRACE(suspended);
        ace::bus<int> gate;
        int caught = 0;
        int calls = 0;
        bool continued = false;
        auto operation = [&]() -> ace::task {
            try {
                (void)co_await (failing_composed_child(gate, suspended) >> [&](int value) {
                    ++calls;
                    return value + 1;
                });
            } catch (const std::runtime_error& error) {
                EXPECT_STREQ("composed child failure", error.what());
                ++caught;
            }
            continued = true;
        };
        auto parent = operation();
        auto state = parent.observe();
        runner.attach(std::move(parent));
        drain();
        if (suspended) {
            gate << 9;
            drain();
        }
        EXPECT_EQ(1, caught);
        EXPECT_EQ(0, calls);
        EXPECT_TRUE(continued);
        EXPECT_TRUE(state.finished());
        if (not state.done()) state.cancel();
        drain();
    }
}

} // namespace
