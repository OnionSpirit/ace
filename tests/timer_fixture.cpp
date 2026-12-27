#include "allocation_failure.h"

#include <chrono>
#include <cstddef>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "environment.h"

#include <ace/console.h>
#include <ace/core/tools/lifetime.h>
#include <ace/futures/timeout.h>
#include <ace/services/clock.h>
#include "../benchmarks/timers_ace.h"

using namespace std::chrono_literals;
namespace tool = ace::core::tools;

namespace {

struct timer_fixture : base_fixture {
    struct relative_observation {
        int  id {};
        long requested_us {};
        long elapsed_us {};
    };

    struct absolute_observation {
        int id {};
        ace::services::timepoint_t deadline {};
        std::chrono::steady_clock::time_point woke_at {};
    };

    template <typename Rep, typename Period>
    static ace::task observe_timeout(
        int id,
        std::chrono::duration<Rep, Period> dur,
        ace::bus<relative_observation>& ch)
    {
        const auto start = std::chrono::steady_clock::now();
        co_await ace::timeout(dur);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        ch << relative_observation {
            id,
            std::chrono::duration_cast<std::chrono::microseconds>(dur).count(),
            std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()
        };
        co_return;
    }

    // Per-ID bounds catch early wakes that other tasks' scheduler delays could mask.
    static void check_timeouts(const std::vector<long>& expected,
                               const std::vector<relative_observation>& res) {
        ASSERT_EQ(expected.size(), res.size());
        std::vector<bool> seen(expected.size(), false);
        for (const auto& observation : res) {
            SCOPED_TRACE(observation.id);
            ASSERT_GE(observation.id, 0);
            ASSERT_LT(static_cast<std::size_t>(observation.id), expected.size());
            EXPECT_FALSE(seen[observation.id]);
            seen[observation.id] = true;
            // Derive the lower bound from the input, not the coroutine's reported duration.
            const auto requested_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::milliseconds(expected[observation.id])).count();
            EXPECT_EQ(requested_us, observation.requested_us);
            EXPECT_GE(observation.elapsed_us, requested_us);
        }
        for (std::size_t id = 0; id < expected.size(); ++id)
            EXPECT_TRUE(seen[id]) << "Missing timer ID " << id;
        // Scheduler delays have no hard upper bound; Meson's process timeout catches hangs.
    }

    template <typename Rep, typename Period>
    ace::task timer_waiter(std::chrono::duration<Rep, Period> dur,
                           ace::bus<int>& ch) {
        const auto start = std::chrono::steady_clock::now();
        co_await ace::timeout(dur);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        ch << static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
        co_return;
    }

    static ace::task observe_expire(
        int id,
        ace::services::timepoint_t deadline,
        ace::bus<absolute_observation>& ch)
    {
        co_await ace::expire(deadline);
        ch << absolute_observation {id, deadline, std::chrono::steady_clock::now()};
        co_return;
    }

    static ace::task blocking_registration_timeout(ace::bus<relative_observation>& result) {
        // Blocking before registration ensures the timeout deadline is derived
        // from the actual subscribe point rather than an older cached timestamp.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        co_await observe_timeout(0, std::chrono::milliseconds(10), result);
    }

    static ace::task register_while_release_budget_is_exhausted(
        ace::bus<relative_observation>& result)
    {
        co_await ace::timeout(std::chrono::milliseconds(10));
        co_await observe_timeout(0, std::chrono::milliseconds(10), result);
    }

    static ace::task delayed_absolute_race(ace::bus<int>& result) {
        const auto deadline = std::chrono::ceil<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() + std::chrono::milliseconds(10));
        auto absolute = ace::expire(deadline);

