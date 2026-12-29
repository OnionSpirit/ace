#include <algorithm>
#include <cstddef>
#include <array>
#include <barrier>
#include <cstdint>
#include <future>
#include <limits>
#include <list>
#include <new>
#include <thread>
#include <utility>
#include <vector>

#include <sys/uio.h>

#include "environment.h"

#include <ace/core/arena.h>
#include <ace/services/kernelic.h>

#include <nukes/dynamic/regular_freelist.h>

namespace {

// Returning threads update the pin count for every block while polling the
// publication fields. A shared line makes those reads contend on every release.
using returns = ace::core::extern_release_base;
static_assert(offsetof(returns, _references) / ACE_CACHE_LINE_SIZE
              != offsetof(returns, _pending) / ACE_CACHE_LINE_SIZE);
static_assert(offsetof(returns, _references) / ACE_CACHE_LINE_SIZE
              != offsetof(returns, _single) / ACE_CACHE_LINE_SIZE);

struct arena_fixture : ::testing::Test {
    std::size_t saved_max = 0;
    bool saved_breach = true;
    std::size_t saved_runners = 1;

    void SetUp() override {
        saved_max = ace::cfg::g_config._max_allocation_size;
        saved_breach = ace::cfg::g_config._breach_memory_limit;
        saved_runners = ace::cfg::g_config._runners_amount;
    }

    void TearDown() override {
        ace::cfg::g_config._max_allocation_size = saved_max;
        ace::cfg::g_config._breach_memory_limit = saved_breach;
        ace::cfg::g_config._runners_amount = saved_runners;
    }

    template <typename Function>
    static void on_fresh_arena(Function&& function) {
        std::thread(std::forward<Function>(function)).join();
    }
};

// Verifies that is_debug is true without NDEBUG and false when NDEBUG is defined.
TEST_F(arena_fixture, is_debug_matches_build_configuration) {
#ifdef NDEBUG
    EXPECT_FALSE(is_debug);
#else
    EXPECT_TRUE(is_debug);
#endif
}

ace::promise<int> arena_valued_coroutine() {
    co_return 42;
}

struct alignas(256) arena_node_payload {
    std::byte value {};
};

// Verifies pooled accounting, alignment, and retention for one small allocation.
TEST_F(arena_fixture, small_alloc_served_from_pool) {
    ace::cfg::g_config._max_allocation_size = 0;
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        const auto baseline = arena.stats();
        void* pointer = arena.allocate(100);
        const auto allocated = arena.stats();

        EXPECT_NE(nullptr, pointer);
        EXPECT_EQ(0u, reinterpret_cast<std::uintptr_t>(pointer) % 16);
        // 100 bytes plus the header round up to the 128-byte pool class.
        EXPECT_EQ(128u, allocated.in_use_bytes);
        EXPECT_EQ(0u, allocated.malloc_count);
        EXPECT_GT(allocated.pool_held_bytes, 0u);
        EXPECT_GT(allocated.live_system_chunks, baseline.live_system_chunks);

        arena.deallocate(pointer, 100);
        const auto released = arena.stats();
        EXPECT_EQ(0u, released.in_use_bytes);
        // Pool storage is retained until arena destruction rather than returned now.
        EXPECT_EQ(allocated.pool_held_bytes, released.pool_held_bytes);
        EXPECT_EQ(allocated.live_system_chunks, released.live_system_chunks);
    });
}

// A rejected PMR request must leave no phantom pool bytes or system blocks, even after retry.
TEST_F(arena_fixture, failed_pool_allocation_preserves_accounting) {
    ace::cfg::g_config._max_allocation_size = 0;
    const auto baseline = ace::core::arena::live_system_chunks.load();
    on_fresh_arena([] {
        auto& owner = ace::core::arena::get_instance();
        // The pool may already own bookkeeping storage. Count only the failed request.
        const auto before = owner.stats();
        owner.fail_next_pool_for_testing();
        void* block = nullptr;
        EXPECT_THROW(block = owner.allocate(112), std::bad_alloc);
        if (block) {
            owner.deallocate(block, 112);
            return;
        }
        const auto rejected = owner.stats();
        EXPECT_EQ(before.in_use_bytes, rejected.in_use_bytes);
        EXPECT_EQ(before.pool_held_bytes, rejected.pool_held_bytes);
        EXPECT_EQ(before.live_system_chunks, rejected.live_system_chunks);

        // Retry the same class. The successful request must be charged exactly once.
        ASSERT_NO_THROW(block = owner.allocate(112));
        ASSERT_NE(nullptr, block);
        const auto allocated = owner.stats();
        EXPECT_EQ(before.in_use_bytes + 128, allocated.in_use_bytes);
        EXPECT_GT(allocated.pool_held_bytes, before.pool_held_bytes);
        EXPECT_GT(allocated.live_system_chunks, before.live_system_chunks);
        owner.deallocate(block, 112);
        EXPECT_EQ(before.in_use_bytes, owner.stats().in_use_bytes);
    });
    // Thread exit releases all upstream blocks, including the pool's bookkeeping.
    EXPECT_EQ(baseline, ace::core::arena::live_system_chunks.load());
}

