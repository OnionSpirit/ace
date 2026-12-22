#include <stdexcept>

#include "environment.h"

#include <ace/futures/cutex.h>
#include <ace/futures/spawn.h>
#include <ace/futures/get_runner.h>

namespace {

struct cutex_extra_fixture : base_fixture {
    void TearDown() override {
        ace::cfg::g_config._runners_amount = 1;
        ace::reload();
        ace::reset_signal();
    }

    ace::cutex cutex;
};

ace::task report_try_lock(ace::cutex& cutex, ace::bus<bool>& result) {
    auto guard = ace::guard(cutex);
    auto capture = guard.capture();
    result << capture.await_ready();
    co_await guard.release();
}

ace::task verify_raii_release(ace::cutex& cutex, ace::bus<int>& result) {
    {
        auto first = ace::guard(cutex);
        co_await first.capture();
        result << 1;
    }
    auto second = ace::guard(cutex);
    co_await second.capture();
    result << 2;
    co_await second.release();
}

ace::task verify_explicit_reacquire(ace::cutex& cutex, ace::bus<int>& result) {
    auto guard = ace::guard(cutex);
    co_await guard.capture();
    result << 1;
    co_await guard.release();

    co_await guard.capture();
    result << 2;
    co_await guard.release();
}

// Verifies that capture's fast path reports ready for an unlocked cutex.
TEST_F(cutex_extra_fixture, try_lock_free) {
    ace::bus<bool> result;
    ace::schedule(report_try_lock(cutex, result));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(result);
    ASSERT_EQ(1u, values.size());
    EXPECT_TRUE(values[0]);
}

// Verifies that a proxy rejects a second capture before release.
TEST_F(cutex_extra_fixture, proxy_double_capture) {
    ace::guard guard(cutex);
    auto capture = guard.capture();
    ASSERT_TRUE(capture.await_ready());
    EXPECT_THROW(static_cast<void>(guard.capture()), std::logic_error);
    auto release = guard.release();
    (void)release;
}

ace::task verify_double_isolate(ace::cutex& cutex, bool& released) {
    auto guard = ace::guard(cutex);
    co_await guard.isolate();
    EXPECT_THROW(static_cast<void>(guard.isolate()), std::logic_error);
    co_await guard.release();
    released = true;
}

// Verifies duplicate isolate throws and leaves the original capture releasable.
TEST_F(cutex_extra_fixture, proxy_double_isolate) {
    bool released = false;
    ace::schedule(verify_double_isolate(cutex, released));
    ace::run();
    EXPECT_TRUE(released);
    EXPECT_TRUE(ace::empty());
}

// Verifies that proxy destruction releases a capture for the next acquirer.
TEST_F(cutex_extra_fixture, proxy_destructor_releases_capture) {
    ace::bus<int> result;
    ace::schedule(verify_raii_release(cutex, result));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(result);
    ASSERT_EQ(2u, values.size());
    // Reaching marker 2 proves the first proxy's destructor unlocked the cutex.
    EXPECT_EQ(1, values[0]);
    EXPECT_EQ(2, values[1]);
}

// Verifies that explicit release permits the same proxy to reacquire the cutex.
TEST_F(cutex_extra_fixture, explicit_release_allows_reacquire) {
    ace::bus<int> result;
    ace::schedule(verify_explicit_reacquire(cutex, result));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(result);
    ASSERT_EQ(2u, values.size());
    // Ordered markers distinguish a real release/reacquire cycle from one capture.
    EXPECT_EQ(1, values[0]);
    EXPECT_EQ(2, values[1]);
}


struct read_roaming : ace::core::traits::future_traits<read_roaming> {
    IMPORT_FUTURE_ENV(read_roaming)
    bool value {};
    bool await_suspend(auto caller) {
        value = caller.promise()._flags.roaming;
        return false;
    }
    bool await_resume() const { return value; }
};

struct handoff {
    ace::cutex lock;
    ace::bus<int> ready, queued;
    ace::core::runner* owner {};
    ace::core::runner* start {};
    ace::core::runner* acquired {};
    ace::core::runner* released {};
    ace::core::runner* reported_inside {};
    ace::core::runner* reported_after {};
    bool joined {};
    bool roaming {};
    bool original {};
};

ace::task hold_for_sender(handoff& state) {
    ace::guard guard(state.lock);
    co_await guard.capture();
    state.owner = ace::core::runner::get();
    state.ready << 1;
    static_cast<void>(co_await state.queued.pull());
    co_await guard.release();
}

ace::task report_queued(handoff& state) {
    state.queued << 1;
    co_return;
}

ace::task roaming_sender(handoff& state) {
    state.start = ace::core::runner::get();
    co_await ace::roaming(state.original);
    // This task cannot run on the same runner until isolate() parks the sender.
    ace::schedule(report_queued(state), state.start);
    ace::guard guard(state.lock);
    co_await guard.isolate();
    state.acquired = ace::core::runner::get();
    state.reported_inside = co_await ace::get_runner{};
    co_await guard.release();
    state.released = ace::core::runner::get();
    state.reported_after = co_await ace::get_runner{};
    state.roaming = co_await read_roaming{};
}

ace::task spawn_sender(handoff& state) {
    static_cast<void>(co_await state.ready.pull());
    auto child = co_await ace::spawn(roaming_sender(state));
    state.joined = co_await child.join();
}

// A contended isolate() moves a spawned waiter to the owner and release restores its runner.
TEST_F(cutex_extra_fixture, roaming_with_spawn_and_cutex) {
    ace::cfg::g_config._runners_amount = 2;
    ASSERT_TRUE(ace::reload());
    handoff state;
    ace::schedule(hold_for_sender(state));
    ace::schedule(spawn_sender(state));
    ace::run();
    ASSERT_TRUE(state.joined);
    ASSERT_NE(state.owner, state.start);
    EXPECT_EQ(state.owner, state.acquired);
    EXPECT_EQ(state.start, state.released);
    EXPECT_EQ(state.owner, state.reported_inside);
    EXPECT_EQ(state.start, state.reported_after);
    EXPECT_FALSE(state.roaming);
}
}

