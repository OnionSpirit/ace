#include "allocation_failure.h"

#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <ace/core/tools/queue.h>

namespace tool = ace::core::tools;

namespace {
// A storage owner fits beside the three queue links, before an over-aligned payload.
struct alignas(64) aligned_payload { std::byte bytes[64]; };
static_assert(sizeof(tool::q_node<aligned_payload>) == 128);
}

struct queue_fixture : ::testing::Test {
    struct test_payload {
        int value;

        explicit test_payload(int v = 0) : value(v) {}
    };

    tool::slab_mempool<test_payload> _mempool {};
    tool::queue<test_payload> _queue {_mempool};
};

struct throwing_payload {
    static inline bool throw_on_copy = false;
    int value {};

    explicit throwing_payload(const int input = 0) noexcept : value(input) {}
    throwing_payload(const throwing_payload& other) : value(other.value) {
        if (throw_on_copy)
            throw std::runtime_error {"copy failure"};
    }
    throwing_payload(throwing_payload&&) noexcept = default;
    ~throwing_payload() noexcept = default;
};

static_assert(not noexcept(std::declval<tool::queue<throwing_payload>&>().enqueue(
    std::declval<const throwing_payload&>())));

// Verifies that a fully returned slab is reused from its original head node.
TEST_F(queue_fixture, slab_mempool_alloc_free) {
    auto* first = _mempool.alloc();
    ASSERT_NE(nullptr, first);

    // A slab has 1024 nodes, so exhausting it makes the free-list order visible.
    std::vector<tool::q_node<test_payload>*> nodes;
    nodes.push_back(first);
    for (int i = 0; i < 1023; ++i) {
        auto* node = _mempool.alloc();
        ASSERT_NE(nullptr, node);
        nodes.push_back(node);
    }
    for (auto* node : nodes)
        _mempool.free(node);

    auto* again = _mempool.alloc();
    ASSERT_NE(nullptr, again);
    EXPECT_EQ(first, again);
    _mempool.free(again);
}

// A complete drain must restore slab order even when queues return nodes in a permutation.
TEST_F(queue_fixture, full_drain_restores_slab_order) {
    tool::queue<test_payload> other(_mempool);
    std::vector<tool::q_node<test_payload>*> first;
    for (int i = 0; i < 2048; ++i)
        first.push_back((i % 2 ? other : _queue).enqueue(test_payload{i}));
    // The odd stride visits every slot once and crosses both slab and queue boundaries.
    for (unsigned i = 0; i < first.size(); ++i)
        ASSERT_TRUE(first[(i * 197 + 31) % first.size()]->remove());
    ASSERT_TRUE(other.empty());
    ASSERT_TRUE(_queue.empty());

    {
        const slab_failure_scope no_growth{slab_failure_scope::allocation};
        for (auto* node : first)
            ASSERT_EQ(node, _queue.enqueue(test_payload{7}));
        EXPECT_THROW(_queue.enqueue(test_payload{8}), std::bad_alloc);
    }
    // The failed third growth must not reset either existing slab.
    auto* extra = other.enqueue(test_payload{9});
    for (auto* node : first) ASSERT_NE(extra, node);
    for (std::size_t i = 0; i < first.size(); ++i) ASSERT_EQ(7, _queue.dequeue().value);
    EXPECT_EQ(9, other.dequeue().value);
}

// Detached nodes remain reserved across queue drains, partial reuse and failed growth.
TEST_F(queue_fixture, detached_node_holds_slab_until_returned) {
    auto* held = _queue.enqueue(test_payload{42});
    auto&& detached = _queue.pop();
    ASSERT_EQ(held, &detached);
    tool::queue<test_payload> other(_mempool);
    for (int i = 0; i < 1023; ++i) {
        auto* next = other.enqueue(test_payload{i});
        ASSERT_NE(held, next);
        if (i % 3 == 0) {
            ASSERT_TRUE(next->remove());
            ASSERT_NE(held, _queue.enqueue(test_payload{i}));
        }
    }
    {
        const slab_failure_scope failure{slab_failure_scope::registration};
        EXPECT_THROW(_queue.enqueue(test_payload{0}), std::bad_alloc);
    }
    while (not other.empty()) other.dequeue();
    while (not _queue.empty()) _queue.dequeue();
    // Neither another queue's last release nor the failed registration may free the lease.
    ASSERT_NE(held, _queue.enqueue(test_payload{9}));
    EXPECT_EQ(9, _queue.dequeue().value);
    EXPECT_EQ(42, detached.data()->value);
    other.enqueue(std::move(detached));
    EXPECT_EQ(42, other.dequeue().value);
    EXPECT_EQ(held, other.enqueue(test_payload{11}));
}