        // The absolute deadline is in the past before co_await. Converting it
        // to a relative delay at construction would let the 5 ms branch win.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        int winner = co_await (absolute or ace::timeout(std::chrono::milliseconds(5)));
        result << winner;
    }

    static ace::task timer_or_timer() {
        auto long_timeout = ace::timeout(10s);
        co_await (long_timeout or ace::timeout(100ms));
        co_return;
    }

    static ace::task timer_and_timer() {
        auto long_timeout = ace::timeout(100ms);
        co_await (long_timeout and ace::timeout(10ms));
        co_return;
    }

    static ace::promise<int> wait_timer() {
        const auto wd = tool::lifetime("some_promise");
        ace::println("some_promise working...");
        co_await ace::timeout(5ms);
        ace::println("{} finished", wd.mark());
        co_return 1;
    }

    static ace::task or_with_async() {
        auto res = co_await (wait_timer() or ace::timeout(1ms));
        if (not res)
            ace::println("timeout of promise");
    }

    static ace::task timeout_zero_worker(ace::bus<int>& result) {
        co_await ace::timeout(std::chrono::milliseconds(0));
        result << 1;
        co_return;
    }

    static ace::task timeout_short_worker(
        std::chrono::steady_clock::time_point start,
        ace::bus<int>& result) {
        co_await ace::timeout(std::chrono::milliseconds(10));
        const auto elapsed = std::chrono::steady_clock::now() - start;
        result << static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
        );
        co_return;
    }

    static ace::task concurrent_timer_worker(int idx, ace::bus<int>& result) {
        co_await ace::timeout(std::chrono::milliseconds(idx));
        result << idx;
        co_return;
    }

    static ace::task catch_deadline_overflow(bool& caught, bool& continued) {
        try {
            co_await ace::timeout(ace::services::duration_t::max());
        } catch (const std::overflow_error&) {
            caught = true;
        }
        co_await ace::timeout(1ms);
        continued = true;
    }

    static ace::task race_large_relative_duration(int& winner) {
        // This duration fits the wheel's millisecond timeline but cannot be
        // converted to the steady clock's nanosecond representation.
        const auto duration = ace::services::duration_t {1LL << 50};
        winner = co_await (ace::timeout(duration) or ace::timeout(1ms));
    }

    static ace::task race_absolute_deadline(ace::services::timepoint_t expires, int& winner) {
        winner = co_await (ace::expire(expires) or ace::timeout(1ms));
    }

    void TearDown() override {
        ace::cfg::g_config._runners_amount = 1;
        ace::reload();
    }

    ace::bus<int> _int_channel {};
};

// Cancellation needs two neighbours and the storage owner, with no fourth pointer per wait.
TEST_F(timer_fixture, timer_queue_keeps_compact_records) {
    using namespace ace::services;
    // The slot also stays small when a wheel has thousands of empty buckets.
    EXPECT_LE(sizeof(timer_node), sizeof(timer_record) + 3 * sizeof(void*));
    EXPECT_LE(sizeof(time_slot), 3 * sizeof(void*));
}

// Moving a timer queue repairs both ends even after the original queue has gone away.
TEST_F(timer_fixture, timer_queue_move_preserves_cancellation) {
    using namespace ace::services;
    using queue_type = tool::queue<timer_record>;
    tool::slab_mempool<timer_record> pool;
    std::optional<queue_type> moved;
    timer_node* nodes[4]{};
    {
        queue_type source(pool);
        queue_type empty(std::move(source));
        ASSERT_TRUE(empty.empty());
        ASSERT_TRUE(source.empty());
        for (auto& node : nodes) node = source.enqueue(timer_record{});
        moved.emplace(std::move(source));
        // Using the source again must not splice a new timer into the moved queue.
        auto* other = source.enqueue(timer_record{});
        EXPECT_TRUE(other->remove());
        EXPECT_EQ(nullptr, source.first());
    }
    ASSERT_TRUE(nodes[1]->remove());
    EXPECT_FALSE(nodes[1]->remove());
    ASSERT_TRUE(nodes[3]->remove());
    ASSERT_TRUE(nodes[0]->remove());
    ASSERT_EQ(nodes[2], moved->first());
    ASSERT_TRUE(nodes[2]->remove());
    EXPECT_TRUE(moved->empty());
    EXPECT_EQ(nullptr, moved->first());
}

// A moved timer returns to its own slab, while a caller-owned node never joins a free list.
TEST_F(timer_fixture, timer_queue_returns_detached_storage_to_its_owner) {
    using namespace ace::services;
    tool::slab_mempool<timer_record> a, b;
    timer_node external{};
    tool::queue<timer_record> source(a), destination(b);
    auto* held = source.enqueue(timer_record{});
    auto* local = destination.enqueue(timer_record{});
    auto&& detached = source.pop();
    ASSERT_FALSE(detached.remove());
    // A detached node still pins its slab until its new queue releases it.
    ASSERT_NE(held, source.enqueue(timer_record{}));
    destination.enqueue(std::move(detached));
    external.construct(timer_record{});
    destination.enqueue(std::move(external));
    ASSERT_TRUE(held->remove());
    EXPECT_EQ(held, source.enqueue(timer_record{}));
    ASSERT_TRUE(external.remove());
    EXPECT_FALSE(external.remove());
    auto* next = destination.enqueue(timer_record{});
    EXPECT_NE(local, next);
    EXPECT_NE(&external, next);
    EXPECT_EQ(local, destination.first());
    // The caller can construct a fresh payload in the same storage and lend it to another queue.
    external.construct(timer_record{});
    EXPECT_EQ(&external, source.enqueue(std::move(external)));
    EXPECT_TRUE(external.remove());
    EXPECT_FALSE(external.remove());
}

