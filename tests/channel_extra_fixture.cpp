#include "environment.h"

#include <algorithm>

namespace {

struct channel_extra_fixture : base_fixture {
    ace::bus<int> channel;

    void TearDown() override {
        ace::cfg::g_config._runners_amount = 1;
        ASSERT_TRUE(ace::reload());
    }
};

ace::task pull_one(ace::bus<int>& source, ace::bus<int>& result) {
    result << co_await source.pull();
}

ace::task push_three(ace::funnel<int>& channel, int base) {
    channel << base + 1;
    channel << base + 2;
    channel << base + 3;
    co_return;
}

ace::task pull_six(ace::funnel<int>& source, ace::bus<int>& result) {
    for (int index = 0; index < 6; ++index)
        result << co_await source.pull();
}

ace::task push_range(ace::bus<int>& target, int first, int count) {
    for (int offset = 0; offset < count; ++offset)
        target << first + offset;
    co_return;
}

ace::task pull_range(ace::bus<int>& source, ace::bus<int>& result, int count) {
    for (int index = 0; index < count; ++index)
        result << co_await source.pull();
    co_return;
}

// Verifies that one pushed value is returned unchanged by pull().
TEST_F(channel_extra_fixture, push_pull_single) {
    channel.push(42);
    ASSERT_FALSE(channel.empty());
    ace::bus<int> result;
    ace::schedule(pull_one(channel, result));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(result);
    ASSERT_EQ(1u, values.size());
    EXPECT_EQ(42, values[0]);
}

// Verifies that operator<< has the same observable behavior as push().
TEST_F(channel_extra_fixture, operator_left_shift) {
    channel << 77;
    EXPECT_FALSE(channel.empty());
    ace::bus<int> result;
    ace::schedule(pull_one(channel, result));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(result);
    ASSERT_EQ(1u, values.size());
    EXPECT_EQ(77, values[0]);
}

// Verifies that empty() tracks the transition from no buffered value to one value.
TEST_F(channel_extra_fixture, channel_empty) {
    EXPECT_TRUE(channel.empty());
    channel << 10;
    EXPECT_FALSE(channel.empty());
}

// Verifies two producers deliver distinct ordered ranges through an MPSC channel.
TEST_F(channel_extra_fixture, mpsc_channel) {
    ace::funnel<int> source;
    ace::bus<int> result;
    ace::schedule(push_three(source, 0));
    ace::schedule(push_three(source, 3));
    ace::schedule(pull_six(source, result));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto values = fetch(result);
    ASSERT_EQ(6u, values.size());
    // Each producer contributes a distinct sequence, so removing either one
    // or reordering its own submissions fails independently of interleaving.
    std::vector<int> first, second;
    for (int value : values) {
        if (value <= 3) first.push_back(value);
        else second.push_back(value);
    }
    EXPECT_EQ((std::vector<int>{1, 2, 3}), first);
    EXPECT_EQ((std::vector<int>{4, 5, 6}), second);
    EXPECT_TRUE(source.empty());
}

// Verifies dynamic channel delivery with multiple producers and consumers on four runners.
TEST_F(channel_extra_fixture, channel_mpmc) {
    constexpr int participant_count = 4;
    constexpr int values_per_producer = 1000;
    constexpr int value_count = participant_count * values_per_producer;
    ace::cfg::g_config._runners_amount = participant_count;
    ASSERT_TRUE(ace::reload());

    ace::bus<int> result;
    for (int consumer = 0; consumer < participant_count; ++consumer)
        ace::schedule(pull_range(channel, result, values_per_producer));
    for (int producer = 0; producer < participant_count; ++producer)
        ace::schedule(push_range(channel, producer * values_per_producer, values_per_producer));
    ace::run();

    auto values = fetch(result);
    ASSERT_EQ(value_count, static_cast<int>(values.size()));
    std::ranges::sort(values);
    for (int expected = 0; expected < value_count; ++expected)
        EXPECT_EQ(expected, values[expected]);
    EXPECT_TRUE(channel.empty());
}

using bounded_channel = ace::bus<std::unique_ptr<int>, 1>;

ace::task pending_owned_sender(bounded_channel& source, int first, int count) {
    for (int value = first; value < first + count; ++value)
        co_await source.pending_push(std::make_unique<int>(value));
}

ace::task owned_receiver(bounded_channel& source, ace::bus<int>& result, int count) {
    for (int index = 0; index < count; ++index) {
        auto value = co_await source.pull();
        result << (value ? *value : -1);
    }
}

// Verifies an owning pending push retains small move-only values across full-buffer waits.
TEST_F(channel_extra_fixture, bounded_pending_push_owns_temporary_payload) {
    bounded_channel source;
    ace::bus<int> result;
    ASSERT_TRUE(source.push(std::make_unique<int>(0)));
    ace::schedule(pending_owned_sender(source, 1, 100));
    ace::schedule(owned_receiver(source, result, 101));
    ace::run();
    auto values = fetch(result);
    ASSERT_EQ(101u, values.size());
    // Exact ordering detects a consumed failed-push argument and duplicate delivery.
    for (int value = 0; value < 101; ++value)
        EXPECT_EQ(value, values[value]);
    EXPECT_TRUE(source.empty());
}

// Verifies bounded producers and consumers transfer each payload once across runners.
TEST_F(channel_extra_fixture, bounded_pending_push_multiple_producers) {
    ace::cfg::g_config._runners_amount = 4;
    ASSERT_TRUE(ace::reload());
    bounded_channel source;
    ace::bus<int> result;
    for (int producer = 0; producer < 4; ++producer)
        ace::schedule(pending_owned_sender(source, producer * 100, 100));
    for (int consumer = 0; consumer < 4; ++consumer)
        ace::schedule(owned_receiver(source, result, 100));
    ace::run();
    auto values = fetch(result);
    ASSERT_EQ(400u, values.size());
    std::ranges::sort(values);
    // Membership asserts exact-once delivery without imposing cross-producer order.
    for (int value = 0; value < 400; ++value)
        EXPECT_EQ(value, values[value]);
    EXPECT_TRUE(source.empty());
}

ace::task cancel_pending_sender(bounded_channel& source, ace::bus<int>& result) {
    auto handle = co_await ace::spawn(pending_owned_sender(source, 1, 1));
    // Give the child time to publish its full-buffer registration on this runner.
    for (int step = 0; step < 10; ++step) co_await base_fixture::once_suspend{};
    handle.cancel();
    co_await handle.join();
    auto value = co_await source.pull();
    result << (value ? *value : -1);
    co_await source.pending_push(std::make_unique<int>(2));
    value = co_await source.pull();
    result << (value ? *value : -1);
}

// Verifies canceling a full-buffer producer frees its registration and preserves buffered data.
TEST_F(channel_extra_fixture, bounded_pending_push_cancellation) {
    bounded_channel source;
    ace::bus<int> result;
    ASSERT_TRUE(source.push(std::make_unique<int>(0)));
    ace::schedule(cancel_pending_sender(source, result));
    ace::run();
    // A canceled send must neither replace the buffered value nor obstruct later sends.
    EXPECT_EQ((std::vector<int>{0, 2}), fetch(result));
    EXPECT_TRUE(source.empty());
}

ace::task canceled_notification_driver(bounded_channel& source, ace::bus<int>& result, bool producer, bool& finished, bool hold_join = false) {
    if (producer) source.push(std::make_unique<int>(0));
    auto first = co_await ace::spawn(producer
        ? pending_owned_sender(source, 1, 1) : owned_receiver(source, result, 1));
    for (int step = 0; step < 10; ++step) co_await base_fixture::once_suspend{};
    auto second = co_await ace::spawn(producer
        ? pending_owned_sender(source, 2, 1) : owned_receiver(source, result, 1));
    for (int step = 0; step < 10; ++step) co_await base_fixture::once_suspend{};
    if (producer) {
        auto value = co_await source.pull();
        result << *value;
    } else source.push(std::make_unique<int>(7));
    // The first task has been notified but cannot execute until this task yields.
    if (hold_join) {
        auto canceled_join = first.join();
        first.cancel();
        EXPECT_TRUE(co_await second.join());
        EXPECT_FALSE(co_await std::move(canceled_join));
    } else {
        first.cancel();
        EXPECT_FALSE(co_await first.join());
        EXPECT_TRUE(co_await second.join());
    }
    if (producer) {
        auto value = co_await source.pull();
        result << *value;
    }
    finished = true;
}

// Verifies a notified consumer cancellation transfers the pending data wakeup.
TEST_F(channel_extra_fixture, canceled_notified_consumer_passes_wakeup) {
    bounded_channel source;
    ace::bus<int> result;
    bool finished = false;
    ace::schedule(canceled_notification_driver(source, result, false, finished));
    ace::run();
    EXPECT_TRUE(finished);
    EXPECT_EQ((std::vector<int>{7}), fetch(result));
}

// Verifies a notified producer cancellation transfers the vacant slot wakeup.
TEST_F(channel_extra_fixture, canceled_notified_producer_passes_wakeup) {
    bounded_channel source;
    ace::bus<int> result;
    bool finished = false;
    ace::schedule(canceled_notification_driver(source, result, true, finished));
    ace::run();
    EXPECT_TRUE(finished);
    EXPECT_EQ((std::vector<int>{0, 2}), fetch(result));
}

struct held_move {
    int value = -1;
    static inline std::atomic<bool> armed {false};
    static inline std::atomic<bool> entered {false};
    static inline std::atomic<bool> release {false};
    held_move() = default;
    explicit held_move(int input) : value(input) {}
    held_move(const held_move&) = delete;
    held_move& operator=(const held_move&) = delete;
    held_move(held_move&& other) noexcept : value(std::exchange(other.value, -1)) {}
    held_move& operator=(held_move&& other) noexcept {
        if (other.value == 0) {
            if (armed.exchange(false)) {
                entered.store(true, std::memory_order_release);
                while (not release.load(std::memory_order_acquire)) std::this_thread::yield();
            }
        }
        value = std::exchange(other.value, -1);
        return *this;
    }
};
using hole_channel = ace::bus<held_move, 2>;

ace::task hole_sender(hole_channel& source, int value) {
    co_await source.pending_push(held_move{value});
}

ace::task hole_driver(hole_channel& source, ace::bus<int>& result) {
    auto first = co_await ace::spawn(hole_sender(source, 2));
    for (int step = 0; step < 10; ++step) co_await base_fixture::once_suspend{};
    auto second = co_await ace::spawn(hole_sender(source, 3));
    for (int step = 0; step < 10; ++step) co_await base_fixture::once_suspend{};
    held_move::armed.store(true);
    std::thread blocked([&source] {
        auto pull = source.pull();
        if (pull.await_ready()) static_cast<void>(pull.await_resume());
    });
    while (not held_move::entered.load(std::memory_order_acquire))
        co_await base_fixture::once_suspend{};
    // Slot 1 becomes free while the consumer of slot 0 still owns its payload.
    auto value = co_await source.pull();
    result << value.value;
    for (int step = 0; step < 10; ++step) co_await base_fixture::once_suspend{};
    held_move::release.store(true, std::memory_order_release);
    blocked.join();
    co_await first.join();
    co_await second.join();
    value = co_await source.pull();
    result << value.value;
    value = co_await source.pull();
    result << value.value;
}

// Verifies an out-of-order free slot cannot strand an already notified producer.
TEST_F(channel_extra_fixture, producer_wakeup_crosses_reserved_slot_hole) {
    hole_channel source;
    held_move::entered.store(false);
    held_move::release.store(false);
    ASSERT_TRUE(source.push(held_move{0}));
    ASSERT_TRUE(source.push(held_move{1}));
    ace::bus<int> result;
    ace::schedule(hole_driver(source, result));
    ace::run();
    auto values = fetch(result);
    ASSERT_EQ(3u, values.size());
    EXPECT_EQ(1, values[0]);
    std::ranges::sort(values);
    EXPECT_EQ((std::vector<int>{1, 2, 3}), values);
}

ace::task hole_receiver(hole_channel& source, ace::bus<int>& result) {
    auto item = co_await source.pull();
    result << item.value;
}

ace::task publication_hole(hole_channel& source, ace::bus<int>& result) {
    auto first = co_await ace::spawn(hole_receiver(source, result));
    auto second = co_await ace::spawn(hole_receiver(source, result));
    for (int step = 0; step < 10; ++step) co_await base_fixture::once_suspend{};
    held_move::armed.store(true);
    std::thread blocked([&source] { EXPECT_TRUE(source.push(held_move{0})); });
    while (not held_move::entered.load(std::memory_order_acquire))
        co_await base_fixture::once_suspend{};
    EXPECT_TRUE(source.push(held_move{1}));
    // The second publication must not expose an uninitialized first value.
    const auto& view = source;
    EXPECT_TRUE(view.empty());
    EXPECT_TRUE(static_cast<bool>(view));
    for (int step = 0; step < 10; ++step) co_await base_fixture::once_suspend{};
    held_move::release.store(true, std::memory_order_release);
    blocked.join();
    co_await first.join();
    co_await second.join();
}

// Verifies delayed publication of the FIFO head wakes both eligible consumers.
TEST_F(channel_extra_fixture, consumers_cross_reserved_publication_hole) {
    hole_channel source;
    held_move::entered.store(false);
    held_move::release.store(false);
    ace::bus<int> result;
    ace::schedule(publication_hole(source, result));
    ace::run();
    EXPECT_EQ((std::vector<int>{0, 1}), fetch(result));
}

ace::task bounded_bridge_driver(ace::bridge<int, 1>& source, ace::bus<int>& result) {
    co_await source.pending_push(11);
    result << co_await source.pull();
    co_await source.pending_push(22);
    result << co_await source.pull();
}

// Verifies a one-slot SPSC channel reports data immediately and remains reusable.
TEST_F(channel_extra_fixture, bounded_bridge_single_slot) {
    ace::bridge<int, 1> source;
    ace::bus<int> result;
    ace::schedule(bounded_bridge_driver(source, result));
    ace::run();
    EXPECT_EQ((std::vector<int>{11, 22}), fetch(result));
    EXPECT_TRUE(source.empty());
}

using one_slot_channel = ace::bus<int, 1>;

ace::promise<int> eager_nested_pull(one_slot_channel& source) {
    co_return co_await source.pull();
}

ace::task delayed_send_await(one_slot_channel& source, bool& finished) {
    EXPECT_TRUE(source.push(1));
    auto sending = source.pending_push(2);
    EXPECT_EQ(1, co_await source.pull());
    // Capacity changes before the eager operation is attached to this caller.
    co_await std::move(sending);
    EXPECT_EQ(2, co_await source.pull());
    finished = true;
}

ace::task delayed_pull_await(one_slot_channel& source, bool& finished) {
    auto receiving = eager_nested_pull(source);
    EXPECT_TRUE(source.push(7));
    // Publication precedes the first await of the already suspended inner promise.
    EXPECT_EQ(7, co_await std::move(receiving));
    finished = true;
}

// Verifies eager pending_push can be awaited after its capacity condition changes.
TEST_F(channel_extra_fixture, eager_pending_push_delayed_first_await) {
    one_slot_channel source;
    bool finished = false;
    ace::schedule(delayed_send_await(source, finished));
    ace::run();
    EXPECT_TRUE(finished);
    EXPECT_TRUE(source.empty());
}

// Verifies a suspended nested eager pull sees publication before its first outer await.
TEST_F(channel_extra_fixture, eager_nested_pull_delayed_first_await) {
    one_slot_channel source;
    bool finished = false;
    ace::schedule(delayed_pull_await(source, finished));
    ace::run();
    EXPECT_TRUE(finished);
    EXPECT_TRUE(source.empty());
}

ace::task race_waiter(one_slot_channel& source, bool producer, bool& completed) {
    if (producer) co_await source.pending_push(2);
    else static_cast<void>(co_await source.pull());
    completed = true;
}

ace::task foreign_notification_cancel(one_slot_channel& source, bool producer,
                                      bool& completed, bool& finished) {
    if (producer) { EXPECT_TRUE(source.push(1)); }
    auto child = co_await ace::spawn(race_waiter(source, producer, completed));
    for (int step = 0; step < 10; ++step) co_await base_fixture::once_suspend{};
    std::atomic<bool> go {false};
    std::thread notifier([&] {
        while (not go.load(std::memory_order_acquire)) std::this_thread::yield();
        if (producer) {
            auto value = source.pull();
            EXPECT_TRUE(value.await_ready());
            EXPECT_EQ(1, value.await_resume());
        } else EXPECT_TRUE(source.push(7));
    });
    go.store(true, std::memory_order_release);
    // Only notification is foreign. Cancellation and task execution share a
    // runner, so the child cannot finish between notification and this cancel.
    child.cancel();
    notifier.join();
    EXPECT_FALSE(co_await child.join());
    EXPECT_FALSE(completed);
    if (not producer) { EXPECT_EQ(7, co_await source.pull()); }
    finished = true;
}

// Verifies consumer cancellation races safely with a foreign producer notification.
TEST_F(channel_extra_fixture, consumer_cancel_races_foreign_push) {
    for (int iteration = 0; iteration < 50; ++iteration) {
        one_slot_channel source;
        bool completed = false;
        bool finished = false;
        ace::schedule(foreign_notification_cancel(source, false, completed, finished));
        ace::run();
        ASSERT_TRUE(finished);
        EXPECT_FALSE(completed);
        EXPECT_TRUE(source.empty());
    }
}

// Verifies producer cancellation races safely with a foreign consumer notification.
TEST_F(channel_extra_fixture, producer_cancel_races_foreign_pop) {
    for (int iteration = 0; iteration < 50; ++iteration) {
        one_slot_channel source;
        bool completed = false;
        bool finished = false;
        ace::schedule(foreign_notification_cancel(source, true, completed, finished));
        ace::run();
        ASSERT_TRUE(finished);
        EXPECT_FALSE(completed);
        EXPECT_TRUE(source.empty());
    }
}

// Verifies retaining the canceled consumer's join does not retain its data wakeup.
TEST_F(channel_extra_fixture, notified_consumer_held_join_preserves_successor) {
    bounded_channel source;
    ace::bus<int> result;
    bool finished = false;
    ace::schedule(canceled_notification_driver(source, result, false, finished, true));
    ace::run();
    EXPECT_TRUE(finished);
    EXPECT_EQ((std::vector<int>{7}), fetch(result));
}

// Verifies retaining the canceled producer's join does not retain its capacity wakeup.
TEST_F(channel_extra_fixture, notified_producer_held_join_preserves_successor) {
    bounded_channel source;
    ace::bus<int> result;
    bool finished = false;
    ace::schedule(canceled_notification_driver(source, result, true, finished, true));
    ace::run();
    EXPECT_TRUE(finished);
    EXPECT_EQ((std::vector<int>{0, 2}), fetch(result));
}

// Verifies reload retains a runner that owns a parked consumer until delivery finishes.
TEST_F(channel_extra_fixture, reload_rejects_parked_consumer) {
    one_slot_channel source;
    bool finished = false;
    ace::schedule(race_waiter(source, false, finished));
    ace::run();
    ASSERT_FALSE(finished);
    ace::cfg::g_config._runners_amount = 2;
    EXPECT_FALSE(ace::reload());
    EXPECT_TRUE(source.push(7));
    ace::run();
    EXPECT_TRUE(finished);
    EXPECT_TRUE(ace::reload());
    EXPECT_TRUE(source.empty());
}

// Verifies reload retains a runner that owns a parked producer until delivery finishes.
TEST_F(channel_extra_fixture, reload_rejects_parked_producer) {
    one_slot_channel source;
    bool finished = false;
    ASSERT_TRUE(source.push(1));
    ace::schedule(race_waiter(source, true, finished));
    ace::run();
    ASSERT_FALSE(finished);
    ace::cfg::g_config._runners_amount = 2;
    EXPECT_FALSE(ace::reload());
    auto received = source.pull();
    ASSERT_TRUE(received.await_ready());
    EXPECT_EQ(1, received.await_resume());
    ace::run();
    EXPECT_TRUE(finished);
    EXPECT_TRUE(ace::reload());
    auto sent = source.pull();
    ASSERT_TRUE(sent.await_ready());
    EXPECT_EQ(2, sent.await_resume());
    EXPECT_TRUE(source.empty());
}

struct typed_wait_guard {
    bool& destroyed;
    ~typed_wait_guard() { destroyed = true; }
};

ace::async<int> typed_channel_waiter(one_slot_channel& source, bool producer,
                                    bool& started, bool& destroyed) {
    typed_wait_guard guard {destroyed};
    started = true;
    if (producer) {
        co_await source.pending_push(2);
        co_return 2;
    }
    co_return co_await source.pull();
}

ace::task cancel_typed_channel_waiter(one_slot_channel& source, bool producer,
                                      bool& started, bool& destroyed, bool& finished) {
    auto child = co_await ace::spawn(typed_channel_waiter(source, producer, started, destroyed));
    for (int step = 0; step < 10; ++step) co_await base_fixture::once_suspend{};
    EXPECT_TRUE(started);
    EXPECT_FALSE(destroyed);
    child.cancel();
    EXPECT_FALSE(co_await child.join());
    // Cancellation reports failure before the runner releases the final task
    // node. The caller checks frame reclamation after run() drains that node.
    finished = true;
}

// Verifies typed consumer cancellation destroys the frame without a later publication.
TEST_F(channel_extra_fixture, typed_parked_consumer_cancel_releases_frame) {
    one_slot_channel source;
    bool started = false, destroyed = false, finished = false;
    ace::schedule(cancel_typed_channel_waiter(source, false, started, destroyed, finished));
    ace::run();
    EXPECT_TRUE(finished);
    EXPECT_TRUE(destroyed);
    // Reload proves no suspended task retains its original runner after cancellation.
    ace::cfg::g_config._runners_amount = 2;
    EXPECT_TRUE(ace::reload());
}

// Verifies typed producer cancellation destroys the frame without a later consumption.
TEST_F(channel_extra_fixture, typed_parked_producer_cancel_releases_frame) {
    one_slot_channel source;
    ASSERT_TRUE(source.push(1));
    bool started = false, destroyed = false, finished = false;
    ace::schedule(cancel_typed_channel_waiter(source, true, started, destroyed, finished));
    ace::run();
    EXPECT_TRUE(finished);
    EXPECT_TRUE(destroyed);
    ace::cfg::g_config._runners_amount = 2;
    EXPECT_TRUE(ace::reload());
}

// Verifies the regular one-slot alias rejects overflow and accepts a value after consumption.
TEST_F(channel_extra_fixture, bounded_local_single_slot_rejects_full) {
    ace::local<int, 1> source;
    ASSERT_TRUE(source.push(1));
    EXPECT_FALSE(source.push(2));
    auto first = source.pull();
    ASSERT_TRUE(first.await_ready());
    EXPECT_EQ(1, first.await_resume());
    // The failed push must preserve the first value and leave capacity reusable.
    ASSERT_TRUE(source.push(2));
    auto second = source.pull();
    ASSERT_TRUE(second.await_ready());
    EXPECT_EQ(2, second.await_resume());
    EXPECT_TRUE(source.empty());
}

} // namespace

