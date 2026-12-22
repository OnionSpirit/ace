#include <stdexcept>
#include <thread>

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

// Reset transfers ownership without losing the arena allocation or destroying the router.
TEST_F(router_slot_fixture, router_slot_reset) {
    test_router::reset_counter();
    slot_t slot;
    slot = test_router {};
    EXPECT_EQ(1, test_router::alive_count);

    auto detached = slot.reset();
    EXPECT_FALSE(slot);
    // reset is the ownership-transfer path, so destruction must not occur here.
    EXPECT_EQ(1, test_router::alive_count);
    slot.release();
    EXPECT_TRUE(detached);
    detached.release();
    EXPECT_EQ(0, test_router::alive_count);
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

// A pointer transfer keeps the same router alive after the source slot dies.
TEST_F(router_slot_fixture, transfer_survives_source) {
    int alive = 0;
    slot_t destination;
    {
        slot_t source;
        source = address_router(alive);
        auto* address = source.get();
        destination << source;
        EXPECT_EQ(address, destination.get());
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
    // Aliased move assignment must retain the router. Moving an empty owner
    // replaces it, whereas forwarding an empty slot above was a no-op.
    auto& alias = destination;
    destination = std::move(alias);
    EXPECT_EQ(address, destination.get());
    EXPECT_EQ(1, alive);
    destination = std::move(source);
    EXPECT_FALSE(destination);
    destination.release();
    EXPECT_EQ(0, alive);
}

// Both nested forwarding and operator<< preserve the original router address.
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
    EXPECT_EQ(address, relocated.get());
    EXPECT_TRUE(relocated->redirect({}));
    relocated.release();
    EXPECT_EQ(0, alive);
}

// A forwarded router leaves the original slot free for an independent copy.
TEST_F(router_slot_fixture, forwarding_allows_immediate_source_reuse) {
    int alive = 0;
    slot_t original;
    original = address_router(alive);
    auto* address = original.get();
    slot_t forwarded;
    forwarded.forward_from(original);
    original = forwarded;
    EXPECT_NE(address, original.get());
    EXPECT_EQ(2, alive);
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

// Empty slots occupy a pointer and a transfer performs no arena operations.
TEST_F(router_slot_fixture, arena_allocates_only_for_live_routers) {
    // A fresh arena keeps pending foreign returns from earlier tests out of the baseline.
    std::thread([] {
        auto& arena = ace::core::arena::get_instance();
        const auto before = arena.stats();
        slot_t source, middle, destination;
        EXPECT_EQ(sizeof(void*), sizeof(slot_t));
        EXPECT_EQ(before.op_counter, arena.stats().op_counter);
        source = test_router{};
        const auto installed = arena.stats();
        EXPECT_GT(installed.in_use_bytes, before.in_use_bytes);
        EXPECT_EQ(before.op_counter + 1, installed.op_counter);
        middle.forward_from(source);
        destination << middle;
        // A replacement allocation at each level would defeat pointer forwarding.
        EXPECT_EQ(installed.op_counter, arena.stats().op_counter);
        destination.release();
        EXPECT_EQ(before.in_use_bytes, arena.stats().in_use_bytes);
    }).join();
}

// A failed allocation must leave the existing owner and its router intact.
TEST_F(router_slot_fixture, allocation_failure_preserves_destination) {
    slot_t source, destination;
    source = test_router{};
    destination = test_router{};
    auto* address = destination.get();
    auto& config = ace::cfg::g_config;
    const auto saved = config;
    config._max_allocation_size = 1;
    config._breach_memory_limit = false;
    EXPECT_THROW(destination = source, std::bad_alloc);
    EXPECT_THROW(destination = test_router{}, std::bad_alloc);
    // Transfer must succeed even with no room to allocate another router.
    EXPECT_EQ(address, destination.get());
    auto* transferred = source.get();
    destination = std::move(source);
    config = saved;
    EXPECT_EQ(transferred, destination.get());
    EXPECT_FALSE(source);
    EXPECT_EQ(1, test_router::alive_count);
}

// A throwing copy constructor must return the new chunk and preserve both owners.
TEST_F(router_slot_fixture, throwing_clone_rolls_back) {
    struct throwing_router final : test_router {
        throwing_router() = default;
        throwing_router(throwing_router&&) noexcept = default;
        throwing_router(const throwing_router&) { throw std::runtime_error("copy"); }
    };
    slot_t source, destination;
    source = throwing_router{};
    destination = test_router{};
    auto* address = destination.get();
    auto& arena = ace::core::arena::get_instance();
    const auto before = arena.stats().in_use_bytes;
    EXPECT_THROW(destination = source, std::runtime_error);
    EXPECT_EQ(before, arena.stats().in_use_bytes);
    EXPECT_EQ(address, destination.get());
    EXPECT_EQ(2, test_router::alive_count);
}

// A router can outlive the thread whose arena supplied its storage.
TEST_F(router_slot_fixture, owner_thread_can_exit_before_release) {
    slot_t destination;
    int alive = 0;
    std::thread([&] {
        slot_t source;
        source = address_router(alive);
        auto* address = source.get();
        destination.forward_from(source);
        EXPECT_EQ(address, destination.get());
    }).join();
    ASSERT_EQ(1, alive);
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
    auto* address = copy.get();
    slot_t moved(std::move(copy));
    EXPECT_EQ(address, moved.get());
    EXPECT_FALSE(copy);
    EXPECT_TRUE(moved->redirect({}));
}

// A router larger than a pool chunk uses the arena's transient path and stays put.
TEST_F(router_slot_fixture, transient_router_transfer_and_copy) {
    struct alignas(16) large_router final : test_router {
        std::byte padding[8192] {};
        bool redirect(ace::omni_node) override { return padding[8191] == std::byte{42}; }
    };
    auto& arena = ace::core::arena::get_instance();
    const auto baseline = arena.stats().malloc_count;
    {
        slot_t source, destination;
        large_router value;
        value.padding[8191] = std::byte{42};
        source = value;
        EXPECT_EQ(baseline + 1, arena.stats().malloc_count);
        auto* address = source.get();
        destination << source;
        EXPECT_FALSE(source);
        EXPECT_EQ(address, destination.get());
        // The last byte must survive both ownership transfer and independent cloning.
        source = destination;
        EXPECT_NE(source.get(), destination.get());
        EXPECT_EQ(baseline + 2, arena.stats().malloc_count);
        EXPECT_TRUE(source->redirect({}));
        EXPECT_TRUE(destination->redirect({}));
    }
    EXPECT_EQ(baseline, arena.stats().malloc_count);
    EXPECT_EQ(0, test_router::alive_count);
}

// A move-only final router with an adjusted interface address transfers without cloning.
TEST_F(router_slot_fixture, move_only_multiple_inheritance) {
    struct prefix { virtual ~prefix() = default; };
    struct router final : prefix, test_router {
        router() = default;
        router(router&&) noexcept = default;
        router(const router&) = delete;
    };
    slot_t source, destination;
    source = router{};
    auto* address = source.get();
    EXPECT_THROW(destination = source, std::logic_error);
    EXPECT_FALSE(destination);
    destination << source;
    EXPECT_EQ(address, destination.get());
    EXPECT_TRUE(destination->redirect({}));
    EXPECT_EQ(1, test_router::alive_count);
    destination.release();
    EXPECT_EQ(0, test_router::alive_count);
}

// Denying a large transient installation must preserve the previous router.
TEST_F(router_slot_fixture, transient_allocation_failure_preserves_owner) {
    struct large_router final : test_router { std::byte padding[8192] {}; };
    slot_t destination;
    destination = test_router{};
    auto* address = destination.get();
    auto& config = ace::cfg::g_config;
    const auto saved = config;
    config._max_allocation_size = 1;
    config._breach_memory_limit = false;
    EXPECT_THROW(destination = large_router{}, std::bad_alloc);
    config = saved;
    EXPECT_EQ(address, destination.get());
    EXPECT_EQ(1, test_router::alive_count);
}