// Transferring a detached node cannot release the destination pool's still-live first slot.
TEST_F(queue_fixture, transferred_node_returns_to_original_slab) {
    tool::slab_mempool<test_payload> pool;
    tool::queue<test_payload> destination(pool);
    auto* live = destination.enqueue(test_payload{17});
    auto* transferred = _queue.enqueue(test_payload{23});
    destination.enqueue(_queue.pop());
    ASSERT_TRUE(transferred->remove());
    // Recover the source slot while the other pool still has its own live node.
    EXPECT_EQ(transferred, _queue.enqueue(test_payload{29}));
    auto* another = pool.alloc();
    ASSERT_NE(live, another);
    pool.free(another);
    destination.enqueue(test_payload{31});
    EXPECT_EQ(17, destination.dequeue().value);
    EXPECT_EQ(31, destination.dequeue().value);
    EXPECT_EQ(29, _queue.dequeue().value);
}

// An externally supplied node lends its storage without joining the receiver's slab.
TEST_F(queue_fixture, supplied_node_keeps_caller_owned_storage) {
    tool::q_node<test_payload> standalone;
    standalone.construct(test_payload{19});
    _queue.enqueue(std::move(standalone));
    EXPECT_EQ(19, _queue.dequeue().value);
    EXPECT_FALSE(standalone.remove());
    // A caller can destroy this storage as soon as the queue has removed its payload.
    EXPECT_NE(&standalone, _queue.enqueue(test_payload{23}));
}

// Verifies that allocation grows beyond the initial 1024-node slab.
TEST_F(queue_fixture, slab_mempool_grow) {
    std::vector<tool::q_node<test_payload>*> nodes;
    for (int i = 0; i < 1025; ++i) {
        auto* node = _mempool.alloc();
        ASSERT_NE(nullptr, node) << "alloc failed at index " << i;
        nodes.push_back(node);
    }
    for (auto* node : nodes)
        _mempool.free(node);
}

// A payload destructor can allocate from the same pool without reusing its own live node.
TEST_F(queue_fixture, last_destructor_can_reserve_another_slot) {
    struct reserve {
        tool::slab_mempool<reserve>* pool;
        tool::q_node<reserve>** acquired;

        reserve(tool::slab_mempool<reserve>& source, tool::q_node<reserve>*& next)
            : pool(&source), acquired(&next) {}
        reserve(reserve&& other) noexcept
            : pool(std::exchange(other.pool, nullptr)), acquired(other.acquired) {}
        ~reserve() { if (pool) *acquired = pool->alloc(); }
    };
    tool::slab_mempool<reserve> pool;
    tool::queue<reserve> active(pool);
    tool::q_node<reserve>* acquired = nullptr;
    auto* original = active.enqueue(reserve{pool, acquired});
    ASSERT_TRUE(original->remove());
    ASSERT_NE(nullptr, acquired);
    EXPECT_NE(original, acquired);
    pool.free(acquired);
    auto* first = pool.alloc();
    EXPECT_EQ(original, first);
    pool.free(first);
}

// Verifies that destroying a used local pool completes safely.
TEST_F(queue_fixture, slab_mempool_destructor) {
    {
        tool::slab_mempool<test_payload> local_pool;
        auto* node = local_pool.alloc();
        ASSERT_NE(nullptr, node);
        local_pool.free(node);
        for (int i = 0; i < 1025; ++i) {
            auto* extra = local_pool.alloc();
            ASSERT_NE(nullptr, extra);
            local_pool.free(extra);
        }
    }
}

