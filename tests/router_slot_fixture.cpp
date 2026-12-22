#include <stdexcept>
#include <cstring>

#include <gtest/gtest.h>

#include <ace/core/async.h>
#include <ace/core/traits/routing.h>

struct router_slot_fixture : ::testing::Test {
    struct test_router : ace::core::traits::runner_router_handle<ace::omni_node> {
        static int alive_count;

        test_router() { ++alive_count; }
        test_router(const test_router&) { ++alive_count; }
        test_router(test_router&&) noexcept { ++alive_count; }
        ~test_router() override { --alive_count; }

        static void reset_counter() { alive_count = 0; }

        bool redirect(ace::omni_node) override { return true; }
        void cancel() override {}
    };

    using slot_t = ace::core::traits::router_slot<
        ace::core::traits::runner_router_handle<ace::omni_node>
    >;

    void TearDown() override {
        test_router::reset_counter();
    }
};

int router_slot_fixture::test_router::alive_count = 0;

// Verifies that a default router slot is empty and exposes no router.
TEST_F(router_slot_fixture, router_slot_empty) {
    slot_t slot;
    EXPECT_FALSE(slot);
    EXPECT_EQ(nullptr, slot.get());
}

// Verifies move assignment of a concrete router into slot storage.
TEST_F(router_slot_fixture, router_slot_assign_move) {
    slot_t slot;
    test_router::reset_counter();
    slot = test_router {};

    EXPECT_TRUE(slot);
    EXPECT_NE(nullptr, slot.get());
}

// Verifies copy assignment of a concrete router into slot storage.
TEST_F(router_slot_fixture, router_slot_assign_copy) {
    slot_t slot;
    test_router::reset_counter();
    test_router router;
    slot = router;

    EXPECT_TRUE(slot);
}

// Verifies that operator<< transfers ownership and clears the source slot.
TEST_F(router_slot_fixture, router_slot_steal) {
    slot_t source;
    source = test_router {};
    EXPECT_TRUE(source);
    slot_t destination;

    destination << source;
    EXPECT_FALSE(source);
    EXPECT_TRUE(destination);
    destination.release();
}

// Verifies that release destroys the stored router and empties the slot.
TEST_F(router_slot_fixture, router_slot_release) {
    test_router::reset_counter();
    slot_t slot;
    slot = test_router {};
    EXPECT_EQ(1, test_router::alive_count);

    slot.release();
    EXPECT_FALSE(slot);
    EXPECT_EQ(0, test_router::alive_count);
}

// Verifies that reset clears the discriminant without destroying storage.
TEST_F(router_slot_fixture, router_slot_reset) {
    test_router::reset_counter();
    slot_t slot;
    slot = test_router {};
    EXPECT_EQ(1, test_router::alive_count);

    slot.reset();
    EXPECT_FALSE(slot);
    // reset is the ownership-transfer path, so destruction must not occur here.
    EXPECT_EQ(1, test_router::alive_count);
    slot.release();
}

// Verifies that releasing an already empty slot is a safe no-op.
TEST_F(router_slot_fixture, router_slot_release_twice) {
    slot_t slot;
    slot = test_router {};
    slot.release();
    EXPECT_FALSE(slot);

    slot.release();
    EXPECT_FALSE(slot);
}

// Verifies that an unimplemented base redirect reports programmer error.
TEST_F(router_slot_fixture, redirect_not_overridden) {
    ace::core::traits::runner_router_handle<ace::omni_node> router;
    EXPECT_THROW(router.redirect(ace::omni_node {}), std::logic_error);
}

// Verifies that the base cancel implementation remains a no-op.
TEST_F(router_slot_fixture, runner_router_handle_default_cancel) {
    ace::core::traits::runner_router_handle<ace::omni_node> router;
    EXPECT_NO_THROW(router.cancel());
}

namespace {
struct address_router : ace::core::traits::runner_router_handle<ace::omni_node> {
    const address_router* self {this};
    int* alive;
    explicit address_router(int& count) : alive(&count) { ++*alive; }
    address_router(const address_router& other) : alive(other.alive) { ++*alive; }
    address_router(address_router&& other) noexcept : alive(other.alive) { ++*alive; }
    ~address_router() override { --*alive; }
    bool redirect(ace::omni_node) override { return self == this; }
};
}