// Verifies invalid tick durations fail before constructing an unusable hierarchy.
TEST_F(timer_fixture, wheel_rejects_nonpositive_and_submillisecond_ticks) {
    using wheel = ace::services::hierarchical_time_wheel;
    EXPECT_THROW(wheel(0ms, 256), std::invalid_argument);
    EXPECT_THROW(wheel(-1ms, 256), std::invalid_argument);
    EXPECT_THROW(wheel(500us, 256), std::invalid_argument);
    EXPECT_THROW(wheel(-500us, 256), std::invalid_argument);
}

// Verifies duration conversion rejects non-finite and out-of-range millisecond counts.
TEST_F(timer_fixture, wheel_rejects_unrepresentable_ticks) {
    using wheel = ace::services::hierarchical_time_wheel;
    using floating_ms = std::chrono::duration<double, std::milli>;
    EXPECT_THROW(wheel(std::chrono::seconds::max(), 256), std::invalid_argument);
    EXPECT_THROW(wheel(floating_ms(std::numeric_limits<double>::infinity()), 256),
                 std::invalid_argument);
    EXPECT_THROW(wheel(floating_ms(std::numeric_limits<double>::quiet_NaN()), 256),
                 std::invalid_argument);
}

// Verifies the slot count cannot produce an invalid logarithm or overflowing bit_ceil.
TEST_F(timer_fixture, wheel_rejects_invalid_slot_counts) {
    using wheel = ace::services::hierarchical_time_wheel;
    EXPECT_THROW(wheel(1ms, 0), std::invalid_argument);
    EXPECT_THROW(wheel(1ms, 1), std::invalid_argument);
    EXPECT_THROW(wheel(1ms, std::numeric_limits<std::size_t>::max()),
                 std::invalid_argument);
}

// Verifies second and microsecond tick units produce usable wheels without arithmetic overflow.
TEST_F(timer_fixture, wheel_normalizes_valid_duration_units) {
    for (const auto tick : {1000ms, 1ms}) {
        SCOPED_TRACE(tick.count());
        ace::services::hierarchical_time_wheel wheel(tick, 3);
        EXPECT_EQ(0u, wheel.advance(std::chrono::steady_clock::now() + tick * 2));
        EXPECT_TRUE(wheel.empty());
    }
    // These have the same normalized values as above, but different count() units.
    EXPECT_NO_THROW((ace::services::hierarchical_time_wheel(1s, 3)));
    EXPECT_NO_THROW((ace::services::hierarchical_time_wheel(1000us, 3)));
}

// Verifies a representable tick can construct a hierarchy even if one round exceeds duration_t.
TEST_F(timer_fixture, wheel_accepts_maximum_tick) {
    ace::services::hierarchical_time_wheel wheel(ace::services::duration_t::max(), 256);
    // No full tick has elapsed, so this must not index a missing finest level.
    EXPECT_EQ(0u, wheel.advance(std::chrono::steady_clock::now()));
    EXPECT_TRUE(wheel.empty());
}

// Verifies direct wheel-level construction enforces the same safe configuration contract.
TEST_F(timer_fixture, wheel_level_validates_configuration) {
    using level = ace::services::time_wheel;
    int budget = 10;
    EXPECT_THROW(level(0ms, 256, &budget, nullptr), std::invalid_argument);
    EXPECT_THROW(level(500us, 256, &budget, nullptr), std::invalid_argument);
    EXPECT_THROW(level(1ms, 0, &budget, nullptr), std::invalid_argument);
    EXPECT_THROW(level(1ms, 1, &budget, nullptr), std::invalid_argument);
    EXPECT_THROW(level(1ms, std::numeric_limits<std::size_t>::max(), &budget, nullptr),
                 std::invalid_argument);
    level valid(1s, 3, &budget, nullptr);
    EXPECT_EQ(2u, valid.advance(2000ms));
}