// Verifies that an allocation above 4096 bytes uses and releases transient storage.
TEST_F(arena_fixture, big_alloc_goes_to_malloc) {
    ace::cfg::g_config._max_allocation_size = 0;
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        const auto baseline = arena.stats();
        void* pointer = arena.allocate(5000);
        const auto allocated = arena.stats();

        EXPECT_NE(nullptr, pointer);
        EXPECT_EQ(0u, reinterpret_cast<std::uintptr_t>(pointer) % 16);
        EXPECT_EQ(1u, allocated.malloc_count);
        EXPECT_EQ(baseline.pool_held_bytes, allocated.pool_held_bytes);
        // 5000 bytes plus the header round up to 5024 bytes.
        EXPECT_EQ(5024u, allocated.in_use_bytes - baseline.in_use_bytes);
        EXPECT_EQ(baseline.live_system_chunks + 1, allocated.live_system_chunks);

        arena.deallocate(pointer, 5000);
        const auto released = arena.stats();
        EXPECT_EQ(0u, released.malloc_count);
        EXPECT_EQ(0u, released.in_use_bytes - baseline.in_use_bytes);
        EXPECT_EQ(baseline.live_system_chunks, released.live_system_chunks);
    });
}

// Verifies that a freed pooled chunk is reused without growing upstream storage.
TEST_F(arena_fixture, chunk_reuse_after_free) {
    ace::cfg::g_config._max_allocation_size = 0;
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        void* first = arena.allocate(100);
        arena.deallocate(first, 100);
        const auto before_reuse = arena.stats();
        void* reused = arena.allocate(100);
        const auto after_reuse = arena.stats();

        // Address equality directly observes reuse of the returned pool chunk.
        EXPECT_EQ(first, reused);
        EXPECT_EQ(before_reuse.pool_held_bytes, after_reuse.pool_held_bytes);
        EXPECT_EQ(before_reuse.live_system_chunks, after_reuse.live_system_chunks);
        arena.deallocate(reused, 100);
    });
}

// Verifies that all small size classes retain freed memory until arena destruction.
TEST_F(arena_fixture, pool_never_returns_to_system) {
    ace::cfg::g_config._max_allocation_size = 0;
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        const auto baseline = arena.stats();
        const std::size_t sizes[] = {32, 64, 128, 256, 512, 1024, 2048, 4080};

        std::vector<void*> chunks;
        for (const auto size : sizes)
            chunks.push_back(arena.allocate(size));
        const auto allocated = arena.stats();
        EXPECT_GT(allocated.live_system_chunks, baseline.live_system_chunks);

        for (void* pointer : chunks)
            arena.deallocate(pointer, 0);
        const auto released = arena.stats();
        EXPECT_EQ(0u, released.in_use_bytes);
        EXPECT_EQ(allocated.live_system_chunks, released.live_system_chunks);

        std::vector<void*> reused;
        for (const auto size : sizes)
            reused.push_back(arena.allocate(size));
        const auto reallocated = arena.stats();
        // A second pass must be served entirely from retained pool storage.
        EXPECT_EQ(released.live_system_chunks, reallocated.live_system_chunks);
        EXPECT_EQ(released.pool_held_bytes, reallocated.pool_held_bytes);
        for (void* pointer : reused)
            arena.deallocate(pointer, 0);
    });
}

// Verifies that arena::get_instance returns one distinct singleton per thread.
TEST_F(arena_fixture, arena_is_thread_local) {
    auto& main_arena = ace::core::arena::get_instance();
    void* worker_arena = nullptr;
    std::thread worker([&worker_arena] {
        worker_arena = &ace::core::arena::get_instance();
    });
    worker.join();

    EXPECT_NE(&main_arena, worker_arena);
    EXPECT_EQ(&main_arena, &ace::core::arena::get_instance());
}

// Verifies that a foreign pooled free returns to and is reused by its owner arena.
TEST_F(arena_fixture, cross_thread_free_returns_to_owner) {
    ace::cfg::g_config._max_allocation_size = 0;
    std::promise<void*> chunk_ready;
    std::promise<void> freed;
    auto chunk_future = chunk_ready.get_future();
    auto freed_future = freed.get_future();

    std::thread owner([&] {
        auto& arena = ace::core::arena::get_instance();
        void* first = arena.allocate(256);
        chunk_ready.set_value(first);
        freed_future.wait();
        void* reused = arena.allocate(256);
        // max=0 drains the foreign-release channel before this allocation.
        EXPECT_EQ(first, reused);
        arena.deallocate(reused, 256);
    });
    std::thread foreign([&] {
        ace::core::arena::get_instance().deallocate(chunk_future.get(), 256);
        freed.set_value();
    });
    owner.join();
    foreign.join();
}

// Verifies owner operation accounting and PMR retention without assuming a library-specific overhead.
TEST_F(arena_fixture, owner_operation_and_upstream_accounting) {
    for (auto limit : {0u, 65536u}) {
        ace::cfg::g_config._max_allocation_size = limit;
        on_fresh_arena([] {
            auto& owner = ace::core::arena::get_instance();
            const auto initial = owner.stats();
            auto* p = owner.allocate(128);
            const auto allocated = owner.stats();
            EXPECT_EQ(initial.op_counter + 1, allocated.op_counter);
            EXPECT_GE(allocated.pool_held_bytes, allocated.in_use_bytes);
            owner.deallocate(p, 128);
            const auto released = owner.stats();
            EXPECT_EQ(initial.op_counter + 2, released.op_counter);
            EXPECT_EQ(initial.in_use_bytes, released.in_use_bytes);
            EXPECT_EQ(allocated.pool_held_bytes, released.pool_held_bytes);
            EXPECT_EQ(allocated.live_system_chunks, released.live_system_chunks);
        });
    }
}

