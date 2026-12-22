#include <cerrno>
#include <span>
#include <thread>
#include <stdexcept>

#include <gtest/gtest.h>

#include <ace/io.h>

struct io_hanged_fixture : ::testing::Test {};

// Verifies that basic_fail_handler reports a negative I/O result by throwing.
TEST_F(io_hanged_fixture, hanged_basic_fail_handler) {
    const char message[] = "test error";
    const std::span<const char> description(message, sizeof(message));
    EXPECT_THROW(
        ace::io::outcast::basic_fail_handler(-EINVAL, description),
        std::runtime_error);
}

// Verifies that basic_fail_handler itself throws even when passed a non-negative result.
TEST_F(io_hanged_fixture, hanged_fail_handler_positive) {
    const char message[] = "ok";
    const std::span<const char> description(message, sizeof(message));

    // command::on_result(), not the handler, gates invocation on res < 0;
    // calling the handler directly isolates its unconditional reporting path.
    EXPECT_THROW(
        ace::io::outcast::basic_fail_handler(0, description),
        std::runtime_error);
}

// Verifies that the thread-local outcast command pool is accessible.
TEST_F(io_hanged_fixture, hanged_command_pool_exists) {
    auto* const local = &ace::io::outcast::_command_pool;
    std::thread worker([local] {
        EXPECT_NE(local, &ace::io::outcast::_command_pool);
    });
    worker.join();
}

// Verifies that a captured outcast command is valid and can be returned to its pool.
TEST_F(io_hanged_fixture, hanged_command_pool_capture) {
    ace::io::outcast::command* command = nullptr;
    const bool captured = ace::io::outcast::_command_pool.capture(command);
    ASSERT_TRUE(captured);
    ASSERT_NE(nullptr, command);
    ace::io::outcast::_command_pool.raw_release(command);
}

// Verifies new commands have documented defaults and completion clears payload storage.
TEST_F(io_hanged_fixture, hanged_command_defaults) {
    ace::io::outcast::command fresh;
    EXPECT_EQ(0u, fresh._buffer.len());
    const auto description = fresh._description;
    EXPECT_EQ(std::string("<not specified>"), std::string(description.data(), description.size() - 1));
    ace::io::outcast::command* command = nullptr;
    ASSERT_TRUE(ace::io::outcast::_command_pool.capture(command));
    ASSERT_NE(nullptr, command);
    command->_buffer.append("payload");
    EXPECT_GT(command->_buffer.len(), 0u);
    // on_result is the reset boundary. raw_release intentionally retains fields.
    command->on_result(0);
    ace::io::outcast::command* recycled = nullptr;
    ASSERT_TRUE(ace::io::outcast::_command_pool.capture(recycled));
    ASSERT_NE(nullptr, recycled);
    EXPECT_EQ(0u, recycled->_buffer.len());
    ace::io::outcast::_command_pool.raw_release(recycled);
}
