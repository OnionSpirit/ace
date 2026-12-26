#include <string>
#include <new>

#include "environment.h"

#include <ace/console.h>

namespace {

struct channel_fixture : base_fixture {
    ace::task channel_sender() {
        base_fixture::once_suspend tests_future;
        co_await tests_future;
        std::string msg = "Ping";
        _channel.push(msg);
        ace::println("Channel send complete");
        co_await ace::suspend();
        const auto received = co_await _channel.pull();
        ace::println("Channel received answer. DATA: {}", received);
        sender_received = received;
        sender_done = true;
        co_return;
    }

    ace::task channel_receiver() {
        const auto received = co_await _channel.pull();
        ace::println("Channel receive complete. DATA: {}", received);
        receiver_received = received;
        _channel << "Pong";
        ace::println("Channel send answer");
        receiver_done = true;
        co_return;
    }

    ace::bus<std::string> _channel {};
    bool sender_done {};
    bool receiver_done {};
    std::string sender_received;
    std::string receiver_received;
};

// Verifies bidirectional channel delivery and cleanup of all pending waiters.
TEST_F(channel_fixture, do_dynamic_channel_on_runner_test) {
    ace::schedule(channel_sender());
    ace::schedule(channel_receiver());
    ace::run();
    ASSERT_TRUE(ace::empty());
    ASSERT_TRUE(_channel.empty());
    ASSERT_TRUE(sender_done);
    ASSERT_TRUE(receiver_done);
    ASSERT_EQ("Pong", sender_received);
    ASSERT_EQ("Ping", receiver_received);

}

/** @brief Rejects arena allocations while retaining the caller's configuration. */
struct channel_allocation_failure {
    std::size_t saved_limit = ace::cfg::g_config._max_allocation_size;
    bool saved_breach = ace::cfg::g_config._breach_memory_limit;

    channel_allocation_failure() {
        ace::cfg::g_config._max_allocation_size = 1;
        ace::cfg::g_config._breach_memory_limit = false;
    }