// More producers than return stacks race repeated owner drains, then publish a final batch.
TEST_F(arena_fixture, concurrent_foreign_returns_drain_every_chunk) {
    ace::cfg::g_config._max_allocation_size = 0;
    const auto baseline = ace::core::arena::live_system_chunks.load();
    on_fresh_arena([] {
        constexpr std::size_t producers = 16;
        constexpr std::size_t batch = 128;
        std::barrier phase(producers + 1);
        std::array<std::array<void*, batch>, producers> blocks;
        auto& owner = ace::core::arena::get_instance();
        std::vector<std::jthread> workers;
        for (auto& row : blocks) {
            workers.emplace_back([&phase, &row] {
                auto& local = ace::core::arena::get_instance();
                for (int round = 0; round < 8; ++round) {
                    phase.arrive_and_wait();
                    for (void* block : row) local.deallocate(block, 0);
                    phase.arrive_and_wait();
                }
            });
        }
        for (int round = 0; round < 8; ++round) {
            for (auto& row : blocks)
                for (auto& block : row) block = owner.allocate(144);
            phase.arrive_and_wait();
            // The final round leaves every producer's stack for a single drain.
            if (round != 7) {
                for (std::size_t i = 0; i < batch; ++i)
                    owner.deallocate(owner.allocate(32), 0);
            }
            phase.arrive_and_wait();
            // After the barrier, even a return racing the last detach must be visible.
            owner.deallocate(owner.allocate(32), 0);
            EXPECT_EQ(0u, owner.stats().in_use_bytes) << round;
        }
    });
    EXPECT_EQ(baseline, ace::core::arena::live_system_chunks.load());
}

// Verifies the release-channel drain cadence at N=2 and above the memory limit.
TEST_F(arena_fixture, channel_drain_cadence) {
    ace::cfg::g_config._max_allocation_size = 20 * 4096;
    ace::cfg::g_config._runners_amount = 1;
    std::promise<void*> chunk_ready;
    std::promise<void> freed;
    auto chunk_future = chunk_ready.get_future();
    auto freed_future = freed.get_future();

    std::thread owner([&] {
        auto& arena = ace::core::arena::get_instance();
        constexpr auto size = 4080u;
        std::vector<void*> chunks;
        for (int i = 0; i < 8; ++i)
            chunks.push_back(arena.allocate(size));
        // The first allocation counts even when occupancy was zero. Keep N=2
        // through operations 9..11 by choosing a 20-chunk limit.
        EXPECT_EQ(8u, arena.stats().op_counter);
        const auto initial_drains = arena.stats().drain_count;

        void* foreign_chunk = arena.allocate(size);
        EXPECT_EQ(initial_drains, arena.stats().drain_count);
        chunk_ready.set_value(foreign_chunk);
        freed_future.wait();

        void* reused = arena.allocate(size);
        EXPECT_EQ(initial_drains + 1, arena.stats().drain_count);
        EXPECT_EQ(foreign_chunk, reused);
        void* next = arena.allocate(size);
        // The next odd cadence operation must not drain again.
        EXPECT_EQ(initial_drains + 1, arena.stats().drain_count);

        arena.deallocate(reused, size);
        arena.deallocate(next, size);
        for (void* pointer : chunks)
            arena.deallocate(pointer, size);
    });
    std::thread foreign([&] {
        ace::core::arena::get_instance().deallocate(chunk_future.get(), 4080);
        freed.set_value();
    });
    owner.join();
    foreign.join();

    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        void* first = arena.allocate(256);
        void* second = arena.allocate(256);
        const auto drains = arena.stats().drain_count;
        // Even after the first return, max/occupied truncates to zero. The
        // effective interval must be one, including on deallocation.
        ace::cfg::g_config._max_allocation_size = 1;
        arena.deallocate(first, 256);
        EXPECT_EQ(drains + 1, arena.stats().drain_count);
        arena.deallocate(second, 256);
        EXPECT_EQ(0u, arena.stats().in_use_bytes);
    });
}

// Verifies that max=0 drains the foreign-release channel before every allocation.
TEST_F(arena_fixture, limit_zero_drains_every_alloc) {
    ace::cfg::g_config._max_allocation_size = 0;
    std::promise<void*> chunk_ready;
    std::promise<void> freed;
    auto chunk_future = chunk_ready.get_future();
    auto freed_future = freed.get_future();

    std::thread owner([&] {
        auto& arena = ace::core::arena::get_instance();
        constexpr auto size = 256u;
        void* first = arena.allocate(size);
        chunk_ready.set_value(first);
        freed_future.wait();
        void* reused = arena.allocate(size);
        EXPECT_EQ(2u, arena.stats().op_counter);
        EXPECT_EQ(2u, arena.stats().drain_count);
        EXPECT_EQ(first, reused);
        arena.deallocate(reused, size);
    });
    std::thread foreign([&] {
        ace::core::arena::get_instance().deallocate(chunk_future.get(), 256);
        freed.set_value();
    });
    owner.join();
    foreign.join();
}

// Verifies the occupied=0 drain branch and subsequent utilization cadence.
TEST_F(arena_fixture, occupied_zero_drains_every_alloc) {
    ace::cfg::g_config._max_allocation_size = 65536;
    std::promise<void*> chunk_ready;
    std::promise<void> freed;
    auto chunk_future = chunk_ready.get_future();
    auto freed_future = freed.get_future();

    std::thread owner([&] {
        auto& arena = ace::core::arena::get_instance();
        constexpr auto size = 256u;
        void* foreign_chunk = arena.allocate(size);
        EXPECT_EQ(1u, arena.stats().drain_count);
        chunk_ready.set_value(foreign_chunk);
        freed_future.wait();

        void* local = arena.allocate(size);
        EXPECT_EQ(1u, arena.stats().drain_count);
        // The second operation does not drain, so it cannot reuse foreign_chunk.
        EXPECT_NE(foreign_chunk, local);
        arena.deallocate(local, size);
    });
    std::thread foreign([&] {
        ace::core::arena::get_instance().deallocate(chunk_future.get(), 256);
        freed.set_value();
    });
    owner.join();
    foreign.join();
}