// Verifies an unrepresentable relative deadline reports overflow and permits a later timeout.
TEST_F(timer_fixture, timeout_deadline_overflow_rethrows_and_allows_retry) {
    bool caught = false;
    bool continued = false;
    ace::schedule(catch_deadline_overflow(caught, continued));
    ace::run();
    EXPECT_TRUE(caught);
    EXPECT_TRUE(continued);
    // Failed registration must not leave a phantom timer after the retry.
    EXPECT_TRUE(ace::empty());
}

// Verifies a relative duration beyond steady_clock's native range remains pending until canceled.
TEST_F(timer_fixture, timeout_beyond_native_clock_range_can_be_canceled) {
    int winner = -1;
    ace::schedule(race_large_relative_duration(winner));
    ace::run();
    EXPECT_EQ(1, winner);
    EXPECT_TRUE(ace::empty());
}

// Verifies the maximum millisecond deadline stays pending and can be canceled without conversion overflow.
TEST_F(timer_fixture, expire_maximum_deadline_can_be_canceled) {
    int winner = -1;
    ace::schedule(race_absolute_deadline(ace::services::timepoint_t::max(), winner));
    ace::run();
    EXPECT_EQ(1, winner);
    EXPECT_TRUE(ace::empty());
}

// Verifies the minimum millisecond deadline is immediately due without conversion overflow.
TEST_F(timer_fixture, expire_minimum_deadline_is_immediate) {
    int winner = -1;
    ace::schedule(race_absolute_deadline(ace::services::timepoint_t::min(), winner));
    ace::run();
    EXPECT_EQ(0, winner);
    EXPECT_TRUE(ace::empty());
}

// Verifies that an or-composition completes when its shorter timer expires.
TEST_F(timer_fixture, do_or_await_test) {
    const auto start_time = std::chrono::steady_clock::now();
    ace::schedule(timer_or_timer());
    ace::run();
    ASSERT_TRUE(ace::empty());
    const auto ms_time = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start_time).count();
    EXPECT_GE(ms_time, 100);
    // The upper bound detects an or-composition that waits for the ten-second branch.
    EXPECT_LT(ms_time, 500);
}

// Verifies that a promise can race a timeout without leaving runner work behind.
TEST_F(timer_fixture, do_or_with_promise_tests) {
    ace::schedule(or_with_async());
    ace::run();
    ASSERT_TRUE(ace::empty());
}

// Verifies that an and-composition waits for its longer timer.
TEST_F(timer_fixture, do_and_await_test) {
    const auto start_time = std::chrono::steady_clock::now();
    ace::schedule(timer_and_timer());
    ace::run();
    ASSERT_TRUE(ace::empty());
    const auto ms_time = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start_time).count();
    // The clock contract forbids completion before the longer branch's deadline.
    EXPECT_GE(ms_time, 100);
}

// Verifies every requested timeout completes exactly once and never before its duration.
TEST_F(timer_fixture, do_timer_on_runner_test) {
    using namespace std::chrono_literals;
    const std::vector<long> expected {
        501, 495, 450, 401, 395, 350, 300, 256, 250, 200, 150, 100, 50, 10, 0
    };
    ace::bus<relative_observation> observations;
    for (std::size_t id = 0; id < expected.size(); ++id)
        ace::schedule(observe_timeout(
            static_cast<int>(id), std::chrono::milliseconds(expected[id]), observations));
    ace::run();
    ASSERT_TRUE(ace::empty());

    auto res = fetch(observations);
    check_timeouts(expected, res);
}

// Verifies that every absolute deadline is delivered by expire().
TEST_F(timer_fixture, do_expire_on_runner_test) {
    using namespace std::chrono_literals;
    const auto now = std::chrono::ceil<std::chrono::milliseconds>(
        std::chrono::steady_clock::now());
    std::vector<ace::services::timepoint_t> expected;
    ace::bus<absolute_observation> observations;
    for (long d : {501l, 495l, 450l, 401l, 395l, 350l, 300l, 256l,
                   250l, 200l, 150l, 100l, 50l, 10l, 0l}) {
        expected.push_back(now + std::chrono::milliseconds(d));
        ace::schedule(observe_expire(
            static_cast<int>(expected.size() - 1), expected.back(), observations));
    }
    ace::run();
    ASSERT_TRUE(ace::empty());

    auto res = fetch(observations);
    ASSERT_EQ(expected.size(), res.size());
    for (const auto& observation : res) {
        ASSERT_GE(observation.id, 0);
        ASSERT_LT(static_cast<std::size_t>(observation.id), expected.size());
        EXPECT_EQ(expected[observation.id], observation.deadline);
        // The precise wake timestamp is compared directly with the requested
        // absolute deadline, so publishing the input cannot make this pass.
        EXPECT_GE(observation.woke_at, observation.deadline);
    }
}

