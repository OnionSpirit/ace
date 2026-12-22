#include <memory>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <ace/core/dispatcher.h>
#include <ace/core/signal.h>
#include <ace/core/traits/service.h>
#include <ace/futures/backup.h>
#include <ace/futures/channel.h>

struct signal_fixture : ::testing::Test {
    using int_bus = ace::futures::channel<
        int,
        ace::futures::allocation_type::e_dynamic,
        ace::futures::access_mode::e_mpmc,
        0ul
    >;

    static ace::task run_termination_action(int_bus& channel) {
        ace::core::termination_signal signal;
        const auto result = co_await signal.action();
        channel << static_cast<int>(result);
        co_return;
    }

    static ace::task run_interruption_action(int_bus& channel) {
        ace::core::interruption_signal signal;
        const auto result = co_await signal.action();
        channel << static_cast<int>(result);
        co_return;
    }

    static ace::task drain_channel(int_bus& channel, std::vector<int>& output) {
        std::vector<int> values;
        while (not channel.empty())
            values.emplace_back(co_await channel.pull());
        output = std::move(values);
        co_return;
    }

    static std::vector<int> fetch(int_bus& channel) {
        std::vector<int> values;
        ace::schedule(drain_channel(channel, values));
        ace::run();
        EXPECT_TRUE(ace::empty());
        return values;
    }
};

// Verifies that termination_signal::action returns the shutdown order.
TEST_F(signal_fixture, termination_signal_action) {
    int_bus channel;
    ace::schedule(run_termination_action(channel));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto results = fetch(channel);
    ASSERT_GE(results.size(), 1u);
    EXPECT_EQ(static_cast<int>(ace::core::e_shutdown), results[0]);
}

// Verifies that interruption_signal::action returns the break order.
TEST_F(signal_fixture, interruption_signal_action) {
    int_bus channel;
    ace::schedule(run_interruption_action(channel));
    ace::run();
    EXPECT_TRUE(ace::empty());

    const auto results = fetch(channel);
    ASSERT_GE(results.size(), 1u);
    EXPECT_EQ(static_cast<int>(ace::core::e_break), results[0]);
}

// Verifies that the signal pipe transfers ownership of a pushed handler.
TEST_F(signal_fixture, sig_pipe_push_pop) {
    ace::core::sig_pipe_t pipe;
    auto signal = ace::core::make_signal(ace::core::termination_signal {});
    pipe.push(std::move(signal));

    std::unique_ptr<ace::core::signal_handler> popped;
    EXPECT_TRUE(pipe.pop(popped));
    EXPECT_NE(nullptr, popped);
}

// Verifies that popping an empty signal pipe fails without producing a handler.
TEST_F(signal_fixture, sig_pipe_empty) {
    ace::core::sig_pipe_t pipe;
    std::unique_ptr<ace::core::signal_handler> signal;

    EXPECT_FALSE(pipe.pop(signal));
    EXPECT_EQ(nullptr, signal);
}

namespace {

template <ace::core::service_spawn_mode Mode>
struct signal_service : ace::core::traits::service_traits<signal_service<Mode>, Mode> {
    int polls{};
    bool ping() { return ++polls < 2; }
};

using local_signal_service = signal_service<ace::core::service_spawn_mode::e_thread_local>;
using shared_signal_service = signal_service<ace::core::service_spawn_mode::e_thread_shared>;

struct idle_signal final : ace::core::signal_handler {
    int& actions;
    explicit idle_signal(int& count) : actions(count) {}
    ace::async<ace::core::signal_trivial_orders> action() override {
        ++actions;
        co_return ace::core::e_idle;
    }
};

} // namespace

// Shutdown overrides a true ping, leaves the signal available and allows a later fresh start.
TEST_F(signal_fixture, signal_in_service) {
    ace::core::runner owner;
    auto& service = shared_signal_service::touch(&owner);
    service.polls = 0;
    ace::terminate();
    EXPECT_TRUE(owner.yank());
    EXPECT_TRUE(owner.quiescent());
    EXPECT_EQ(1, service.polls);
    // Each service must put the signal back for other listeners.
    EXPECT_FALSE(ace::core::dispatcher::get_sig_pipe().empty());
    ace::reset_signal();

    EXPECT_EQ(&service, &shared_signal_service::touch(&owner));
    EXPECT_EQ(1u, owner.load());
    EXPECT_TRUE(owner.run());
    EXPECT_EQ(2, service.polls);
    EXPECT_TRUE(owner.empty());
}

// An interruption adds a suspension before the normal next polling iteration.
TEST_F(signal_fixture, signal_break_in_service) {
    ace::core::runner owner;
    auto& service = local_signal_service::touch(&owner);
    service.polls = 0;
    ace::interrupt();
    EXPECT_TRUE(owner.yank());
    EXPECT_EQ(1, service.polls);
    EXPECT_TRUE(owner.is_polling());
    EXPECT_FALSE(ace::core::dispatcher::get_sig_pipe().empty());
    ace::reset_signal();

    // A normal idle order reaches ping on this step. Break first resumes
    // the interrupted iteration and yields once before starting another.
    EXPECT_TRUE(owner.yank_service());
    EXPECT_EQ(1, service.polls);
    EXPECT_TRUE(owner.is_polling());
    EXPECT_TRUE(owner.yank_service());
    EXPECT_EQ(2, service.polls);
    EXPECT_TRUE(owner.quiescent());
}

// An idle order leaves the service cadence intact and is handled on every poll.
TEST_F(signal_fixture, service_signal_idle) {
    ace::core::runner owner;
    auto& service = local_signal_service::touch(&owner);
    service.polls = 0;
    int actions = 0;
    ace::core::dispatcher::get_sig_pipe().push(std::make_unique<idle_signal>(actions));
    EXPECT_TRUE(owner.yank());
    EXPECT_EQ(1, actions);
    EXPECT_EQ(1, service.polls);
    // One further service step must complete the second ping without a break.
    EXPECT_TRUE(owner.yank_service());
    EXPECT_EQ(2, actions);
    EXPECT_EQ(2, service.polls);
    EXPECT_TRUE(owner.quiescent());
    ace::reset_signal();
}