// Verifies that enqueue followed by dequeue preserves FIFO order.
TEST_F(queue_fixture, queue_enqueue_dequeue) {
    _queue.enqueue(test_payload {10});
    _queue.enqueue(test_payload {20});
    _queue.enqueue(test_payload {30});

    // Three values exercise both ends and an interior link.
    EXPECT_EQ(10, _queue.dequeue().value);
    EXPECT_EQ(20, _queue.dequeue().value);
    EXPECT_EQ(30, _queue.dequeue().value);
    EXPECT_TRUE(_queue.empty());
}

// Verifies that the const-reference enqueue overload copies its value.
TEST_F(queue_fixture, queue_enqueue_const_ref) {
    const test_payload value {42};
    _queue.enqueue(value);

    EXPECT_EQ(42, _queue.dequeue().value);
    EXPECT_TRUE(_queue.empty());
}

// Verifies that pop unlinks a node without destroying its payload.
TEST_F(queue_fixture, queue_pop) {
    _queue.enqueue(test_payload {99});
    ASSERT_FALSE(_queue.empty());

    auto&& node = _queue.pop();
    EXPECT_EQ(99, node.data()->value);
    EXPECT_TRUE(_queue.empty());

    // pop transfers cleanup responsibility to the caller.
    node.destruct();
    _mempool.free(&node);
}

// Verifies that removing an interior node repairs its neighboring links.
TEST_F(queue_fixture, queue_remove_node) {
    _queue.enqueue(test_payload {1});
    auto* middle = _queue.enqueue(test_payload {2});
    _queue.enqueue(test_payload {3});

    _queue.remove_node(middle);
    EXPECT_EQ(1, _queue.dequeue().value);
    EXPECT_EQ(3, _queue.dequeue().value);
    EXPECT_TRUE(_queue.empty());
    EXPECT_EQ(nullptr, middle->owning_queue);
}

// Verifies that q_node::remove delegates to its owner and then becomes inert.
TEST_F(queue_fixture, q_node_remove) {
    auto* node = _queue.enqueue(test_payload {77});

    EXPECT_TRUE(node->remove());
    EXPECT_TRUE(_queue.empty());
    // A detached node must reject a second self-removal.
    EXPECT_FALSE(node->remove());
}

// Verifies that moving a queue transfers nodes and empties the source.
TEST_F(queue_fixture, queue_move_constructor) {
    _queue.enqueue(test_payload {55});
    tool::queue<test_payload> moved_queue(std::move(_queue));

    EXPECT_FALSE(moved_queue.empty());
    EXPECT_TRUE(_queue.empty());
    EXPECT_EQ(55, moved_queue.dequeue().value);
    EXPECT_TRUE(moved_queue.empty());
}

// Verifies saved head/middle/tail nodes remove themselves from the moved queue in any order.
TEST_F(queue_fixture, queue_move_preserves_node_removal) {
    const int orders[][3] {{0, 1, 2}, {1, 2, 0}, {2, 0, 1}};
    for (const auto& order : orders) {
        tool::queue<test_payload> source(_mempool);
        tool::q_node<test_payload>* nodes[] {
            source.enqueue(test_payload {10}),
            source.enqueue(test_payload {20}),
            source.enqueue(test_payload {30})
        };
        tool::queue<test_payload> moved(std::move(source));
        for (const auto index : order) {
            SCOPED_TRACE(index);
            EXPECT_TRUE(nodes[index]->remove());
            // Source must stay empty; a stale owner would update its head/tail instead.
            EXPECT_TRUE(source.empty());
            EXPECT_FALSE(nodes[index]->remove());
        }
        ASSERT_TRUE(moved.empty());
        moved.enqueue(test_payload {40});
        EXPECT_EQ(40, moved.dequeue().value);
        EXPECT_TRUE(moved.empty());
    }
}

// Verifies repeated moves keep saved nodes attached to the final owner and sources reusable.
TEST_F(queue_fixture, queue_repeated_move_keeps_sources_independent) {
    auto* node = _queue.enqueue(test_payload {10});
    tool::queue<test_payload> intermediate(std::move(_queue));
    tool::queue<test_payload> destination(std::move(intermediate));
    _queue.enqueue(test_payload {20});
    intermediate.enqueue(test_payload {30});

    EXPECT_TRUE(node->remove());
    ASSERT_TRUE(destination.empty());
    // New source payloads must survive removal of the transferred node.
    ASSERT_FALSE(_queue.empty());
    ASSERT_FALSE(intermediate.empty());
    EXPECT_EQ(20, _queue.dequeue().value);
    EXPECT_EQ(30, intermediate.dequeue().value);
    EXPECT_TRUE(_queue.empty());
    EXPECT_TRUE(intermediate.empty());
}