// Verify each of 1100 timers fires once, at or after its own deadline, across four runners.
TEST_F(timer_fixture, do_timer_on_runner_parallel_test) {
    ace::cfg::g_config._runners_amount = 4;
    ASSERT_TRUE(ace::reload());
    constexpr int sets = 110;
    constexpr int longest_ms = 500;
    constexpr int step_ms = 50;
    std::vector<long> expected;
    ace::bus<relative_observation> observations;
    for (int i = 0; i < sets; ++i) {
        for (int ms = step_ms; ms <= longest_ms; ms += step_ms) {
            const auto id = static_cast<int>(expected.size());
            expected.push_back(ms);
            ace::schedule(observe_timeout(id, std::chrono::milliseconds(ms), observations));
        }
    }

    const auto start = std::chrono::steady_clock::now();
    ace::run();
    EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(longest_ms));
    ASSERT_TRUE(ace::empty());
    // On-time wakes may be indistinguishable from their requested duration at
    // millisecond precision. Require no early wake instead of mandatory delay.
    check_timeouts(expected, fetch(observations));
}

// Verifies that a zero-duration timeout completes promptly and publishes its result.
TEST_F(timer_fixture, timeout_zero) {
    const auto start = std::chrono::steady_clock::now();
    ace::schedule(timeout_zero_worker(_int_channel));
    ace::run();
    EXPECT_TRUE(ace::empty());
    const auto elapsed = std::chrono::steady_clock::now() - start;
    auto res = fetch(_int_channel);
    ASSERT_EQ(1u, res.size());
    EXPECT_EQ(1, res[0]);
    // This broad limit catches a stranded zero timer without depending on host load.
    EXPECT_LT(
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 500);
}

// Non-positive delays still yield, but do not require a clock service or a wheel allocation.
TEST_F(timer_fixture, immediate_timeouts_yield_without_starting_clock) {
    std::vector<int> order;
    bool failed = false;
    auto immediate = [&]() -> ace::task {
        order.push_back(1);
        try {
            co_await ace::timeout(0ms);
            order.push_back(3);
            co_await ace::timeout(-1ms);
            order.push_back(4);
        } catch (const std::bad_alloc&) {
            failed = true;
        }
    };
    auto marker = [&]() -> ace::task {
        order.push_back(2);
        co_return;
    };
    // Both tasks are queued before run(). A ready (non-suspending) await
    // would execute marker 3 before marker 2 and break cooperative yielding.
    const service_failure_scope<ace::services::clock> no_clock;
    ace::schedule(immediate());
    ace::schedule(marker());
    ace::run();
    EXPECT_FALSE(failed);
    EXPECT_EQ((std::vector<int>{1, 2, 3, 4}), order);
    EXPECT_TRUE(ace::empty());
}

// An eager child can reach a zero wait before its parent enters the await protocol.
TEST_F(timer_fixture, eager_immediate_timeout_keeps_a_scheduling_turn) {
    std::vector<int> order;
    auto child = [&]() -> ace::promise<void> {
        order.push_back(1);
        co_await ace::timeout(0ms);
        order.push_back(3);
    };
    auto parent = [&]() -> ace::task {
        auto waiting = child();
        co_await std::move(waiting);
        order.push_back(4);
    };
    auto marker = [&]() -> ace::task {
        order.push_back(2);
        co_return;
    };
    ace::schedule(parent());
    ace::schedule(marker());
    ace::run();
    // The parent's first readiness check must not consume the child's pending yield.
    EXPECT_EQ((std::vector<int>{1, 2, 3, 4}), order);
    EXPECT_TRUE(ace::empty());
}

