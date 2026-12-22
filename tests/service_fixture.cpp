#include <cstdint>
#include <thread>

#include "environment.h"

#include <ace/core/traits/service.h>

namespace {

struct local_test_service
    : ace::core::traits::service_traits<
          local_test_service,
          ace::core::service_spawn_mode::e_thread_local> {

    static bool ping() { return false; }
};

struct shared_test_service
    : ace::core::traits::service_traits<
          shared_test_service,
          ace::core::service_spawn_mode::e_thread_shared> {

    static bool ping() { return false; }
};

struct service_fixture : base_fixture {};

// Verifies inspect observes the touch-owned instance without scheduling it.
TEST_F(service_fixture, inspect_and_touch_share_instance_without_eager_respawn) {
    auto* const inspected = &local_test_service::inspect();

    // A pure inspection must not enqueue the polling coroutine; touch is the
    // explicit lifecycle operation that performs the first respawn.
    EXPECT_TRUE(ace::empty());
    auto* const touched = &local_test_service::touch(nullptr);
    EXPECT_EQ(inspected, touched);
    EXPECT_FALSE(ace::empty());

    ace::run();
    EXPECT_TRUE(ace::empty());
}

// Verifies thread-local services expose a distinct inspected instance per OS thread.
TEST_F(service_fixture, inspect_uses_distinct_thread_local_instances) {
    const auto current = reinterpret_cast<std::uintptr_t>(&local_test_service::inspect());
    std::uintptr_t worker = 0;

    std::thread thread([&worker] {
        worker = reinterpret_cast<std::uintptr_t>(&local_test_service::inspect());
    });
    thread.join();

    // Distinct addresses prove inspect follows the declared thread-local spawn
    // mode instead of returning a hidden process-wide singleton.
    EXPECT_NE(0U, worker);
    EXPECT_NE(current, worker);
}

// Verifies thread-shared services expose one inspected instance to every thread.
TEST_F(service_fixture, inspect_uses_one_thread_shared_instance) {
    const auto current = reinterpret_cast<std::uintptr_t>(&shared_test_service::inspect());
    std::uintptr_t worker = 0;

    std::thread thread([&worker] {
        worker = reinterpret_cast<std::uintptr_t>(&shared_test_service::inspect());
    });
    thread.join();

    // Shared mode must preserve one identity even when no service coroutine is
    // respawned by either inspecting thread.
    EXPECT_EQ(current, worker);
    EXPECT_TRUE(ace::empty());
}

} // namespace

#include <barrier>

namespace {
struct counting_service : ace::core::traits::service_traits<
    counting_service, ace::core::service_spawn_mode::e_thread_shared> {
    std::atomic<int> polls{};
    bool request_again{};
    bool ping() {
        ++polls;
        if (std::exchange(request_again, false)) touch();
        return false;
    }
};

// Verifies simultaneous touches publish exactly one service for each detached generation.
TEST_F(service_fixture, concurrent_touch_and_respawn) {
    auto& instance = counting_service::inspect();
    instance.polls = 0;
    for (int generation = 1; generation <= 3; ++generation) {
        std::barrier start(8);
        std::vector<std::jthread> workers;
        for (int i = 0; i < 8; ++i) {
            workers.emplace_back([&] {
                start.arrive_and_wait();
                EXPECT_EQ(&instance, &counting_service::touch());
            });
        }
        workers.clear();
        // Drain only after all contenders returned, so no poll can legitimately
        // detach the service between calls.
        ace::run();
        EXPECT_TRUE(ace::empty());
        EXPECT_EQ(generation, instance.polls.load());
    }
}

// Verifies failed publication rolls back the claim and a touch during ping is retained.
TEST_F(service_fixture, failed_start_and_touch_during_last_ping) {
    auto& instance = counting_service::inspect();
    instance.polls = 0;
    counting_service::set_respawn_for_testing([] { throw std::bad_alloc(); });
    EXPECT_THROW(counting_service::touch(), std::bad_alloc);
    counting_service::set_respawn_for_testing(nullptr);
    EXPECT_TRUE(ace::empty());
    instance.request_again = true;
    counting_service::touch();
    ace::run();
    EXPECT_EQ(2, instance.polls.load());
    EXPECT_TRUE(ace::empty());
}
}

namespace {
struct failing_service : ace::core::traits::service_traits<
    failing_service, ace::core::service_spawn_mode::e_thread_shared> {
    int calls{};
    bool ping() {
        if (++calls == 1) throw std::runtime_error("poll failure");
        return false;
    }
};

// Verifies an exception during polling releases the shared start claim for retry.
TEST_F(service_fixture, failed_poll_permits_restart) {
    auto& instance = failing_service::inspect();
    instance.calls = 0;
    failing_service::touch();
    ace::run();
    EXPECT_EQ(1, instance.calls);
    failing_service::touch();
    ace::run();
    EXPECT_EQ(2, instance.calls);
    EXPECT_TRUE(ace::empty());
}

struct local_counter : ace::core::traits::service_traits<
    local_counter, ace::core::service_spawn_mode::e_thread_local> {
    int calls{};
    bool ping() { ++calls; return false; }
};

// Verifies pre-run local touches always poll the caller's instance on runner zero.
TEST_F(service_fixture, null_target_preserves_local_affinity) {
    const auto previous = ace::cfg::g_config._runners_amount;
    ace::cfg::g_config._runners_amount = 3;
    ace::reload();
    auto& instance = local_counter::inspect();
    instance.calls = 0;
    for (int i = 1; i <= 5; ++i) {
        local_counter::touch(nullptr);
        ace::run();
        EXPECT_EQ(i, instance.calls);
    }
    ace::cfg::g_config._runners_amount = previous;
    ace::reload();
}
}

namespace {
struct retouched_local : ace::core::traits::service_traits<
    retouched_local, ace::core::service_spawn_mode::e_thread_local> {
    int calls{};
    ace::promise<bool> ping() {
        if (++calls == 1) {
            co_await ace::suspend{};
            touch(nullptr);
        }
        co_return false;
    }
};

// Verifies a local touch during a suspended final poll requests a fresh poll.
TEST_F(service_fixture, local_touch_during_async_poll) {
    auto& local = retouched_local::inspect();
    local.calls = 0;
    retouched_local::touch(nullptr);
    ace::run();
    EXPECT_EQ(2, local.calls);
    EXPECT_TRUE(ace::empty());
}
}