namespace {
// Verifies the same named pull consumes two distinct consecutive values.
TEST_F(channel_extra_fixture, named_pull_resets_after_resume) {
    ace::bus<int, 2> source;
    ASSERT_TRUE(source.push(1));
    ASSERT_TRUE(source.push(2));
    auto twice = [](auto& input, int& total) -> ace::task {
        auto operation = input.pull();
        const int first = co_await operation;
        const int second = co_await operation;
        total = first * 10 + second;
    };
    int total = 0;
    ace::schedule(twice(source, total));
    ace::run();
    EXPECT_EQ(12, total);
    EXPECT_TRUE(source.empty());
}
}

namespace {
ace::promise<> eager_named_pull(auto& operation) {
    static_cast<void>(co_await operation);
}

ace::task change_before_redirect(auto& source, auto& operation) {
    auto waiting = eager_named_pull(operation);
    EXPECT_TRUE(source.push(7));
    co_await std::move(waiting);
}

// Verifies cancellation between readiness recheck and dequeue detaches an external pull.
TEST_F(channel_extra_fixture, canceled_immediate_wake_detaches_named_pull) {
    ace::core::runner owner;
    ace::bus<int, 1> source;
    auto operation = source.pull();
    auto task = change_before_redirect(source, operation);
    auto observer = task.observe();
    owner.attach(std::move(task));
    ASSERT_TRUE(owner.yank());
    observer.cancel();
    while (owner.yank()) {}
    auto drain = source.pull();
    ASSERT_TRUE(drain.await_ready());
    EXPECT_EQ(7, drain.await_resume());
    // The old frame is gone. Retrying an empty pull must not reinstall its router.
    EXPECT_FALSE(operation.await_ready());
    ASSERT_TRUE(source.push(8));
    ASSERT_TRUE(operation.await_ready());
    EXPECT_EQ(8, operation.await_resume());
}
}