// Relocation invokes the concrete constructor and survives the source storage lifetime.
TEST_F(router_slot_fixture, relocation_survives_source) {
    int alive = 0;
    slot_t destination;
    {
        slot_t source;
        source = address_router(alive);
        destination << source;
        EXPECT_FALSE(source);
        EXPECT_EQ(1, alive);
    }
    // The self pointer detects byte copying even when stale storage remains readable.
    EXPECT_TRUE(destination->redirect({}));
    destination.release();
    EXPECT_EQ(0, alive);
}

// Occupied replacement, empty transfer and self transfer retain exact ownership.
TEST_F(router_slot_fixture, transfer_replaces_and_handles_self) {
    int alive = 0;
    slot_t source;
    slot_t destination;
    source = address_router(alive);
    destination = address_router(alive);
    destination << source;
    EXPECT_EQ(1, alive);
    auto* address = destination.get();
    destination << destination;
    destination << source;
    EXPECT_EQ(address, destination.get());
    destination.release();
    EXPECT_EQ(0, alive);
}

// Forwarding preserves object address until release, while relocation then owns new storage.
TEST_F(router_slot_fixture, forwarding_chains_without_relocation) {
    int alive = 0;
    slot_t source;
    source = address_router(alive);
    auto* address = source.get();
    slot_t middle;
    slot_t destination;
    middle.forward_from(source);
    destination.forward_from(middle);
    EXPECT_EQ(address, destination.get());
    EXPECT_FALSE(source);
    EXPECT_FALSE(middle);
    EXPECT_TRUE(destination->redirect({}));
    slot_t relocated;
    relocated << destination;
    EXPECT_NE(address, relocated.get());
    EXPECT_TRUE(relocated->redirect({}));
    relocated.release();
    EXPECT_EQ(0, alive);
}

// Returning a forwarded router to its original storage transfers ownership only.
TEST_F(router_slot_fixture, forwarding_can_return_to_original_storage) {
    int alive = 0;
    slot_t original;
    original = address_router(alive);
    auto* address = original.get();
    slot_t forwarded;
    forwarded.forward_from(original);
    // Copy would construct a second live object over the existing forwarded one.
    EXPECT_THROW(original = forwarded, std::logic_error);
    EXPECT_EQ(1, alive);
    EXPECT_TRUE(forwarded->redirect({}));

    original << forwarded;
    EXPECT_EQ(address, original.get());
    EXPECT_FALSE(forwarded);
    EXPECT_EQ(1, alive);

    forwarded.forward_from(original);
    original = std::move(forwarded);
    EXPECT_EQ(address, original.get());
    EXPECT_EQ(1, alive);
    original.release();
    EXPECT_EQ(0, alive);
}

// Placement construction does not rely on the unused storage being zero-filled.
TEST_F(router_slot_fixture, dirty_storage_supports_router_lifetime) {
    int alive = 0;
    slot_t source;
    slot_t destination;
    std::memset(source._area, 0xA5, sizeof(source._area));
    std::memset(destination._area, 0x5A, sizeof(destination._area));
    source = address_router(alive);
    destination << source;
    EXPECT_TRUE(destination->redirect({}));
    destination.release();
    EXPECT_EQ(0, alive);
}

// Copy replacement destroys the previous object and slot copies own independent routers.
TEST_F(router_slot_fixture, copy_replacement_and_slot_copy) {
    int alive = 0;
    address_router value(alive);
    slot_t slot;
    slot = value;
    slot = static_cast<const address_router&>(value);
    EXPECT_EQ(2, alive);
    slot_t copy(slot);
    EXPECT_EQ(3, alive);
    EXPECT_NE(slot.get(), copy.get());
    EXPECT_TRUE(copy->redirect({}));
    slot_t moved(std::move(copy));
    EXPECT_FALSE(copy);
    EXPECT_TRUE(moved->redirect({}));
}

// A concrete router can move from a larger slot when it fits the destination capacity.
TEST_F(router_slot_fixture, transfer_across_slot_capacities) {
    int alive = 0;
    ace::core::traits::router_slot<
        ace::core::traits::runner_router_handle<ace::omni_node>, 128> source;
    source = address_router(alive);
    slot_t destination;
    destination << source;
    EXPECT_TRUE(destination->redirect({}));
    EXPECT_FALSE(source);
    destination.release();
    EXPECT_EQ(0, alive);
}