// Verifies transient fallback, bad_alloc policy, and requested-size limit checks.
TEST_F(arena_fixture, limit_breach_fallback_malloc) {
    const auto baseline_chunks = ace::core::arena::live_system_chunks.load();
    ace::cfg::g_config._max_allocation_size = 4096;
    ace::cfg::g_config._runners_amount = 1;
    ace::cfg::g_config._breach_memory_limit = true;
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        constexpr auto size = 4080u;
        void* pooled = arena.allocate(size);
        const auto before_breach = arena.stats();
        void* transient = arena.allocate(size);
        const auto breached = arena.stats();

        EXPECT_EQ(1u, breached.malloc_count);
        EXPECT_EQ(before_breach.pool_held_bytes, breached.pool_held_bytes);
        EXPECT_EQ(before_breach.live_system_chunks + 1, breached.live_system_chunks);
        arena.deallocate(transient, size);
        EXPECT_EQ(0u, arena.stats().malloc_count);
        EXPECT_EQ(breached.live_system_chunks - 1, arena.stats().live_system_chunks);
        arena.deallocate(pooled, size);
        EXPECT_EQ(0u, arena.stats().in_use_bytes);
    });
    EXPECT_EQ(baseline_chunks, ace::core::arena::live_system_chunks.load());

    ace::cfg::g_config._breach_memory_limit = false;
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        constexpr auto size = 4080u;
        void* first = arena.allocate(size);
        EXPECT_THROW(static_cast<void>(arena.allocate(size)), std::bad_alloc);
        arena.deallocate(first, size);
    });

    ace::cfg::g_config._max_allocation_size = 4096;
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        void* first = arena.allocate(3000);
        // occupied is below the limit, but occupied + requested exceeds it.
        EXPECT_THROW(static_cast<void>(arena.allocate(2000)), std::bad_alloc);
        arena.deallocate(first, 3000);
    });
}

// Verifies that thread exit releases pooled, queued, and transient arena storage.
TEST_F(arena_fixture, destructor_returns_everything) {
    const auto baseline_chunks = ace::core::arena::live_system_chunks.load();
    std::promise<void*> chunk_ready;
    std::promise<void> freed;
    auto chunk_future = chunk_ready.get_future();
    auto freed_future = freed.get_future();

    std::thread owner([&] {
        auto& arena = ace::core::arena::get_instance();
        constexpr auto size = 4080u;
        std::vector<void*> chunks;
        for (int i = 0; i < 8; ++i)
            chunks.push_back(arena.allocate(size));
        for (void* pointer : chunks)
            arena.deallocate(pointer, size);
        void* transient = arena.allocate(5000);
        arena.deallocate(transient, 5000);
        void* queued = arena.allocate(size);
        chunk_ready.set_value(queued);
        freed_future.wait();
    });
    std::thread foreign([&] {
        ace::core::arena::get_instance().deallocate(chunk_future.get(), 4080);
        freed.set_value();
    });
    owner.join();
    foreign.join();

    EXPECT_EQ(baseline_chunks, ace::core::arena::live_system_chunks.load());
}

// Verifies that outstanding pooled and transient chunks keep owner storage alive after thread exit.
TEST_F(arena_fixture, owner_storage_outlives_departed_thread) {
    ace::cfg::g_config._max_allocation_size = 0;
    // Initialize the releasing thread's arena before taking the process-wide
    // baseline: libstdc++ may obtain a pool bookkeeping block eagerly.
    auto& foreign = ace::core::arena::get_instance();
    const auto baseline_chunks = ace::core::arena::live_system_chunks.load();
    std::promise<std::array<void*, 2>> chunks_ready;
    auto chunks_future = chunks_ready.get_future();
    std::thread owner([&] {
        auto& arena = ace::core::arena::get_instance();
        chunks_ready.set_value({arena.allocate(256), arena.allocate(5000)});
    });
    owner.join();

    const auto chunks = chunks_future.get();
    EXPECT_GT(ace::core::arena::live_system_chunks.load(), baseline_chunks);
    foreign.deallocate(chunks[0], 256);
    foreign.deallocate(chunks[1], 5000);
    EXPECT_EQ(baseline_chunks, ace::core::arena::live_system_chunks.load());
}

// Verifies that a coroutine frame is allocated and released through its thread's arena.
TEST_F(arena_fixture, promise_traits_uses_arena) {
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        const auto baseline = arena.stats();
        {
            auto coroutine = arena_valued_coroutine();
            const auto allocated = arena.stats();
            EXPECT_GT(allocated.in_use_bytes, baseline.in_use_bytes);
            EXPECT_GE(allocated.pool_held_bytes, baseline.pool_held_bytes);
            EXPECT_EQ(0u, allocated.malloc_count);
            // The frame includes an aligned control block before the promise.
            EXPECT_EQ(0u, reinterpret_cast<std::uintptr_t>(coroutine._coroutine.address()) % 16);
        }
        // An isolated arena excludes deferred frees from earlier tests.
        EXPECT_EQ(baseline.in_use_bytes, arena.stats().in_use_bytes);
    });
}