namespace {
ace::task send_locked(ace::cutex& lock, ace::bus<int>& result, int id) {
    ace::guard guard(lock);
    co_await guard.capture();
    result << id;
}

// Each parked waiter must get exactly one turn, in registration order, through RAII.
TEST_F(cutex_extra_fixture, fifo_channel_handoff) {
    ace::bus<int> result;
    ace::core::runner runner;
    ace::guard owner(cutex);
    ASSERT_TRUE(owner.capture().await_ready());
    for (int id = 0; id < 128; ++id) {
        runner.attach(send_locked(cutex, result, id));
        ASSERT_TRUE(runner.yank());
        ASSERT_FALSE(runner.yank());
    }
    ASSERT_TRUE(fetch(result).empty());
    auto unlock = owner.release();
    for (int id = 0; id < 128; ++id) {
        ASSERT_TRUE(runner.yank());
        EXPECT_EQ(fetch(result), std::vector<int>{id});
    }
    EXPECT_FALSE(runner.yank());
}

// A second lock attempt registers contention, but there is no queued node yet.
TEST_F(cutex_extra_fixture, busy_without_waiter) {
    ace::cutex_control control;
    // Keep the three-element public aggregate usable by low-level callers.
    [[maybe_unused]] auto& [users, waiters, gate] = control;
    ASSERT_TRUE(control.try_lock());
    EXPECT_FALSE(control.try_lock());
    EXPECT_FALSE(control.notify());
}

ace::task park(ace::cutex_control& control, bool& resumed) {
    co_await ace::capture_future{&control, true};
    resumed = true;
}

// The retry must bridge the gap between a failed lock attempt and queue publication.
TEST_F(cutex_extra_fixture, pending_notify) {
    ace::cutex_control control;
    ace::core::runner retry, worker;
    bool resumed = false;
    ASSERT_TRUE(control.try_lock());
    retry.attach(control.pending_notify());
    ASSERT_TRUE(retry.yank());
    worker.attach(park(control, resumed));
    ASSERT_TRUE(worker.yank());
    EXPECT_FALSE(resumed);
    // After draining external work the runner switches back to its local queue.
    if (!retry.yank()) { ASSERT_TRUE(retry.yank()); }
    ASSERT_TRUE(worker.yank());
    EXPECT_TRUE(resumed);
}

// A thread without a runner cannot accept a roaming waiter. Keep its original target.
TEST_F(cutex_extra_fixture, notify_without_runner) {
    ace::cutex_control control;
    ace::core::runner worker;
    bool resumed = false;
    ASSERT_TRUE(control.try_lock());
    worker.attach(park(control, resumed));
    ASSERT_TRUE(worker.yank());
    ASSERT_TRUE(control.notify());
    ASSERT_TRUE(worker.yank());
    EXPECT_TRUE(resumed);
}

ace::task use_volatile_guard(ace::cutex& lock, bool& done) {
    volatile ace::guard guard(lock);
    co_await guard.capture();
    co_await guard.release();
    co_await guard.isolate();
    co_await guard.release();
    done = true;
}

// A volatile guard supports both acquisition modes and explicit reuse.
TEST_F(cutex_extra_fixture, volatile_guard) {
    bool done = false;
    ace::schedule(use_volatile_guard(cutex, done));
    ace::run();
    EXPECT_TRUE(done);
}
}