// A manual first resume can leave a lazy child in the same position as an eager child.
TEST_F(timer_fixture, started_immediate_timeout_keeps_a_scheduling_turn) {
    std::vector<int> order;
    auto child = [&]() -> ace::task {
        order.push_back(1);
        co_await ace::timeout(0ms);
        order.push_back(3);
    };
    auto parent = [&]() -> ace::task {
        auto waiting = child();
        waiting.awake();
        co_await std::move(waiting);
        order.push_back(4);
    };
    auto marker = [&]() -> ace::task {
        order.push_back(2);
        co_return;
    };
    ace::schedule(parent());
    ace::schedule(marker());
    ace::run();
    // Running on a dispatcher thread does not imply the child owns a queue node.
    EXPECT_EQ((std::vector<int>{1, 2, 3, 4}), order);
    EXPECT_TRUE(ace::empty());
}

// Verifies that a short timeout completes within the clock's accepted tolerance.
TEST_F(timer_fixture, timeout_short) {
    const auto start = std::chrono::steady_clock::now();
    ace::schedule(timeout_short_worker(start, _int_channel));
    ace::run();
    EXPECT_TRUE(ace::empty());
    auto res = fetch(_int_channel);
    ASSERT_EQ(1u, res.size());
    EXPECT_GE(res[0], 10);
    // The generous upper bound detects a stuck timer while tolerating loaded CI hosts.
    EXPECT_LT(res[0], 500);
}

// Verifies that a timestamp sampled before blocking user code cannot shorten a later timeout.
TEST_F(timer_fixture, timeout_uses_registration_timestamp) {
    ace::bus<relative_observation> observations;
    ace::schedule(blocking_registration_timeout(observations));
    ace::run();
    ASSERT_TRUE(ace::empty());

    const auto res = fetch(observations);
    ASSERT_EQ(1u, res.size());
    EXPECT_GE(res[0].elapsed_us, res[0].requested_us);
}

// Verifies that a lagging wheel cursor cannot shorten a newly registered timeout.
TEST_F(timer_fixture, timeout_while_release_budget_is_exhausted) {
    ace::bus<relative_observation> observations;
    ace::bus<int> bulk_results;
    ace::schedule(register_while_release_budget_is_exhausted(observations));
    for (int i = 0; i < 1100; ++i)
        ace::schedule(timer_waiter(std::chrono::milliseconds(10), bulk_results));

    ace::run();
    ASSERT_TRUE(ace::empty());
    ASSERT_EQ(1100u, fetch(bulk_results).size());
    const auto result = fetch(observations);
    ASSERT_EQ(1u, result.size());
    // The fresh registration timestamp, rather than a lagging release cursor,
    // defines the lower bound for the newly created timeout.
    EXPECT_GE(result[0].elapsed_us, result[0].requested_us);
}

// Verifies that a positive sub-millisecond timeout rounds up instead of becoming immediate.
TEST_F(timer_fixture, timeout_positive_submillisecond_never_completes_early) {
    ace::bus<relative_observation> observations;
    ace::schedule(observe_timeout(0, std::chrono::microseconds(500), observations));
    ace::run();
    ASSERT_TRUE(ace::empty());

    const auto res = fetch(observations);
    ASSERT_EQ(1u, res.size());
    EXPECT_GE(res[0].elapsed_us, 500);
}

// Verifies that expire preserves an absolute deadline across delayed co_await.
TEST_F(timer_fixture, expire_past_deadline_beats_new_relative_timeout) {
    ace::bus<int> result;
    ace::schedule(delayed_absolute_race(result));
    ace::run();
    ASSERT_TRUE(ace::empty());

    const auto res = fetch(result);
    ASSERT_EQ(1u, res.size());
    EXPECT_EQ(0, res[0]);
}

// Verifies that twenty concurrent timeouts all publish exactly one completion.
TEST_F(timer_fixture, timeout_multiple_concurrent) {
    constexpr int timer_count = 20;
    ace::bus<int> result;
    for (int idx = 0; idx < timer_count; ++idx)
        ace::schedule(concurrent_timer_worker(idx, result));
    ace::run();
    EXPECT_TRUE(ace::empty());
    auto res = fetch(result);
    // Cardinality detects both lost wakeups and duplicate timer delivery.
    EXPECT_EQ(static_cast<std::size_t>(timer_count), res.size());
}

} // namespace