// Verifies a saved node remains removable after the moved-from queue's lifetime ends.
TEST_F(queue_fixture, queue_move_outlives_source) {
    std::optional<tool::queue<test_payload>> destination;
    tool::q_node<test_payload>* node = nullptr;
    auto source = std::make_unique<tool::queue<test_payload>>(_mempool);
    node = source->enqueue(test_payload {10});
    destination.emplace(std::move(*source));
    source.reset();
    // Heap lifetime makes stale-owner access reliably visible to ASan even at O0.
    EXPECT_TRUE(node->remove());
    EXPECT_TRUE(destination->empty());
}

// Verifies moving an empty queue preserves noexcept construction and leaves both queues reusable.
TEST_F(queue_fixture, queue_move_empty_preserves_reuse) {
    static_assert(std::is_nothrow_move_constructible_v<tool::queue<test_payload>>);
    tool::queue<test_payload> destination(std::move(_queue));
    EXPECT_TRUE(_queue.empty());
    EXPECT_TRUE(destination.empty());
    auto* source_node = _queue.enqueue(test_payload {1});
    auto* destination_node = destination.enqueue(test_payload {2});
    EXPECT_TRUE(source_node->remove());
    EXPECT_TRUE(destination_node->remove());
    EXPECT_TRUE(_queue.empty());
    EXPECT_TRUE(destination.empty());
}

namespace {
struct queue_lifetime_payload {
    int* destructions;
    int* moves;
    queue_lifetime_payload(int& destroyed, int& moved) noexcept
        : destructions(&destroyed), moves(&moved) {}
    queue_lifetime_payload(const queue_lifetime_payload&) = delete;
    queue_lifetime_payload(queue_lifetime_payload&& other) noexcept
        : destructions(std::exchange(other.destructions, nullptr)), moves(other.moves) {
        ++*moves;
    }
    ~queue_lifetime_payload() noexcept {
        if (destructions) ++*destructions;
    }
};
}

// Verifies queue move never moves payloads and self-removal destroys once and returns the same node.
TEST_F(queue_fixture, queue_move_preserves_payload_lifetime_and_pool_reuse) {
    int destructions = 0;
    int moves = 0;
    {
        tool::slab_mempool<queue_lifetime_payload> pool;
        tool::queue<queue_lifetime_payload> source(pool);
        auto* node = source.enqueue(queue_lifetime_payload {destructions, moves});
        std::vector<tool::q_node<queue_lifetime_payload>*> unused;
        // Exhaust the rest of the slab so the next alloc must return the removed node.
        for (int i = 0; i < 1023; ++i) unused.push_back(pool.alloc());
        const auto moves_before = moves;
        tool::queue<queue_lifetime_payload> destination(std::move(source));
        EXPECT_EQ(moves_before, moves);
        EXPECT_EQ(0, destructions);
        EXPECT_TRUE(node->remove());
        EXPECT_EQ(1, destructions);
        EXPECT_TRUE(destination.empty());
        EXPECT_TRUE(source.empty());
        EXPECT_FALSE(node->remove());
        auto* recycled = pool.alloc();
        EXPECT_EQ(node, recycled);
        pool.free(recycled);
        for (auto* spare : unused) pool.free(spare);
    }
    EXPECT_EQ(1, destructions);
}

// Verifies FIFO order across a longer sequence of enqueued values.
TEST_F(queue_fixture, queue_order) {
    for (int i = 0; i < 10; ++i)
        _queue.enqueue(test_payload {i * 10});

    for (int i = 0; i < 10; ++i)
        EXPECT_EQ(i * 10, _queue.dequeue().value);
    EXPECT_TRUE(_queue.empty());
}

