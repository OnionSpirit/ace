#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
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

// Verifies the payload constructor cannot bypass the deleted copy operations.
TEST_F(io_any_fixture, any_copy) {
    using holder = ace::io::any;
    EXPECT_FALSE(std::is_copy_constructible_v<holder>);
    EXPECT_FALSE(std::is_copy_assignable_v<holder>);
    // A forwarding constructor is a better match for a mutable lvalue than const&.
    EXPECT_FALSE((std::is_constructible_v<holder, holder&>));
    EXPECT_FALSE((std::is_constructible_v<holder, const holder&&>));
    EXPECT_TRUE(std::is_nothrow_move_constructible_v<holder>);
    EXPECT_TRUE(std::is_nothrow_move_assignable_v<holder>);
    using move_only = std::unique_ptr<int>;
    EXPECT_FALSE((std::is_constructible_v<holder, move_only&>));
    EXPECT_TRUE((std::is_nothrow_constructible_v<holder, move_only&&>));
}

// Verifies mutable and const lvalues are copied into independently owned storage.
TEST_F(io_any_fixture, any_owns_lvalue_copy) {
    auto source = std::make_shared<std::string>("payload");
    const std::weak_ptr<std::string> lifetime = source;
    ace::io::any retained(source);
    ASSERT_EQ(2, source.use_count());
    {
        ace::io::any second(std::as_const(source));
        EXPECT_EQ(3, source.use_count());
    }
    // The stored copy keeps the payload alive after the original is gone.
    source.reset();
    EXPECT_EQ(1, lifetime.use_count());
    retained.release();
    EXPECT_TRUE(lifetime.expired());
}

// Verifies the heap allocation respects the alignment of the copied payload.
TEST_F(io_any_fixture, any_overaligned_lvalue) {
    struct alignas(128) payload {
        bool& aligned;
        explicit payload(bool& aligned) : aligned(aligned) {}
        payload(const payload& source) : aligned(source.aligned) {
            aligned = reinterpret_cast<std::uintptr_t>(this) % alignof(payload) == 0;
        }
    };
    bool aligned = false;
    payload source(aligned);
    ace::io::any copy(source);
    EXPECT_TRUE(aligned);
}

// Verifies a failed copy propagates the exception and releases its partial payload.
TEST_F(io_any_fixture, any_throwing_copy) {
    struct payload {
        std::shared_ptr<int> data = std::make_shared<int>(42);
        payload() = default;
        payload(const payload& source) : data(source.data) { throw std::runtime_error("copy"); }
    };
    payload source;
    EXPECT_FALSE((std::is_nothrow_constructible_v<ace::io::any, payload&>));
    EXPECT_THROW((void)ace::io::any(source), std::runtime_error);
    EXPECT_EQ(1, source.data.use_count());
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