namespace {
ace::task consume_named(auto& operation) {
    static_cast<void>(co_await operation);
}

// A completed pull must not donate its old notification to an unrelated consumer.
TEST_F(channel_extra_fixture, abandoned_named_pull_does_not_wake_peer) {
    ace::core::runner owner;
    ace::bus<int, 1> source;
    auto operation = source.pull();
    auto peer = source.pull();
    owner.attach(consume_named(operation));
    owner.attach(consume_named(peer));
    while (owner.yank()) {}
    ASSERT_TRUE(source.push(7));
    while (owner.yank()) {}
    {
        auto abandoned = eager_named_pull(operation);
    }
    // The peer should stay parked until the next publication.
    EXPECT_FALSE(owner.yank());
    ASSERT_TRUE(source.push(8));
    while (owner.yank()) {}
    EXPECT_TRUE(source.empty());
}
}

namespace {
// An eager unbounded send owns a distinct completion even after the channel is gone.
TEST_F(channel_extra_fixture, dynamic_send_completion_outlives_queue) {
    auto send = [] {
        ace::bus<std::unique_ptr<int>> queue;
        auto first = queue.pending_push(std::make_unique<int>(41));
        auto second = queue.pending_push(std::make_unique<int>(42));
        EXPECT_TRUE(first.observe().finished());
        EXPECT_TRUE(second.observe().finished());
        // Both publications must precede any wait on the returned promises.
        auto check = [&](int expected) {
            auto item = queue.pull();
            ASSERT_TRUE(item.await_ready());
            auto value = item.await_resume();
            ASSERT_NE(nullptr, value);
            EXPECT_EQ(expected, *value);
        };
        check(41);
        check(42);
        return first;
    };
    auto completion = send();
    ASSERT_TRUE(completion.await_ready());
    EXPECT_TRUE(completion.observe().finished());
    EXPECT_NO_THROW(completion.await_resume());
}

// Immediate delivery needs an observable promise before either queue can accept data.
TEST_F(channel_extra_fixture, immediate_pending_push_preserves_observer_and_failure) {
    ace::bus<int, 1> source;
    ace::bus<int> dynamic;
    {
        auto operation = source.pending_push(41);
        auto observer = operation.observe();
        EXPECT_TRUE(observer.finished());
        EXPECT_TRUE(operation.await_ready());
        operation.await_resume();
    }
    auto receive = source.pull();
    ASSERT_TRUE(receive.await_ready());
    EXPECT_EQ(41, receive.await_resume());
    // Frame allocation must fail before publication, even after warming the cache.
    auto& config = ace::cfg::g_config;
    const auto limit = config._max_allocation_size;
    const auto breach = config._breach_memory_limit;
    config._max_allocation_size = 1;
    config._breach_memory_limit = false;
    EXPECT_THROW(static_cast<void>(source.pending_push(42)), std::bad_alloc);
    // The dynamic queue itself is not arena-backed. A failure here can only
    // precede the send if the completion frame is obtained before publication.
    EXPECT_THROW(static_cast<void>(dynamic.pending_push(43)), std::bad_alloc);
    config._max_allocation_size = limit;
    config._breach_memory_limit = breach;
    EXPECT_TRUE(source.empty());
    EXPECT_TRUE(dynamic.empty());
}
}

namespace {
// Grow an unbounded channel before any consumer runs and drain it twice in FIFO order.
TEST_F(channel_extra_fixture, channel_dyn) {
    ace::bus<std::unique_ptr<int>> dynamic;
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < 8192; ++i)
            ASSERT_TRUE(dynamic.push(std::make_unique<int>(pass * 8192 + i)));
        for (int i = 0; i < 8192; ++i) {
            auto pull = dynamic.pull();
            ASSERT_TRUE(pull.await_ready());
            auto item = pull.await_resume();
            ASSERT_NE(nullptr, item);
            ASSERT_EQ(pass * 8192 + i, *item);
        }
        EXPECT_TRUE(dynamic.empty());
    }
}
}