// Verifies that a throwing payload constructor returns its node and leaves the queue usable.
TEST_F(queue_fixture, throwing_payload_rolls_back_enqueue) {
    tool::slab_mempool<throwing_payload> pool;
    tool::queue<throwing_payload> queue(pool);
    const throwing_payload rejected {7};
    throwing_payload::throw_on_copy = true;
    EXPECT_THROW(queue.enqueue(rejected), std::runtime_error);
    EXPECT_TRUE(queue.empty());

    throwing_payload::throw_on_copy = false;
    queue.enqueue(throwing_payload {9});
    EXPECT_EQ(9, queue.dequeue().value);
    EXPECT_TRUE(queue.empty());
}


// Verifies slab allocation failure leaves an empty pool reusable on the next enqueue.
TEST_F(queue_fixture, slab_allocation_failure_preserves_queue) {
    {
        const slab_failure_scope failure {slab_failure_scope::allocation};
        EXPECT_THROW(_queue.enqueue(test_payload {7}), std::bad_alloc);
        EXPECT_TRUE(_queue.empty());
    }
    _queue.enqueue(test_payload {8});
    EXPECT_EQ(8, _queue.dequeue().value);
}

// Verifies ownership registration failure releases the temporary slab and allows retry.
TEST_F(queue_fixture, slab_registration_failure_preserves_queue) {
    {
        const slab_failure_scope failure {slab_failure_scope::registration};
        EXPECT_THROW(_queue.enqueue(test_payload {7}), std::bad_alloc);
        EXPECT_TRUE(_queue.empty());
    }
    // ASan/LSan also observes the unregistered slab's cleanup where supported.
    _queue.enqueue(test_payload {8});
    EXPECT_EQ(8, _queue.dequeue().value);
}

// Verifies nonempty queues sharing a pool destroy only their own remaining payloads.
TEST_F(queue_fixture, queue_destructor_releases_live_payloads_and_reuses_pool) {
    int destroyed = 0;
    int moves = 0;
    tool::slab_mempool<queue_lifetime_payload> pool;
    {
        tool::queue<queue_lifetime_payload> survivor(pool);
        survivor.enqueue(queue_lifetime_payload{destroyed, moves});
        {
            tool::queue<queue_lifetime_payload> first(pool);
            for (int i = 0; i < 1023; ++i)
                first.enqueue(queue_lifetime_payload{destroyed, moves});
        }
        EXPECT_EQ(1023, destroyed);
        EXPECT_FALSE(survivor.empty());
        // Disallow pool growth: all 1023 freed slots must be reusable while
        // the other queue retains its node in the same slab.
        slab_failure_scope no_growth(slab_failure_scope::allocation);
        tool::queue<queue_lifetime_payload> reused(pool);
        EXPECT_NO_THROW({
            for (int i = 0; i < 1023; ++i)
                reused.enqueue(queue_lifetime_payload{destroyed, moves});
        });
    }
    EXPECT_EQ(2047, destroyed);
}

// Verifies move/pop/unlink/dequeue/remove transfer or release each payload exactly once.
TEST_F(queue_fixture, queue_destructor_respects_transferred_and_removed_nodes) {
    int destroyed = 0;
    int moves = 0;
    tool::slab_mempool<queue_lifetime_payload> pool;
    tool::q_node<queue_lifetime_payload>* unlinked = nullptr;
    {
        tool::queue<queue_lifetime_payload> source(pool);
        source.enqueue(queue_lifetime_payload{destroyed, moves});
        unlinked = source.enqueue(queue_lifetime_payload{destroyed, moves});
        source.unlink(unlinked);
        tool::queue<queue_lifetime_payload> receiver(pool);
        receiver.enqueue(source.pop());
        source.enqueue(queue_lifetime_payload{destroyed, moves});
        auto* removed = source.enqueue(queue_lifetime_payload{destroyed, moves});
        EXPECT_TRUE(removed->remove());
        EXPECT_EQ(1, destroyed);
        {
            auto value = receiver.dequeue();
            EXPECT_EQ(1, destroyed); // dequeue moves ownership into the returned value.
        }
        EXPECT_EQ(2, destroyed);
        {
            tool::queue<queue_lifetime_payload> destination(std::move(source));
            EXPECT_TRUE(source.empty());
        }
        EXPECT_EQ(3, destroyed);
    }
    EXPECT_EQ(3, destroyed); // Neither queue owns the explicitly unlinked payload.
    unlinked->destruct();
    pool.free(unlinked);
    EXPECT_EQ(4, destroyed);
}