namespace {
struct cancellation {
    ace::cutex lock;
    ace::bus<int> ready, blocked;
    bool entered {}, joined {true}, successor {};
};

ace::task canceled_owner(cancellation& state, bool migrate) {
    ace::guard guard(state.lock);
    state.ready << 1;
    if (migrate) co_await guard.isolate();
    else co_await guard.capture();
    state.entered = true;
    static_cast<void>(co_await state.blocked.pull());
    co_await guard.release();
}

ace::task cancel_and_reacquire(cancellation& state, bool queued, bool migrate = false) {
    ace::guard first(state.lock);
    if (queued) co_await first.capture();
    {
        auto child = co_await ace::spawn(canceled_owner(state, migrate));
        // With one runner the child reaches its suspension before we resume.
        static_cast<void>(co_await state.ready.pull());
        child.cancel();
        if (queued) co_await first.release();
        state.joined = co_await child.join();
    }
    ace::guard next(state.lock);
    co_await next.capture();
    state.successor = true;
}

// A canceled queued task must pass ownership to its successor without entering.
TEST_F(cutex_extra_fixture, cancel_in_queue) {
    cancellation state;
    ace::schedule(cancel_and_reacquire(state, true));
    ace::run();
    EXPECT_FALSE(state.joined);
    EXPECT_FALSE(state.entered);
    EXPECT_TRUE(state.successor);
}

// Canceling a spawned owner destroys its guard and makes the lock available.
TEST_F(cutex_extra_fixture, cancel_after_capture) {
    cancellation state;
    ace::schedule(cancel_and_reacquire(state, false));
    ace::run();
    EXPECT_FALSE(state.joined);
    EXPECT_TRUE(state.entered);
    EXPECT_TRUE(state.successor);
}
}

// Cancellation destroys the frame before the mandatory explicit release can run.
TEST_F(cutex_extra_fixture, cancel_isolate_waiter_and_owner) {
    for (bool queued : {true, false}) {
        cancellation state;
        ace::schedule(cancel_and_reacquire(state, queued, true));
        // A throwing destructor can be caught by the coroutine's unhandled_exception.
        testing::internal::CaptureStderr();
        ace::run();
        EXPECT_EQ(std::string::npos, testing::internal::GetCapturedStderr().find("Unhandled exception."));
        EXPECT_FALSE(state.joined);
        EXPECT_EQ(!queued, state.entered);
        EXPECT_TRUE(state.successor);
    }
}

namespace {
ace::task await_sender(handoff& state, ace::task inner) {
    static_cast<void>(co_await state.ready.pull());
    co_await std::move(inner);
    state.joined = true;
}

// The nested task predates the runner that first awaits it.
TEST_F(cutex_extra_fixture, nested_isolate_restores_active_runner) {
    ace::cfg::g_config._runners_amount = 2;
    ASSERT_TRUE(ace::reload());
    handoff state;
    state.original = true;
    ace::schedule(hold_for_sender(state));
    ace::schedule(await_sender(state, roaming_sender(state)));
    ace::run();
    ASSERT_TRUE(state.joined);
    ASSERT_NE(state.owner, state.start);
    EXPECT_EQ(state.owner, state.acquired);
    EXPECT_EQ(state.start, state.released);
    EXPECT_EQ(state.owner, state.reported_inside);
    EXPECT_EQ(state.start, state.reported_after);
    EXPECT_TRUE(state.roaming);
}
}