// Verifies deferred owner accounting after a foreign transient free.
TEST_F(arena_fixture, foreign_transient_free_updates_owner_accounting) {
    ace::cfg::g_config._max_allocation_size = 0;
    std::promise<void*> chunk_ready;
    std::promise<void> freed;
    auto chunk_future = chunk_ready.get_future();
    auto freed_future = freed.get_future();

    std::thread owner([&] {
        auto& arena = ace::core::arena::get_instance();
        void* transient = arena.allocate(5000);
        EXPECT_EQ(5024u, arena.stats().in_use_bytes);
        EXPECT_EQ(1u, arena.stats().malloc_count);
        chunk_ready.set_value(transient);
        freed_future.wait();

        const auto pending = arena.stats();
        EXPECT_EQ(0u, pending.malloc_count);
        EXPECT_EQ(5024u, pending.in_use_bytes);
        void* local = arena.allocate(100);
        // The allocation drains released_bytes before adding its own 128 bytes.
        EXPECT_EQ(128u, arena.stats().in_use_bytes);
        EXPECT_EQ(0u, arena.stats().malloc_count);
        arena.deallocate(local, 100);
    });
    std::thread foreign([&] {
        ace::core::arena::get_instance().deallocate(chunk_future.get(), 5000);
        freed.set_value();
    });
    owner.join();
    foreign.join();
}

// Verifies typed pooled and transient allocations through arena::allocate_as.
TEST_F(arena_fixture, typed_allocation_uses_arena) {
    ace::cfg::g_config._max_allocation_size = 0;
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        const auto baseline = arena.stats();
        auto* small = arena.allocate_as<std::uint64_t>(8);
        auto* large = arena.allocate_as<std::byte>(5000);
        ASSERT_NE(nullptr, small);
        ASSERT_NE(nullptr, large);
        EXPECT_EQ(0u, reinterpret_cast<std::uintptr_t>(small) % alignof(std::uint64_t));
        EXPECT_GT(arena.stats().in_use_bytes, baseline.in_use_bytes);
        EXPECT_EQ(1u, arena.stats().malloc_count);

        arena.deallocate_as(small, 8);
        arena.deallocate_as(large, 5000);
        EXPECT_EQ(baseline.in_use_bytes, arena.stats().in_use_bytes);
        EXPECT_EQ(0u, arena.stats().malloc_count);
    });
}

// Verifies overflow checks for element count, chunk header and alignment padding.
TEST_F(arena_fixture, typed_allocation_overflow) {
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        const auto count = std::numeric_limits<std::size_t>::max() / sizeof(std::uint64_t) + 1;
        EXPECT_THROW(
            static_cast<void>(arena.allocate_as<std::uint64_t>(count)),
            std::bad_array_new_length);
        constexpr auto max_payload = std::numeric_limits<std::size_t>::max() - ace::core::arena::kHeaderSize;
        // The second size fits with its header, but is one byte too large to round up.
        EXPECT_THROW(static_cast<void>(arena.allocate(max_payload + 1)), std::bad_alloc);
        EXPECT_THROW(static_cast<void>(arena.allocate(max_payload - (ace::core::arena::kAlignment - 2))),
                     std::bad_alloc);
        // Detection occurs before arena accounting changes.
        EXPECT_EQ(0u, arena.stats().in_use_bytes);
    });
}

// Verifies ACE configures Nukes to use its durable node arena with over-aligned storage.
TEST_F(arena_fixture, nukes_node_allocator_uses_durable_arena_and_preserves_overalignment) {
    ASSERT_TRUE(ace::core::configure_nukes_node_allocator());
    const auto baseline = ace::core::nukes_node_arena::outstanding_bytes();
    {
        nukes::dynamic::reg_freelist<arena_node_payload> freelist;
        arena_node_payload* payload = nullptr;
        ASSERT_TRUE(freelist.capture(payload));
        ASSERT_NE(nullptr, payload);
        EXPECT_EQ(0u, reinterpret_cast<std::uintptr_t>(payload) % alignof(arena_node_payload));
        ASSERT_TRUE(freelist.release(payload));
        EXPECT_GT(ace::core::nukes_node_arena::outstanding_bytes(), baseline);
    }
    EXPECT_EQ(baseline, ace::core::nukes_node_arena::outstanding_bytes());
}

// Verifies arena_allocator storage and contents in a node-based standard container.
TEST_F(arena_fixture, arena_allocator_list_storage) {
    ace::cfg::g_config._max_allocation_size = 0;
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        const auto baseline = arena.stats();
        {
            std::list<int, ace::core::arena_allocator<int>> values;
            for (int i = 0; i < 32; ++i)
                values.push_back(i);
            EXPECT_EQ(32u, values.size());
            EXPECT_EQ(0, values.front());
            EXPECT_EQ(31, values.back());
            EXPECT_GT(arena.stats().in_use_bytes, baseline.in_use_bytes);
        }
        EXPECT_EQ(baseline.in_use_bytes, arena.stats().in_use_bytes);
    });
}

// Verifies that kernel iovec helpers allocate from the same singleton arena.
TEST_F(arena_fixture, iovec_uses_shared_arena) {
    ace::cfg::g_config._max_allocation_size = 0;
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        const auto baseline = arena.stats();
        auto* data_iovec = ace::services::kernel_controller::iovec_allocate(64);
        auto* array_iovec = ace::services::kernel_controller::iovec_pool_allocate(300);
        EXPECT_GT(arena.stats().in_use_bytes, baseline.in_use_bytes);
        // The 300-iovec array is larger than 4096 bytes and is transient.
        EXPECT_EQ(1u, arena.stats().malloc_count);

        ace::services::kernel_controller::iovec_deallocate(data_iovec);
        ace::services::kernel_controller::iovec_pool_deallocate(array_iovec, 300);
        EXPECT_EQ(baseline.in_use_bytes, arena.stats().in_use_bytes);
    });
}

