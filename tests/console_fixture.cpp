#include <algorithm>
#include <cstring>
#include <gtest/gtest.h>

#include <ace/ace.h>
#include <ace/console.h>

namespace {
struct console_sink final : ace::io::link {
    std::string bytes;
    void output_action(ace::io::buffer&& buffer) override {
        bytes += buffer.as<std::string>();
    }
    ace::promise<int> input_action(void* data, std::size_t size) override {
        const auto count = std::min(size, bytes.size());
        std::memcpy(data, bytes.data(), count);
        bytes.erase(0, count);
        co_return static_cast<int>(count);
    }
};

ace::task read_console(std::string& received) {
    auto input = co_await ace::input();
    EXPECT_TRUE(input.has_value());
    if (input) received = input->as<std::string>();
    auto eof = co_await ace::input();
    EXPECT_FALSE(eof.has_value());
    if (not eof) { EXPECT_EQ(0, eof.error()); }
}
}

struct console_fixture : ::testing::Test {
    std::shared_ptr<console_sink> sink = std::make_shared<console_sink>();
    ace::io::slink previous;
    ace::io::slink previous_input;
    void SetUp() override {
        previous_input = ace::console::input_link();
        previous = ace::console::output_link();
        ace::console::output_link(sink);
    }
    void TearDown() override {
        ace::console::input_link(std::move(previous_input));
        ace::console::output_link(std::move(previous));
    }
};

// Verifies println applies formatting before appending exactly one newline.
TEST_F(console_fixture, println_format) {
    ace::println("{} = {:04d}", "value", 42);
    EXPECT_EQ("value = 0042\n", sink->bytes);
}

// Verifies stdin is backed by the same valid file link on every lookup.
TEST_F(console_fixture, stdin_link) {
    const auto input = ace::console::stdin_link();
    ASSERT_NE(nullptr, input);
    EXPECT_TRUE(static_cast<bool>(*input));
    EXPECT_EQ(input, ace::console::stdin_link());
    EXPECT_EQ(input, previous_input);
}

// Verifies redirecting output leaves the valid standard output link intact.
TEST_F(console_fixture, stdout_link) {
    const auto output = ace::console::stdout_link();
    ASSERT_NE(nullptr, output);
    EXPECT_TRUE(static_cast<bool>(*output));
    EXPECT_EQ(output, ace::console::stdout_link());
    EXPECT_EQ(output, previous);
    EXPECT_NE(output, ace::console::stdin_link());
}

// Verifies input() reads the installed link through EOF without touching stdin.
TEST_F(console_fixture, input_link) {
    auto source = std::make_shared<console_sink>();
    source->bytes = "console input\n";
    EXPECT_EQ(source, ace::console::input_link(source));
    EXPECT_EQ(source, ace::console::input_link());
    std::string received;
    ace::schedule(read_console(received));
    ace::run();
    ASSERT_TRUE(ace::empty());
    EXPECT_EQ("console input\n", received);
    EXPECT_EQ(sink, ace::console::output_link());
    EXPECT_EQ(ace::console::stdin_link(), ace::console::input_link(previous_input));
}

// Verifies output_link redirects subsequent writes and leaves input unchanged.
TEST_F(console_fixture, output_link) {
    auto other = std::make_shared<console_sink>();
    EXPECT_EQ(other, ace::console::output_link(other));
    EXPECT_EQ(other, ace::console::output_link());
    ace::print("first");
    EXPECT_EQ(sink, ace::console::output_link(sink));
    ace::println("second");
    EXPECT_EQ("first", other->bytes);
    EXPECT_EQ("second\n", sink->bytes);
    EXPECT_EQ(previous_input, ace::console::input_link());
    EXPECT_EQ(ace::console::stdout_link(), ace::console::output_link(previous));
}

// Verifies the short println alias appends exactly one newline.
TEST_F(console_fixture, println_string_view) {
    ace::println("test println");
    EXPECT_EQ("test println\n", sink->bytes);
}

// Verifies zero-argument println writes one empty line.
TEST_F(console_fixture, println_empty) {
    ace::println();
    EXPECT_EQ("\n", sink->bytes);
}

// Verifies print preserves text without appending a newline.
TEST_F(console_fixture, print_string_view) {
    ace::print("test print");
    EXPECT_EQ("test print", sink->bytes);
}

// Verifies formatted print substitutes arguments into the captured output.
TEST_F(console_fixture, print_format) {
    ace::print("value = {}", 42);
    EXPECT_EQ("value = 42", sink->bytes);
}
