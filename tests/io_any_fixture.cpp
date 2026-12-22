#include <string>
#include <utility>

#include <gtest/gtest.h>

#include <ace/io.h>

struct io_any_fixture : ::testing::Test {};

namespace {
struct tracked_payload {
    int* live;
    int* destroyed;
    tracked_payload(int& live, int& destroyed) : live(&live), destroyed(&destroyed) { ++live; }
    tracked_payload(tracked_payload&& other) noexcept
        : live(other.live), destroyed(other.destroyed) { ++*live; }
    ~tracked_payload() { --*live; ++*destroyed; }
};
}

// Verifies release destroys the owned payload once and permits repeated release.
TEST_F(io_any_fixture, any_release) {
    int live = 0;
    int destroyed = 0;
    {
        ace::io::any value(tracked_payload(live, destroyed));
        ASSERT_EQ(1, live);
        const int before = destroyed;
        value.release();
        EXPECT_EQ(0, live);
        EXPECT_EQ(before + 1, destroyed);
        value.release();
        EXPECT_EQ(before + 1, destroyed);
    }
    EXPECT_EQ(0, live);
}

// Verifies moves transfer ownership, destroy the old destination, and tolerate self-move.
TEST_F(io_any_fixture, any_move) {
    int live = 0;
    int destroyed = 0;
    {
        ace::io::any source(tracked_payload(live, destroyed));
        ace::io::any destination(std::move(source));
        source.release();
        EXPECT_EQ(1, live);
        ace::io::any replacement(tracked_payload(live, destroyed));
        ASSERT_EQ(2, live);
        const int before = destroyed;
        replacement = std::move(destination);
        EXPECT_EQ(1, live);
        EXPECT_EQ(before + 1, destroyed);
        auto* self = &replacement;
        replacement = std::move(*self);
        EXPECT_EQ(1, live);
        destination.release();
        EXPECT_EQ(1, live);
    }
    // Destruction of moved-from holders must leave the sole owner untouched.
    EXPECT_EQ(0, live);
    EXPECT_EQ(4, destroyed);
}

// Verifies scope exit invokes the non-trivial deleter exactly once.
TEST_F(io_any_fixture, any_destructor) {
    int live = 0;
    int destroyed = 0;
    {
        ace::io::any value(tracked_payload(live, destroyed));
        EXPECT_EQ(1, live);
    }
    EXPECT_EQ(0, live);
    EXPECT_EQ(2, destroyed);
}

// Verifies empty holders support release and moves without acquiring a payload.
TEST_F(io_any_fixture, any_default_construction) {
    ace::io::any source;
    source.release();
    ace::io::any destination(std::move(source));
    int live = 0;
    int destroyed = 0;
    ace::io::any value(tracked_payload(live, destroyed));
    value = std::move(destination);
    EXPECT_EQ(0, live);
    EXPECT_EQ(2, destroyed);
}