// Verifies cross-thread return and owner-side reuse of iovec backing storage.
TEST_F(arena_fixture, cross_thread_iovec_release) {
    ace::cfg::g_config._max_allocation_size = 0;
    std::promise<::iovec*> chunk_ready;
    std::promise<void> freed;
    auto chunk_future = chunk_ready.get_future();
    auto freed_future = freed.get_future();

    std::thread owner([&] {
        auto* first = ace::services::kernel_controller::iovec_allocate(64);
        chunk_ready.set_value(first);
        freed_future.wait();
        auto* reused = ace::services::kernel_controller::iovec_allocate(64);
        // Address equality proves the owner drained and reused the foreign return.
        EXPECT_EQ(first, reused);
        ace::services::kernel_controller::iovec_deallocate(reused);
    });
    std::thread foreign([&] {
        ace::services::kernel_controller::iovec_deallocate(chunk_future.get());
        freed.set_value();
    });
    owner.join();
    foreign.join();
}

} // namespace

namespace {
// Verify the last local return is reused only after a fresh limit check.
TEST_F(arena_fixture, last_local_chunk_obeys_updated_limit) {
    ace::cfg::g_config._max_allocation_size = 0;
    ace::cfg::g_config._breach_memory_limit = false;
    ace::cfg::g_config._runners_amount = 1;
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        auto* first = arena.allocate(100);
        auto* last = arena.allocate(100);
        arena.deallocate(first, 100);
        arena.deallocate(last, 100);
        EXPECT_EQ(0u, arena.stats().in_use_bytes);

        // A hit must respect a lowered limit without losing the cached block.
        ace::cfg::g_config._max_allocation_size = 127;
        EXPECT_THROW(static_cast<void>(arena.allocate(100)), std::bad_alloc);
        ace::cfg::g_config._max_allocation_size = 128;
        auto* reused = arena.allocate(112);
        EXPECT_EQ(last, reused);
        EXPECT_EQ(128u, arena.stats().in_use_bytes);
        EXPECT_THROW(static_cast<void>(arena.allocate(1)), std::bad_alloc);
        arena.deallocate(reused, 112);
        EXPECT_EQ(0u, arena.stats().in_use_bytes);
    });
}

// Small bursts reuse the exact-size stack and restore ownership before a foreign return.
TEST_F(arena_fixture, small_burst_reuses_chunks_before_foreign_return) {
    ace::cfg::g_config._max_allocation_size = 0;
    const auto baseline = ace::core::arena::live_system_chunks.load();
    on_fresh_arena([] {
        auto& owner = ace::core::arena::get_instance();
        std::array<void*, 129> blocks{};
        for (auto& block : blocks) block = owner.allocate(48);
        for (auto* block : blocks) owner.deallocate(block, 48);
        EXPECT_EQ(0u, owner.stats().in_use_bytes);

        // The extra return must go to PMR without displacing any of the 128 cached blocks.
        std::array<void*, 128> reused{};
        for (std::size_t i = 0; i < reused.size(); ++i)
            reused[i] = owner.allocate(48);
        EXPECT_TRUE(std::equal(reused.begin(), reused.end(), blocks.rbegin() + 1));
        EXPECT_EQ(128u * 64, owner.stats().in_use_bytes);
        std::thread([&] {
            auto& other = ace::core::arena::get_instance();
            for (auto* p : reused) other.deallocate(p, 48);
        }).join();
        // With no memory limit the next allocation drains every foreign return.
        auto* p = owner.allocate(1);
        EXPECT_EQ(32u, owner.stats().in_use_bytes);
        owner.deallocate(p, 1);
    });
    EXPECT_EQ(baseline, ace::core::arena::live_system_chunks.load());
}

// Each small bin keeps its last return independently of adjacent size classes.
TEST_F(arena_fixture, small_bins_keep_exact_size) {
    ace::cfg::g_config._max_allocation_size = 0;
    const auto baseline = ace::core::arena::live_system_chunks.load();
    on_fresh_arena([] {
        auto& owner = ace::core::arena::get_instance();
        std::array<void*, 3> first{}, last{};
        for (std::size_t i = 0; i < first.size(); ++i) {
            // Both ends of the payload interval round to the same header-inclusive size.
            first[i] = owner.allocate(16 * i + 1);
            last[i] = owner.allocate(16 * (i + 1));
        }
        EXPECT_EQ(2u * (32 + 48 + 64), owner.stats().in_use_bytes);
        for (auto* p : first) owner.deallocate(p, 0);
        for (auto* p : last) owner.deallocate(p, 0);
        EXPECT_EQ(0u, owner.stats().in_use_bytes);
        for (std::size_t i = last.size(); i-- > 0;) {
            auto* p = owner.allocate(16 * i + 1);
            EXPECT_EQ(last[i], p);
            EXPECT_EQ(32 + 16 * i, owner.stats().in_use_bytes);
            owner.deallocate(p, 0);
        }
    });
    // Every bin must release its lifetime references at thread exit.
    EXPECT_EQ(baseline, ace::core::arena::live_system_chunks.load());
}

