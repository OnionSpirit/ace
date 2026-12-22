#include <gtest/gtest.h>

#include <ace/ace.h>
#include <ace/console.h>

namespace {
struct console_sink final : ace::io::link {
    std::string bytes;
    void output_action(ace::io::buffer&& buffer) override {
        bytes += buffer.as<std::string>();
    }
    ace::promise<int> input_action(void*, std::size_t) override { co_return 0; }
};
}

struct console_fixture : ::testing::Test {
    std::shared_ptr<console_sink> sink = std::make_shared<console_sink>();
    ace::io::slink previous;
    void SetUp() override {
        previous = ace::console::output_link();
        ace::console::output_link(sink);
    }
    void TearDown() override { ace::console::output_link(std::move(previous)); }
};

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
