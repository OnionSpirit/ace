#include <chrono>

#include "environment.h"

#include <ace/futures/timeout.h>

namespace {

struct compose_extra_fixture : base_fixture {};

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

} // namespace