// Reserving lifetime references in batches must not affect allocation accounting or retain an exited owner.
TEST_F(arena_fixture, local_returns_reuse_lifetime_references) {
    ace::cfg::g_config._max_allocation_size = 0;
    const auto baseline = ace::core::arena::live_system_chunks.load();
    // A fresh owner starts immediately below, at or above the 64-reference refill boundary.
    for (const auto count : {63u, 64u, 65u, 129u}) {
        on_fresh_arena([count] {
            auto& owner = ace::core::arena::get_instance();
            std::vector<void*> blocks(count);
            for (int pass = 0; pass < 3; ++pass) {
                for (std::size_t i = 0; i < count; ++i)
                    blocks[i] = owner.allocate(i % 2 ? 5000 : 112);
                // Cached chunks keep their references. A local transient return frees
                // the allocation immediately and leaves its reference for the next request.
                EXPECT_EQ(count / 2, owner.stats().malloc_count);
                for (std::size_t i = 0; i < count; ++i)
                    owner.deallocate(blocks[i], i % 2 ? 5000 : 112);
                EXPECT_EQ(0u, owner.stats().in_use_bytes);
                EXPECT_EQ(0u, owner.stats().malloc_count);
            }
        });
        // Even a partially consumed reservation must disappear on thread exit.
        EXPECT_EQ(baseline, ace::core::arena::live_system_chunks.load());
    }
}

// A cached block must neither retain an exited owner nor consume foreign references.
TEST_F(arena_fixture, cached_chunk_and_concurrent_foreign_releases) {
    ace::cfg::g_config._max_allocation_size = 0;
    auto& local = ace::core::arena::get_instance();
    const auto baseline = ace::core::arena::live_system_chunks.load();
    for (int pass = 0; pass < 16; ++pass) {
        std::promise<std::array<void*, 3>> ready;
        auto incoming = ready.get_future();
        std::thread owner([&] {
            auto& arena = ace::core::arena::get_instance();
            auto* pooled = arena.allocate(112);
            arena.deallocate(pooled, 112);
            auto* transferred = arena.allocate(112);
            auto* transient = arena.allocate(5000);
            auto* retained = arena.allocate(256);
            // Return enough frames to leave more than one batch of unused references
            // alongside the three live references when retirement races the consumers.
            std::array<void*, 151> cached {};
            for (auto& frame : cached) frame = arena.allocate(304);
            for (auto* frame : cached) arena.deallocate(frame, 304);
            // Retire a full small bin as well as the larger frame ring while
            // foreign threads may still be returning outstanding allocations.
            for (auto& block : cached) block = arena.allocate(48);
            for (auto* block : cached) arena.deallocate(block, 48);
            ready.set_value({transferred, transient, retained});
        });
        auto chunks = incoming.get();
        // Two releases can race retirement. The third pins the owner until join.
        std::thread other([&] { ace::core::arena::get_instance().deallocate(chunks[1], 5000); });
        local.deallocate(chunks[0], 112);
        other.join();
        owner.join();
        EXPECT_GT(ace::core::arena::live_system_chunks.load(), baseline);
        local.deallocate(chunks[2], 256);
        EXPECT_EQ(baseline, ace::core::arena::live_system_chunks.load());
    }
}
}

namespace {
// A TLS holder may use a still-pinned arena after retirement without leaving spare references.
TEST_F(arena_fixture, late_tls_return_does_not_repopulate_retired_cache) {
    ace::cfg::g_config._max_allocation_size = 0;
    auto& local = ace::core::arena::get_instance();
    const auto baseline = ace::core::arena::live_system_chunks.load();
    for (const auto size : {112u, 5000u}) {
        for (const bool keep_foreign : {false, true}) {
            for (const auto extra_size : {0u, 112u, 5000u}) {
                void* remaining = nullptr;
                std::thread owner([&] {
                    struct holder {
                        ace::core::arena* storage {};
                        void* payload {};
                        std::size_t extra_size {};
                        ~holder() {
                            // The old payload pins storage during this allocation. Drop it
                            // first so only the new chunk or a foreign holder can keep it alive.
                            void* extra = extra_size ? storage->allocate(extra_size) : nullptr;
                            storage->deallocate(payload, 0);
                            if (extra) storage->deallocate(extra, extra_size);
                        }
                    };
                    // Register this destructor first. The live chunk pins storage
                    // without calling get_instance() after its TLS owner is gone.
                    static thread_local holder late;
                    auto& earlier = late;
                    earlier.storage = &ace::core::arena::get_instance();
                    earlier.payload = earlier.storage->allocate(size);
                    earlier.extra_size = extra_size;
                    if (keep_foreign) remaining = earlier.storage->allocate(256);
                });
                owner.join();
                if (remaining) local.deallocate(remaining, 256);
                EXPECT_EQ(baseline, ace::core::arena::live_system_chunks.load());
            }
        }
    }
}
}

namespace {
// Reusing storage for a different type must honor fallback and start a fresh payload lifetime.
TEST_F(arena_fixture, typed_reuse_after_transient_fallback) {
    ace::cfg::g_config._max_allocation_size = 0;
    ace::cfg::g_config._breach_memory_limit = true;
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        auto* raw = arena.allocate_as<std::byte>(sizeof(iovec));
        raw[0] = std::byte{1};
        arena.deallocate_as(raw, sizeof(iovec));
        ace::cfg::g_config._max_allocation_size = 1;
        auto* overflow = arena.allocate_as<iovec>();
        EXPECT_EQ(1u, arena.stats().malloc_count);
        arena.deallocate_as(overflow);
        // Fallback must leave the reusable pool entry intact.
        ace::cfg::g_config._max_allocation_size = 0;
        auto* typed = arena.allocate_as<iovec>();
        EXPECT_EQ(static_cast<void*>(raw), static_cast<void*>(typed));
        typed->iov_base = typed;
        typed->iov_len = sizeof(iovec);
        EXPECT_EQ(typed, typed->iov_base);
        EXPECT_EQ(sizeof(iovec), typed->iov_len);
        arena.deallocate_as(typed);
        EXPECT_EQ(0u, arena.stats().in_use_bytes);
    });
}
}