    ~channel_allocation_failure() {
        ace::cfg::g_config._max_allocation_size = saved_limit;
        ace::cfg::g_config._breach_memory_limit = saved_breach;
    }
};

// Verifies failed consumer registration reaches co_await and leaves a named pull reusable.
TEST_F(channel_fixture, pull_router_allocation_failure_rethrows_and_allows_reuse) {
    for (bool retry : {true, false}) {
        ace::core::runner owner;
        ace::bus<int, 1> source;
        auto operation = source.pull();
        bool failed = false;
        int received = -1;
        auto consume = [&]() -> ace::task {
            try {
                received = co_await operation;
            } catch (const std::bad_alloc&) {
                failed = true;
            }
        };
        owner.attach(consume());
        if (retry) {
            ASSERT_TRUE(owner.yank());
            EXPECT_FALSE(owner.yank());
            ASSERT_TRUE(source.push(11));
            // Another consumer wins before dequeue, forcing registration from
            // the runner's await_ready callback rather than coroutine code.
            auto stolen = source.pull();
            ASSERT_TRUE(stolen.await_ready());
            EXPECT_EQ(11, stolen.await_resume());
        }
        {
            channel_allocation_failure failure;
            EXPECT_TRUE(owner.yank());
        }
        EXPECT_TRUE(failed);
        EXPECT_EQ(-1, received);
        EXPECT_TRUE(owner.empty());

        // The first consumer frame has been destroyed. An empty standalone
        // probe must not dereference its old promise when the pull is reused.
        EXPECT_FALSE(operation.await_ready());
        failed = false;
        owner.attach(consume());
        ASSERT_TRUE(owner.yank());
        EXPECT_FALSE(owner.yank());
        ASSERT_TRUE(source.push(22));
        while (owner.yank()) {}
        EXPECT_FALSE(failed);
        EXPECT_EQ(22, received);
        EXPECT_TRUE(source.empty());
        EXPECT_TRUE(owner.empty());
    }
}

// A failed producer retry reaches the awaiting catch without publishing its pending value.
TEST_F(channel_fixture, pending_push_router_allocation_failure_marks_operation_failed) {
    ace::core::runner owner;
    ace::bus<int, 1> source;
    ASSERT_TRUE(source.push(11));
    ace::core::control_block_handle observation;
    bool caught {};
    auto produce = [&]() -> ace::task {
        auto operation = source.pending_push(22);
        observation = operation.observe();
        try {
            co_await std::move(operation);
        } catch (const std::bad_alloc&) {
            caught = true;
        }
    };
    owner.attach(produce());
    ASSERT_TRUE(owner.yank());
    EXPECT_FALSE(owner.yank());
    auto released = source.pull();
    ASSERT_TRUE(released.await_ready());
    EXPECT_EQ(11, released.await_resume());
    // A competing producer consumes the notification's capacity before the
    // waiting producer retries, so it must allocate a replacement router.
    ASSERT_TRUE(source.push(33));
    {
        channel_allocation_failure failure;
        EXPECT_TRUE(owner.yank());
    }
    while (owner.yank()) {}
    // The failed send preserves its failed status after the outer catch consumes
    // its exception, and cannot claim successful delivery.
    EXPECT_TRUE(caught);
    EXPECT_TRUE(observation.done());
    EXPECT_FALSE(observation.finished());
    EXPECT_TRUE(owner.empty());
    auto retained = source.pull();
    ASSERT_TRUE(retained.await_ready());
    EXPECT_EQ(33, retained.await_resume());
    EXPECT_TRUE(source.empty());
    auto replacement = source.pending_push(44);
    EXPECT_TRUE(replacement.await_ready());
    auto replacement_pull = source.pull();
    ASSERT_TRUE(replacement_pull.await_ready());
    EXPECT_EQ(44, replacement_pull.await_resume());
}

// Verifies consumer cancellation needs no allocation before or after notification.
TEST_F(channel_fixture, pull_cancellation_with_exhausted_arena_detaches_named_operation) {
    for (bool notified : {false, true}) {
        ace::core::runner owner;
        ace::bus<int, 1> source;
        auto operation = source.pull();
        bool resumed = false;
        auto consume = [&]() -> ace::task {
            static_cast<void>(co_await operation);
            resumed = true;
        };
        auto task = consume();
        auto observation = task.observe();
        owner.attach(std::move(task));
        ASSERT_TRUE(owner.yank());
        if (notified) {
            ASSERT_TRUE(source.push(11));
        }
        {
            channel_allocation_failure failure;
            observation.cancel();
            while (owner.yank()) {}
        }
        EXPECT_FALSE(resumed);
        EXPECT_TRUE(owner.empty());
        if (notified) {
            auto retained = source.pull();
            ASSERT_TRUE(retained.await_ready());
            EXPECT_EQ(11, retained.await_resume());
        }
        // Cancellation must detach the borrowed pull before destroying the
        // coroutine, including its already queued notification.
        EXPECT_FALSE(operation.await_ready());
        ASSERT_TRUE(source.push(22));
        ASSERT_TRUE(operation.await_ready());
        EXPECT_EQ(22, operation.await_resume());
    }
}

// Verifies bounded producer cancellation never allocates or publishes its pending value.
TEST_F(channel_fixture, pending_push_cancellation_with_exhausted_arena_preserves_capacity) {
    for (bool notified : {false, true}) {
        ace::core::runner owner;
        ace::bus<int, 1> source;
        ASSERT_TRUE(source.push(11));
        bool resumed = false;
        auto produce = [&]() -> ace::task {
            co_await source.pending_push(22);
            resumed = true;
        };
        auto task = produce();
        auto observation = task.observe();
        owner.attach(std::move(task));
        ASSERT_TRUE(owner.yank());
        if (notified) {
            auto released = source.pull();
            ASSERT_TRUE(released.await_ready());
            EXPECT_EQ(11, released.await_resume());
        }
        {
            channel_allocation_failure failure;
            observation.cancel();
            while (owner.yank()) {}
        }
        EXPECT_FALSE(resumed);
        EXPECT_TRUE(owner.empty());
        if (not notified) {
            auto retained = source.pull();
            ASSERT_TRUE(retained.await_ready());
            EXPECT_EQ(11, retained.await_resume());
        }
        // The canceled send owns neither a published value nor a stale
        // capacity registration, so the same channel accepts a fresh send.
        EXPECT_TRUE(source.empty());
        auto replacement = source.pending_push(33);
        EXPECT_TRUE(replacement.await_ready());
        auto received = source.pull();
        ASSERT_TRUE(received.await_ready());
        EXPECT_EQ(33, received.await_resume());
    }
}

} // namespace