namespace {

struct exhausted_timer_pool {
    slab_failure_scope failure {slab_failure_scope::allocation};
    std::vector<ace::services::timer_node*> held;
    exhausted_timer_pool() {
        auto& pool = ace::services::timer_record::_timer_mempool;
        try {
            // Consume existing capacity as earlier shuffled tests may have grown it.
            while (true) held.push_back(pool.alloc());
        } catch (const std::bad_alloc&) {}
    }
    ~exhausted_timer_pool() {
        for (auto* node : held)
            ace::services::timer_record::_timer_mempool.free(node);
    }
};

ace::task catch_timer_failure(bool absolute, bool& caught, bool& continued) {
    try {
        if (absolute)
            co_await ace::expire(ace::services::ceil_to_tick(std::chrono::steady_clock::now() + 10ms));
        else
            co_await ace::timeout(10ms);
    } catch (const std::bad_alloc&) {
        caught = true;
    }
    continued = true;
}

ace::task successful_timer(bool& completed) {
    co_await ace::timeout(1ms);
    completed = true;
}

ace::task uncaught_timer_failure(bool& destroyed) {
    struct cleanup { bool& flag; ~cleanup() { flag = true; } } guard {destroyed};
    co_await ace::timeout(10ms);
}

} // namespace

// The cancellation benchmark must observe a failed clock start before canceling its only task.
TEST_F(timer_fixture, cancellation_batch_rejects_clock_start_failure) {
    paired::timers::churn results(1);
    paired::timers::cancel_batch runtime(1);
    results.reset();
    {
        const service_failure_scope<ace::services::clock> failure;
        runtime.run(results);
    }

    // Both counters look successful even if the cancellation marker masked the exception.
    EXPECT_EQ(results.started, 1);
    EXPECT_EQ(results.retired.front(), 1);
    EXPECT_TRUE(results.failed);
    EXPECT_FALSE(results.valid());
    EXPECT_TRUE(ace::empty());
    results.reset();
    runtime.run(results);
    EXPECT_TRUE(results.valid());
}

// An insertion failure on the final wait must invalidate the entire 128-timer benchmark batch.
TEST_F(timer_fixture, cancellation_batch_rejects_last_insertion_failure) {
    constexpr int count = 128;
    paired::timers::churn results(count);
    paired::timers::cancel_batch runtime(count);
    results.reset();
    runtime.run(results);
    ASSERT_TRUE(results.valid());

    results.reset();
    {
        exhausted_timer_pool failure;
        // The warmup left at least one full batch of slots. Return exactly
        // count - 1 so only the last insertion has to grow the disabled pool.
        ASSERT_GE(failure.held.size(), static_cast<std::size_t>(count));
        for (int i = 1; i < count; ++i) {
            ace::services::timer_record::_timer_mempool.free(failure.held.back());
            failure.held.pop_back();
        }
        runtime.run(results);
    }
    EXPECT_EQ(results.started, count);
    EXPECT_EQ(results.retired, std::vector<int>(count, 1));
    EXPECT_TRUE(results.failed);
    EXPECT_FALSE(results.valid());
    EXPECT_TRUE(ace::empty());
    results.reset();
    runtime.run(results);
    EXPECT_TRUE(results.valid());
}

// Verifies timeout service allocation failure is catchable in the awaiting coroutine.
TEST_F(timer_fixture, service_allocation_failure_rethrows_at_await) {
    bool caught = false;
    bool continued = false;
    {
        const service_failure_scope<ace::services::clock> failure;
        ace::schedule(catch_timer_failure(false, caught, continued));
        ace::run();
    }
    EXPECT_TRUE(caught);
    EXPECT_TRUE(continued);
    bool completed = false;
    ace::schedule(successful_timer(completed));
    ace::run();
    EXPECT_TRUE(completed);
}

// Verifies relative and absolute insertion failures retain no phantom timer count.
TEST_F(timer_fixture, timer_allocation_failure_rolls_back_count_and_allows_retry) {
    for (const bool absolute : {false, true}) {
        bool caught = false;
        bool continued = false;
        {
            const exhausted_timer_pool failure;
            ace::schedule(catch_timer_failure(absolute, caught, continued));
            ace::run();
        }
        EXPECT_TRUE(caught);
        EXPECT_TRUE(continued);
        // Quiescence proves the clock stopped after the failed insertion.
        EXPECT_TRUE(ace::empty());
    }
    bool completed = false;
    ace::schedule(successful_timer(completed));
    ace::run();
    EXPECT_TRUE(completed);
}

// Verifies an uncaught registration error follows coroutine failure and destroys its frame.
TEST_F(timer_fixture, uncaught_registration_failure_cleans_up_task) {
    bool destroyed = false;
    const service_failure_scope<ace::services::clock> failure;
    ace::schedule(uncaught_timer_failure(destroyed));
    ace::run();
    EXPECT_TRUE(destroyed);
    EXPECT_TRUE(ace::empty());
}