namespace {
ace::promise<> check_nested_diagnostic(ace::cutex& lock, bool& caught) {
    try {
        ace::guard guard(lock);
        co_await guard.isolate();
    } catch (const std::logic_error&) {
        caught = true;
    }
}

struct on_teardown {
    ace::cutex& lock;
    bool& caught;
    ~on_teardown() {
        auto check = check_nested_diagnostic(lock, caught);
    }
};

ace::task suspend_with_callback(ace::cutex& lock, bool& caught) {
    on_teardown callback{lock, caught};
    co_await ace::suspend{};
}

// An eager coroutine called during teardown still exits its own scope normally.
TEST_F(cutex_extra_fixture, teardown_keeps_nested_isolate_diagnostic) {
    bool caught = false;
    {
        auto outer = suspend_with_callback(cutex, caught);
        outer.awake();
        ASSERT_FALSE(caught);
    }
    EXPECT_TRUE(caught);
}
}

namespace {
ace::task wait_across_run(ace::cutex& lock, bool migrate, bool& finished) {
    ace::guard guard(lock);
    if (migrate) co_await guard.isolate();
    else co_await guard.capture();
    co_await guard.release();
    finished = true;
}

// A parked cutex node still references its runner while the dispatcher is idle.
TEST_F(cutex_extra_fixture, reload_preserves_waiting_runner) {
    for (bool migrate : {false, true}) {
        ace::guard owner(cutex);
        ASSERT_TRUE(owner.capture().await_ready());
        bool finished = false;
        ace::schedule(wait_across_run(cutex, migrate, finished));
        ace::run();
        ASSERT_FALSE(finished);
        ace::cfg::g_config._runners_amount = migrate ? 1 : 2;
        EXPECT_FALSE(ace::reload());
        auto unlock = owner.release();
        ace::run();
        EXPECT_TRUE(finished);
        EXPECT_TRUE(ace::reload());
    }
}
}

namespace {
ace::task fail_contended_registration(ace::cutex& mutex, bool migrate, bool& failed) {
    ace::guard guard(mutex);
    auto& config = ace::cfg::g_config;
    const auto saved = config;
    config._max_allocation_size = 1;
    config._breach_memory_limit = false;
    try {
        if (migrate) co_await guard.isolate();
        else co_await guard.capture();
    } catch (const std::bad_alloc&) {
        failed = true;
    }
    config = saved;
    // A failed guard must neither unlock someone else's lock nor diagnose a missed isolate release.
}

// A failed registration must not transfer the current owner's lock to an existing waiter.
TEST_F(cutex_extra_fixture, router_allocation_failure_preserves_exclusion) {
    for (bool migrate : {false, true}) {
        ace::guard owner(cutex);
        ASSERT_TRUE(owner.capture().await_ready());
        ace::core::runner runner;
        ace::bus<int> result;
        runner.attach(send_locked(cutex, result, 42));
        ASSERT_TRUE(runner.yank());
        bool failed = false;
        auto rejected = fail_contended_registration(cutex, migrate, failed);
        rejected.awake();
        EXPECT_TRUE(failed);
        // Running an already queued waiter here would violate mutual exclusion.
        EXPECT_FALSE(runner.yank());
        EXPECT_TRUE(result.empty());
        auto unlock = owner.release();
        EXPECT_TRUE(runner.yank());
        EXPECT_EQ(fetch(result), std::vector<int>{42});
    }
}
}

