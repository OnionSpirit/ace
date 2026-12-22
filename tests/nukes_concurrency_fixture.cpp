#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <nukes/dynamic/mpmc_queue.h>
#include <nukes/dynamic/mpsc_queue.h>

namespace {

using namespace std::chrono_literals;

struct nukes_concurrency_fixture : ::testing::Test {};

// Verifies exact-once delivery and per-producer FIFO with four concurrent MPSC producers.
TEST_F(nukes_concurrency_fixture, mpsc_multi_producer_fifo_and_exact_once) {
    constexpr std::size_t producer_count = 4;
    constexpr std::size_t values_per_producer = 20000;
    constexpr std::size_t value_count = producer_count * values_per_producer;
    nukes::dynamic::mpsc_queue<std::uint64_t> queue;
    std::barrier start_gate(static_cast<std::ptrdiff_t>(producer_count + 2));
    std::atomic<bool> timed_out {};
    std::array<std::size_t, producer_count> next_sequence {};
    std::vector<bool> seen(value_count);
    std::thread consumer([&] {
        start_gate.arrive_and_wait();
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        std::size_t consumed = 0;
        while (consumed < value_count) {
            std::uint64_t value {};
            if (queue.pop(value)) {
                ASSERT_LT(value, value_count);
                const auto producer = value / values_per_producer;
                const auto sequence = value % values_per_producer;
                EXPECT_EQ(next_sequence[producer]++, sequence);
                EXPECT_FALSE(seen[value]);
                seen[value] = true;
                ++consumed;
                continue;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                timed_out.store(true, std::memory_order_release);
                break;
            }
            std::this_thread::yield();
        }
    });

    std::vector<std::thread> producers;
    producers.reserve(producer_count);
    for (std::size_t producer = 0; producer < producer_count; ++producer) {
        producers.emplace_back([&, producer] {
            start_gate.arrive_and_wait();
            for (std::size_t sequence = 0; sequence < values_per_producer; ++sequence) {
                auto value = static_cast<std::uint64_t>(
                    producer * values_per_producer + sequence);
                while (not queue.push(std::move(value)))
                    std::this_thread::yield();
            }
        });
    }

    start_gate.arrive_and_wait();
    for (auto& producer : producers)
        producer.join();
    consumer.join();

    EXPECT_FALSE(timed_out.load(std::memory_order_acquire));
    for (const bool observed : seen)
        EXPECT_TRUE(observed);
    EXPECT_TRUE(queue.empty());
}

// Verifies exact-once delivery with four concurrent MPMC producers and consumers.
TEST_F(nukes_concurrency_fixture, mpmc_multi_producer_consumer_exact_once) {
    constexpr std::size_t producer_count = 4;
    constexpr std::size_t consumer_count = 4;
    constexpr std::size_t values_per_producer = 20000;
    constexpr std::size_t value_count = producer_count * values_per_producer;
    nukes::dynamic::mpmc_queue<std::uint64_t> queue;
    std::barrier start_gate(
        static_cast<std::ptrdiff_t>(producer_count + consumer_count + 1));
    std::atomic<std::size_t> producers_done {};
    std::atomic<std::size_t> consumed {};
    std::atomic<bool> failed {};
    std::vector<std::atomic<unsigned char>> seen(value_count);
    std::vector<std::thread> workers;
    workers.reserve(producer_count + consumer_count);

    for (std::size_t consumer = 0; consumer < consumer_count; ++consumer) {
        workers.emplace_back([&] {
            start_gate.arrive_and_wait();
            const auto deadline = std::chrono::steady_clock::now() + 10s;
            while (consumed.load(std::memory_order_relaxed) < value_count) {
                std::uint64_t value {};
                if (queue.pop(value)) {
                    if (value >= value_count) {
                        failed.store(true, std::memory_order_release);
                    } else if (seen[value].exchange(1, std::memory_order_relaxed) != 0) {
                        failed.store(true, std::memory_order_release);
                    }
                    consumed.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                if (producers_done.load(std::memory_order_acquire) == producer_count) {
                    if (std::chrono::steady_clock::now() >= deadline) {
                        failed.store(true, std::memory_order_release);
                        break;
                    }
                }
                std::this_thread::yield();
            }
        });
    }

    for (std::size_t producer = 0; producer < producer_count; ++producer) {
        workers.emplace_back([&, producer] {
            start_gate.arrive_and_wait();
            for (std::size_t sequence = 0; sequence < values_per_producer; ++sequence) {
                auto value = static_cast<std::uint64_t>(
                    producer * values_per_producer + sequence);
                while (not queue.push(std::move(value)))
                    std::this_thread::yield();
            }
            producers_done.fetch_add(1, std::memory_order_release);
        });
    }

    start_gate.arrive_and_wait();
    for (auto& worker : workers)
        worker.join();

    EXPECT_FALSE(failed.load(std::memory_order_acquire));
    EXPECT_EQ(value_count, consumed.load(std::memory_order_relaxed));
    for (const auto& observed : seen)
        EXPECT_EQ(1, observed.load(std::memory_order_relaxed));
    EXPECT_TRUE(queue.empty());
}

// Verifies that a prefilled MPMC queue retains strict FIFO order for one consumer.
TEST_F(nukes_concurrency_fixture, mpmc_prefilled_fifo) {
    nukes::dynamic::mpmc_queue<std::uint64_t> queue;
    constexpr std::uint64_t value_count = 10000;
    for (std::uint64_t value = 0; value < value_count; ++value) {
        auto pushed = value;
        ASSERT_TRUE(queue.push(std::move(pushed)));
    }
    for (std::uint64_t expected = 0; expected < value_count; ++expected) {
        std::uint64_t actual {};
        ASSERT_TRUE(queue.pop(actual));
        EXPECT_EQ(expected, actual);
    }
    EXPECT_TRUE(queue.empty());
}

// Verifies external node ownership survives push/pop/release reuse in an MPSC queue.
TEST_F(nukes_concurrency_fixture, mpsc_node_api_reuses_live_storage) {
    nukes::dynamic::mpsc_queue<std::uint64_t> queue;
    using node_t = nukes::dynamic::mpsc_queue<std::uint64_t>::node_t;
    node_t* node = nullptr;
    ASSERT_TRUE(queue._mempool.capture(node));
    node->_data = 42;
    ASSERT_TRUE(queue.push_node(node));

    auto* const popped = queue.pop_node();
    ASSERT_NE(nullptr, popped);
    EXPECT_EQ(42u, popped->_data);
    queue.release_node(popped);
    EXPECT_TRUE(queue.empty());
}

// Verifies move construction transfers all queue nodes and leaves the source inert.
TEST_F(nukes_concurrency_fixture, dynamic_queue_move_transfers_ownership) {
    nukes::dynamic::mpmc_queue<std::uint64_t> source;
    std::uint64_t pushed = 17;
    ASSERT_TRUE(source.push(std::move(pushed)));
    nukes::dynamic::mpmc_queue<std::uint64_t> target(std::move(source));

    std::uint64_t popped {};
    ASSERT_TRUE(target.pop(popped));
    EXPECT_EQ(17u, popped);
    EXPECT_TRUE(target.empty());
}

} // namespace

#include <memory>
#include <nukes/bounded/mpmc_queue.h>
#include <nukes/bounded/mpsc_queue.h>
#include <nukes/bounded/spsc_queue.h>

namespace {
template <typename queue_t>
void check_bounded_move_only() {
    queue_t queue;
    auto first = std::make_unique<int>(41);
    auto second = std::make_unique<int>(42);
    ASSERT_TRUE(queue.push(std::move(first)));
    ASSERT_FALSE(queue.push(std::move(second)));
    // Failed reservation must retain the value for a later retry.
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(*second, 42);
    std::unique_ptr<int> output;
    ASSERT_TRUE(queue.pop(output));
    EXPECT_EQ(*output, 41);
    ASSERT_TRUE(queue.push(std::move(second)));
    ASSERT_TRUE(queue.pop(output));
    EXPECT_EQ(*output, 42);
    EXPECT_FALSE(queue.pop(output));
}

// Verifies capacity-one queues preserve a move-only input across failed pushes and reuse.
TEST_F(nukes_concurrency_fixture, bounded_move_only_capacity_one) {
    check_bounded_move_only<nukes::bounded::spsc_queue<std::unique_ptr<int>, 1>>();
    check_bounded_move_only<nukes::bounded::mpsc_queue<std::unique_ptr<int>, 1>>();
    check_bounded_move_only<nukes::bounded::mpmc_queue<std::unique_ptr<int>, 1>>();
}

template <typename queue_t>
void check_bounded_parallel() {
    queue_t queue;
    constexpr int count = 12000;
    std::array<std::atomic<int>, count> seen {};
    std::atomic<int> consumed {};
    std::atomic<bool> stop {};
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    auto expired = [&] {
        if (std::chrono::steady_clock::now() > deadline)
            stop.store(true);
        return stop.load();
    };
    std::array<std::thread, 4> workers;
    for (int p = 0; p < 2; ++p) {
        workers[p] = std::thread([&, p] {
            for (int i = p; i < count; i += 2) {
                auto value = std::make_unique<int>(i);
                while (not queue.push(std::move(value))) {
                    if (expired()) return;
                    std::this_thread::yield();
                }
            }
        });
        workers[p + 2] = std::thread([&] {
            while (consumed.load() < count) {
                std::unique_ptr<int> value;
                if (queue.pop(value)) {
                    // A publication race can expose an unassigned or reused slot.
                    if (not value) { stop.store(true); return; }
                    if (*value < 0 or *value >= count) { stop.store(true); return; }
                    ++seen[*value];
                    ++consumed;
                } else {
                    if (expired()) return;
                    std::this_thread::yield();
                }
            }
        });
    }
    for (auto& worker : workers) worker.join();
    ASSERT_FALSE(stop.load());
    ASSERT_EQ(consumed.load(), count);
    for (const auto& visits : seen) EXPECT_EQ(visits.load(), 1);
}

// Verifies slot publication and recycling with simultaneous producers and consumers.
TEST_F(nukes_concurrency_fixture, bounded_mpmc_publication_and_exact_once) {
    check_bounded_parallel<nukes::bounded::mpmc_queue<std::unique_ptr<int>, 1>>();
    check_bounded_parallel<nukes::bounded::mpmc_queue<std::unique_ptr<int>, 16>>();
}

// Verifies bounded MPSC publication, producer FIFO and full-capacity retries.
TEST_F(nukes_concurrency_fixture, bounded_mpsc_publication_and_fifo) {
    nukes::bounded::mpsc_queue<std::unique_ptr<int>, 16> queue;
    constexpr int per_producer = 6000;
    std::array<std::thread, 2> producers;
    std::atomic<bool> stop {};
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    for (int p = 0; p < 2; ++p) producers[p] = std::thread([&, p] {
        for (int n = 0; n < per_producer; ++n) {
            auto value = std::make_unique<int>(p * per_producer + n);
            while (not queue.push(std::move(value))) {
                if (stop.load()) return;
                std::this_thread::yield();
            }
        }
    });
    std::array<int, 2> next {};
    bool valid = true;
    for (int received = 0; received < 2 * per_producer;) {
        std::unique_ptr<int> value;
        if (queue.pop(value)) {
            if (not value) { valid = false; break; }
            if (*value < 0 or *value >= 2 * per_producer) { valid = false; break; }
            const int p = *value / per_producer;
            if (*value % per_producer != next[p]++) { valid = false; break; }
            ++received;
        } else if (std::chrono::steady_clock::now() >= deadline) {
            valid = false;
            break;
        }
    }
    stop.store(true);
    for (auto& producer : producers) producer.join();
    EXPECT_TRUE(valid);
    EXPECT_EQ(next[0], per_producer);
    EXPECT_EQ(next[1], per_producer);
}
}

namespace {
struct bounded_live_payload {
    static inline int live = 0;
    bounded_live_payload() { ++live; }
    ~bounded_live_payload() { --live; }
};

// Verifies static and runtime queue storage destroys every live payload at teardown.
TEST_F(nukes_concurrency_fixture, bounded_storage_releases_payloads) {
    ASSERT_EQ(bounded_live_payload::live, 0);
    {
        nukes::bounded::spsc_queue<bounded_live_payload, 4> a;
        nukes::bounded::mpsc_queue<bounded_live_payload, 4> b;
        nukes::bounded::mpmc_queue<bounded_live_payload, 4> c;
        nukes::bounded::spsc_queue<bounded_live_payload> d(8);
        nukes::bounded::mpsc_queue<bounded_live_payload> e(8);
        nukes::bounded::mpmc_queue<bounded_live_payload> f(8);
        // Both storage modes own default-constructed payloads even when empty.
        EXPECT_EQ(bounded_live_payload::live, 36);
    }
    EXPECT_EQ(bounded_live_payload::live, 0);
}
}

namespace {
struct throwing_bounded_payload {
    throwing_bounded_payload() { throw std::runtime_error("payload construction"); }
};
template <template <typename, nukes::detail::constants::hword, nukes::detail::constants::hword> class queue_t>
void check_runtime_bounded_contract() {
    queue_t<int, 0, 8> queue(3);
    EXPECT_TRUE(queue.empty());
    // Logical capacity stays three although the physical ring has four slots.
    for (int round = 0; round < 100; ++round) {
        for (int i = 0; i < 3; ++i) ASSERT_TRUE(queue.push(round * 3 + i));
        EXPECT_FALSE(queue.push(-1));
        EXPECT_FALSE(queue.empty());
        for (int i = 0; i < 3; ++i) {
            int value = -1;
            ASSERT_TRUE(queue.pop(value));
            EXPECT_EQ(value, round * 3 + i);
        }
        EXPECT_TRUE(queue.empty());
    }
    EXPECT_THROW((queue_t<int, 0, 8>(0)), std::invalid_argument);
    EXPECT_THROW((queue_t<throwing_bounded_payload, 0, 8>(3)), std::runtime_error);
    EXPECT_THROW((queue_t<throwing_bounded_payload, 1, 8>()), std::runtime_error);
}

// Verifies non-power-of-two logical capacity, empty snapshots and constructor exceptions.
TEST_F(nukes_concurrency_fixture, bounded_runtime_capacity_and_construction_errors) {
    check_runtime_bounded_contract<nukes::bounded::spsc_queue>();
    check_runtime_bounded_contract<nukes::bounded::mpsc_queue>();
    check_runtime_bounded_contract<nukes::bounded::mpmc_queue>();
}

struct alignas(128) bounded_aligned_payload { int value {}; };
// Verifies queue payload alignment follows the type even with the default alignment argument.
TEST_F(nukes_concurrency_fixture, bounded_overaligned_payload) {
    nukes::bounded::mpmc_queue<bounded_aligned_payload, 1> queue;
    bounded_aligned_payload input { 9 };
    bounded_aligned_payload output;
    ASSERT_TRUE(queue.push(std::move(input)));
    ASSERT_TRUE(queue.pop(output));
    EXPECT_EQ(output.value, 9);
}
}