#include <ace/futures/spawn.h>
#include <ace/futures/get_runner.h>

namespace {
ace::task timer_boundary_child(ace::bus<int>& ready, std::chrono::milliseconds delay,
                              int& completions, int& destructions, bool& same_runner) {
    auto* registered_runner = co_await ace::get_runner{};
    struct lifetime {
        int& count;
        ace::core::runner* registered_runner;
        bool& same_runner;
        ~lifetime() {
            // Observe the child frame's release thread, including cancellation.
            ace::core::runner* released_runner = ace::core::runner::get();
            same_runner = registered_runner != nullptr and registered_runner == released_runner;
            ++count;
        }
    } guard{destructions, registered_runner, same_runner};
    ready << 1;
    co_await ace::timeout(delay);
    ++completions;
}

ace::task cancel_at_boundary(ace::bus<int>& ready, bool after, int& completions,
                             int& destructions, bool& joined, bool& same_runner) {
    auto child = co_await ace::spawn(timer_boundary_child(
        ready, after ? 1ms : 30s, completions, destructions, same_runner));
    // On one runner the child reaches its timer suspension before this pull returns.
    static_cast<void>(co_await ready.pull());
    if (after) {
        while (not child.done()) co_await ace::suspend{};
    }
    child.cancel();
    joined = co_await child.join();
}

// Verifies a negative duration wins against a positive timer without wrapping to a distant deadline.
TEST_F(timer_fixture, timeout_negative) {
    auto run_race = [](int& winner) -> ace::task {
        winner = co_await (ace::timeout(-1ms) or ace::timeout(1s));
    };
    int winner = -1;
    ace::schedule(run_race(winner));
    ace::run();
    EXPECT_EQ(0, winner);
    EXPECT_TRUE(ace::empty());
}

// Equal operand types must retain distinct winner indices and cancel all remaining timers.
TEST_F(timer_fixture, timeout_race_reports_each_position) {
    auto race = [](int target, int& winner) -> ace::task {
        const auto delay = [target](int index) { return index == target ? 1ms : 1min; };
        winner = co_await (ace::timeout(delay(0)) or ace::timeout(delay(1))
                           or ace::timeout(delay(2)) or ace::timeout(delay(3)));
    };
    for (int target = 0; target < 4; ++target) {
        int winner = -1;
        ace::schedule(race(target, winner));
        ace::run();
        EXPECT_EQ(target, winner);
        // A leaked losing observer would keep the clock service alive beyond the winning wait.
        EXPECT_TRUE(ace::empty());
    }
}

// Verifies a registered timer is canceled, cleaned up and joined on the original runner.
TEST_F(timer_fixture, timeout_cancel_before_clock) {
    ace::bus<int> ready;
    int completions = 0, destructions = 0;
    bool joined = true, same_runner = false;
    ace::schedule(cancel_at_boundary(ready, false, completions, destructions, joined, same_runner));
    ace::run();
    EXPECT_FALSE(joined);
    EXPECT_TRUE(same_runner);
    EXPECT_EQ(0, completions);
    EXPECT_EQ(1, destructions);
    EXPECT_TRUE(ace::empty());
}

// Verifies cancellation releases a registered child's timer frame on its registration runner.
TEST_F(timer_fixture, timeout_cancel_releases_child_on_registration_runner) {
    ace::bus<int> ready;
    int completions = 0, destructions = 0;
    bool joined = true, same_runner = false;
    ace::schedule(cancel_at_boundary(ready, false, completions, destructions, joined, same_runner));
    ace::run();
    EXPECT_FALSE(joined);
    EXPECT_TRUE(same_runner);
    EXPECT_EQ(0, completions);
    EXPECT_EQ(1, destructions);
    EXPECT_TRUE(ace::empty());
}

// Verifies cancellation after expiry cannot undo completion or release the frame twice.
TEST_F(timer_fixture, timeout_cancel_after_clock) {
    ace::bus<int> ready;
    int completions = 0, destructions = 0;
    bool joined = false, same_runner = false;
    ace::schedule(cancel_at_boundary(ready, true, completions, destructions, joined, same_runner));
    ace::run();
    EXPECT_TRUE(joined);
    EXPECT_TRUE(same_runner);
    EXPECT_EQ(1, completions);
    EXPECT_EQ(1, destructions);
    EXPECT_TRUE(ace::empty());
}
}