// If the owner releases during router setup, the waiter acquires without parking.
TEST_F(cutex_extra_fixture, unlock_between_ready_and_suspend) {
    ace::guard owner(cutex), waiter(cutex);
    ASSERT_TRUE(owner.capture().await_ready());
    auto acquisition = waiter.capture();
    ASSERT_FALSE(acquisition.await_ready());
    auto unlock = owner.release();
    // Supply a real promise to the split await protocol and verify no router remains.
    auto task = []() -> ace::task { co_return; }();
    const auto& arena = ace::core::arena::get_instance();
    const auto before = arena.stats().op_counter;
    EXPECT_FALSE(acquisition.await_suspend(task._coroutine));
    // A now-free cutex should need neither a router allocation nor its release.
    EXPECT_EQ(before, arena.stats().op_counter);
    EXPECT_TRUE(task.is_resumable());
    acquisition.await_resume();
}

// Unlock between registration and redirect must hand off without allocating a retry task.
TEST_F(cutex_extra_fixture, unlock_before_redirect_needs_no_allocation) {
    ace::bus<int> result;
    ace::core::runner runner;
    auto waiter = send_locked(cutex, result, 42);
    auto& arena = ace::core::arena::get_instance();
    std::size_t before = 0;
    {
        ace::guard owner(cutex);
        ASSERT_TRUE(owner.capture().await_ready());
        // Direct resume installs the router but leaves its queue publication pending.
        waiter.awake();
        ASSERT_FALSE(waiter.is_resumable());
        before = arena.stats().op_counter;
    }
    EXPECT_EQ(before, arena.stats().op_counter);
    runner.attach(std::move(waiter));
    while (runner.run()) {}
    // Drain any legacy scheduled recovery before inspecting the final result.
    ace::run();
    while (runner.run()) {}
    EXPECT_EQ(fetch(result), std::vector<int>{42});
}

// Dropping a suspended waiter before redirect must not leave a wakeup for the next owner.
TEST_F(cutex_extra_fixture, abandoned_waiter_does_not_grant_next_lock) {
    ace::bus<int> result;
    {
        ace::guard owner(cutex);
        ASSERT_TRUE(owner.capture().await_ready());
        auto discarded = send_locked(cutex, result, 1);
        discarded.awake();
        ASSERT_FALSE(discarded.is_resumable());
        auto unlock = owner.release();
    }
    ace::guard next(cutex);
    ASSERT_TRUE(next.capture().await_ready());
    ace::core::runner runner;
    runner.attach(send_locked(cutex, result, 2));
    while (runner.run()) {}
    EXPECT_TRUE(result.empty());
    auto unlock = next.release();
    while (runner.run()) {}
    EXPECT_EQ(fetch(result), std::vector<int>{2});
}

// Merely creating a capture future must not release a lock held by another guard.
TEST_F(cutex_extra_fixture, unawaited_capture_never_unlocks_another_owner) {
    ace::guard owner(cutex);
    ASSERT_TRUE(owner.capture().await_ready());
    {
        ace::guard abandoned(cutex);
        auto unused = abandoned.capture();
    }
    ace::bus<int> result;
    ace::core::runner runner;
    runner.attach(send_locked(cutex, result, 1));
    while (runner.run()) {}
    EXPECT_TRUE(result.empty());
    auto unlock = owner.release();
    while (runner.run()) {}
    EXPECT_EQ(fetch(result), std::vector<int>{1});
}

// Parking transfers the node to the mutex. The transient router must already be gone.
TEST_F(cutex_extra_fixture, parked_waiter_retires_router_on_source) {
    for (bool migrate : {false, true}) {
        ace::guard owner(cutex);
        ASSERT_TRUE(owner.capture().await_ready());
        ace::core::runner source;
        bool finished = false;
        source.attach(wait_across_run(cutex, migrate, finished));
        const auto& arena = ace::core::arena::get_instance();
        const auto before = arena.stats();
        ASSERT_TRUE(source.yank());
        const auto parked = arena.stats();
        // Both the allocation and the return must happen before the owner can wake us.
        EXPECT_EQ(before.op_counter + 2, parked.op_counter);
        EXPECT_EQ(before.in_use_bytes, parked.in_use_bytes);
        EXPECT_FALSE(finished);
        auto unlock = owner.release();
        while (source.run()) {}
        EXPECT_TRUE(finished);
        EXPECT_TRUE(source.quiescent());
    }
}