// A transient chunk must respect the same hard budget as a pooled allocation.
TEST_F(arena_fixture, large_allocation_respects_hard_limit) {
    ace::cfg::g_config._runners_amount = 1;
    ace::cfg::g_config._breach_memory_limit = false;
    ace::cfg::g_config._max_allocation_size = 8192;
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        void* unexpected = nullptr;
        // The header places an otherwise exact-fit payload over budget.
        EXPECT_THROW(unexpected = arena.allocate(8192), std::bad_alloc);
        arena.deallocate(unexpected, 0);
        EXPECT_EQ(0u, arena.stats().in_use_bytes);
        auto* allowed = arena.allocate(8192 - arena.kHeaderSize);
        EXPECT_EQ(8192u, arena.stats().in_use_bytes);
        arena.deallocate(allowed, 0);
    });
}

// Alternating router-sized chunks and frames can be reused without pinning a retired owner.
TEST_F(arena_fixture, alternating_small_chunks_and_frames_retire_together) {
    ace::cfg::g_config._max_allocation_size = 0;
    const auto baseline = ace::core::arena::live_system_chunks.load();
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        constexpr std::array<std::size_t, 5> payloads{0, 16, 32, 48, 320};
        std::array<void*, payloads.size()> chunks{};
        for (std::size_t i = 0; i < chunks.size(); ++i)
            chunks[i] = arena.allocate(payloads[i]);
        for (auto* ptr : chunks) arena.deallocate(ptr, 0);
        EXPECT_EQ(0u, arena.stats().in_use_bytes);
        for (std::size_t i = 0; i < chunks.size(); ++i) {
            void* ptr = arena.allocate(payloads[i]);
            // Different sizes may alternate within the same suspension cycle.
            EXPECT_EQ(chunks[i], ptr);
            arena.deallocate(ptr, 0);
        }
    });
    EXPECT_EQ(baseline, ace::core::arena::live_system_chunks.load());
}

// The most recently unwound chain must remain reusable even after a different workload.
TEST_F(arena_fixture, nested_frames_reuse_local_storage) {
    ace::cfg::g_config._max_allocation_size = 0;
    ace::cfg::g_config._breach_memory_limit = false;
    ace::cfg::g_config._runners_amount = 1;
    const auto baseline = ace::core::arena::live_system_chunks.load();
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        constexpr std::size_t payload = 304;
        // Fill the current slot and all 16 predecessors with a different size.
        // Keeping those predecessors forever would send the new chain back to PMR.
        std::array<void*, 17> previous {};
        for (auto& frame : previous) frame = arena.allocate(112);
        for (auto* frame : previous) arena.deallocate(frame, 112);
        std::array<void*, 17> frames {};
        for (auto& frame : frames) frame = arena.allocate(payload);
        // Pre-created children can be awaited in a different order from creation.
        // Distinguish LIFO reuse from a PMR pool returning slots in address order.
        std::swap(frames[1], frames[10]);
        for (auto it = frames.rbegin(); it != frames.rend(); ++it) arena.deallocate(*it, payload);
        EXPECT_EQ(0u, arena.stats().in_use_bytes);

        // A failed allocation must not consume the next cached frame.
        ace::cfg::g_config._max_allocation_size = 320;
        for (auto& frame : frames) {
            const auto* expected = frame;
            frame = arena.allocate(payload);
            EXPECT_EQ(expected, frame);
            EXPECT_THROW(static_cast<void>(arena.allocate(payload)), std::bad_alloc);
            ace::cfg::g_config._max_allocation_size += 320;
        }
        // Keep the entire chain live until the second unwind.
        for (auto* frame : frames) arena.deallocate(frame, payload);
        EXPECT_EQ(0u, arena.stats().in_use_bytes);
    });
    on_fresh_arena([] {
        auto& arena = ace::core::arena::get_instance();
        // The current entry can hold 528 bytes. Its predecessors include
        // the 512-byte stack limit and the first size above the router bins.
        constexpr std::array<std::size_t, 4> sizes {512, 496, 64, 304};
        std::array<void*, sizes.size()> frames {};
        for (std::size_t i = 0; i < sizes.size(); ++i) frames[i] = arena.allocate(sizes[i]);
        for (std::size_t i = sizes.size(); i-- > 0;) arena.deallocate(frames[i], sizes[i]);
        for (std::size_t i = 0; i < sizes.size(); ++i) {
            const auto* expected = frames[i];
            frames[i] = arena.allocate(sizes[i]);
            EXPECT_EQ(expected, frames[i]);
            static_cast<std::byte*>(frames[i])[sizes[i] - 1] = std::byte{0x5a};
        }
        EXPECT_EQ(1440u, arena.stats().in_use_bytes);
        for (std::size_t i = 0; i < sizes.size(); ++i) arena.deallocate(frames[i], sizes[i]);
        EXPECT_EQ(0u, arena.stats().in_use_bytes);
    });
    EXPECT_EQ(baseline, ace::core::arena::live_system_chunks.load());
}
