#include <algorithm>
#include <array>

#include <cstdint>
#include <cstring>
#include <future>
#include <limits>
#include <optional>
#include <thread>

#include <gtest/gtest.h>
#include <ace/ace.h>
#include <ace/core/dispatcher.h>

namespace {

using promise_type = ace::task::promise_type;

struct frame_alignment_fixture : ::testing::Test {
    std::size_t saved_max = ace::cfg::g_config._max_allocation_size;
    void SetUp() override { ace::cfg::g_config._max_allocation_size = 0; }
    void TearDown() override { ace::cfg::g_config._max_allocation_size = saved_max; }
};

template <std::size_t PayloadSize>
struct alignas(16) aligned_local {
    std::array<unsigned char, PayloadSize> bytes {};
    int* destroyed;
    explicit aligned_local(int& count) : destroyed(&count) { bytes.fill(0xa5); }
    ~aligned_local() { ++*destroyed; }
};

template <std::size_t PayloadSize>
[[gnu::noinline]] ace::task aligned_coroutine(int& destroyed, std::uintptr_t& before, std::uintptr_t& after) {
    aligned_local<PayloadSize> local(destroyed);
    before = reinterpret_cast<std::uintptr_t>(&local);
    co_await std::suspend_always {};
    after = reinterpret_cast<std::uintptr_t>(&local);
    EXPECT_TRUE(std::all_of(local.bytes.begin(), local.bytes.end(),
                           [](unsigned char byte) { return byte == 0xa5; }));
}

template <std::size_t PayloadSize>
void check_completion() {
    int destroyed = 0;
    std::uintptr_t before = 0, after = 0;
    auto task = aligned_coroutine<PayloadSize>(destroyed, before, after);
    task.awake();
    EXPECT_NE(0u, before);
    EXPECT_EQ(0u, before % 16);
    EXPECT_EQ(0, destroyed);
    task.awake();
    EXPECT_EQ(before, after);
    EXPECT_EQ(1, destroyed);
}

template <std::size_t PayloadSize>
void check_retained_observer() {
    int destroyed = 0;
    std::uintptr_t before = 0, after = 0;
    std::optional<ace::core::control_block_handle> observer;
    {
        auto task = aligned_coroutine<PayloadSize>(destroyed, before, after);
        observer.emplace(task.observe());
        task.awake();
        EXPECT_EQ(0u, before % 16);
    }
    // The suspended local belongs to the observed frame even after its async owner leaves.
    EXPECT_EQ(0, destroyed);
    observer.reset();
    EXPECT_EQ(1, destroyed);
    EXPECT_EQ(0u, after);
}

template <std::size_t PayloadSize>
void check_foreign_release(bool owner_exits) {
    // Initialize this thread's arena before recording process-wide storage accounting.
    ace::core::arena::get_instance();
    const auto baseline = ace::core::arena::live_system_chunks.load();
    int destroyed = 0;
    std::uintptr_t before = 0, after = 0;
    std::promise<ace::task> ready;
    auto pending = ready.get_future();
    std::promise<void> released;
    auto done = released.get_future();
    std::thread owner([&] {
        auto task = aligned_coroutine<PayloadSize>(destroyed, before, after);
        task.awake();
        ready.set_value(std::move(task));
        if (not owner_exits) {
            done.wait();
            // Force the owning arena to drain a foreign pooled return or transient accounting.
            auto& arena = ace::core::arena::get_instance();
            auto* probe = arena.allocate(16);
            arena.deallocate(probe, 16);
            EXPECT_EQ(0u, arena.stats().in_use_bytes);
        }
    });
    if (owner_exits) owner.join();
    {
        auto task = pending.get();
        EXPECT_NE(0u, before);
        EXPECT_EQ(0u, before % 16);
        EXPECT_EQ(0, destroyed);
    }
    released.set_value();
    if (not owner_exits) owner.join();
    EXPECT_EQ(1, destroyed);
    EXPECT_EQ(0u, after);
    EXPECT_EQ(baseline, ace::core::arena::live_system_chunks.load());
}

// Verifies compact frame alignment, exact prefetch span and writable frame boundaries.
TEST_F(frame_alignment_fixture, direct_allocation_alignment_and_span) {
    static_assert(sizeof(ace::core::control_block) == 16);
    for (std::size_t size : {1u, 15u, 16u, 63u, 64u, 257u, 4096u, 8193u}) {
        auto* frame = static_cast<unsigned char*>(promise_type::operator new(size));
        auto* block = ace::core::control_block::get_block_from_address(frame);
        const auto alignment = ace::core::arena::kAlignment;
        EXPECT_EQ(0u, reinterpret_cast<std::uintptr_t>(frame) % alignment);
        EXPECT_EQ(size + sizeof(*block), block->_frame_size);
        EXPECT_EQ(reinterpret_cast<unsigned char*>(block) + block->_frame_size, frame + size);
        // Both endpoints must be frame storage, with no metadata written into it.
        std::memset(frame, 0xa5, size);
        EXPECT_EQ(0xa5, frame[0]);
        EXPECT_EQ(0xa5, frame[size - 1]);
        EXPECT_TRUE(ace::core::control_block::untrack(block));
        promise_type::operator delete(frame, size);
    }
}

// Verifies unrepresentable frame metadata and size arithmetic fail before arena allocation.
TEST_F(frame_alignment_fixture, oversized_frames_do_not_allocate) {
    std::thread([] {
        auto& arena = ace::core::arena::get_instance();
        const auto baseline = arena.stats();
        for (const auto size : {std::size_t(std::numeric_limits<std::uint32_t>::max()),
                                std::numeric_limits<std::size_t>::max()}) {
            EXPECT_THROW(promise_type::operator new(size), std::bad_alloc);
            EXPECT_EQ(baseline.in_use_bytes, arena.stats().in_use_bytes);
            EXPECT_EQ(baseline.op_counter, arena.stats().op_counter);
        }
    }).join();
}

template <std::size_t Alignment>
ace::task observe_external(std::array<std::byte, Alignment>& storage) {
    auto* const initial = storage.data();
    storage.front() = std::byte{42};
    co_await std::suspend_always{};
    EXPECT_EQ(initial, storage.data());
    EXPECT_EQ(0u, reinterpret_cast<std::uintptr_t>(storage.data()) % Alignment);
    EXPECT_EQ(std::byte{42}, storage.front());
}

template <std::size_t Alignment>
void check_external() {
    // The caller owns storage with stricter alignment than a coroutine frame provides.
    alignas(Alignment) std::array<std::byte, Alignment> storage{};
    auto task = observe_external(storage);
    task.awake();
    task.awake();
}

// Verifies 16-byte-aligned locals of different sizes preserve their address and contents across suspension.
TEST_F(frame_alignment_fixture, typed_locals_survive_suspension) {
    check_external<64>();
    check_external<256>();
    check_external<4096>();
    check_completion<64>();
    check_completion<256>();
    check_completion<4096>();
}

// Verifies final observers release suspended aligned locals exactly once after the async owner.
TEST_F(frame_alignment_fixture, retained_observers_release_aligned_frames) {
    check_retained_observer<64>();
    check_retained_observer<256>();
    check_retained_observer<4096>();
}

// Verifies cancellation preserves the suspended local until final owner release.
TEST_F(frame_alignment_fixture, cancellation_destroys_aligned_local_once) {
    int destroyed = 0;
    std::uintptr_t before = 0, after = 0;
    {
        auto task = aligned_coroutine<256>(destroyed, before, after);
        auto observer = task.observe();
        task.awake();
        EXPECT_EQ(0u, before % 16);
        observer.cancel();
        EXPECT_TRUE(observer.is_idle());
        EXPECT_EQ(0, destroyed);
    }
    EXPECT_EQ(1, destroyed);
    EXPECT_EQ(0u, after);
}

// Verifies pooled and transient frames can be finally destroyed on another live thread.
TEST_F(frame_alignment_fixture, foreign_release_preserves_owner_accounting) {
    check_foreign_release<64>(false);
    check_foreign_release<4096>(false);
}

// Verifies aligned frames keep arena storage alive until final release after owner-thread exit.
TEST_F(frame_alignment_fixture, foreign_release_after_owner_exit) {
    check_foreign_release<64>(true);
    check_foreign_release<4096>(true);
}

} // namespace
