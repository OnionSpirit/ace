/**
 * @file queue.h
 * @brief Intrusive doubly-linked list queue with slab memory pool and node
 *        ejection support.
 *
 * @details Unlike the lock-free nukes queues, this queue is single-threaded and
 * designed for use inside a single runner.  Its key feature is @c q_node::remove()
 * — a node can unlink itself from the queue in O(1) without knowing its position.
 * This is used by the clock's @c hierarchical_time_wheel for timer cancellation.
 *
 * Components:
 *  - @c q_node<T> — doubly-linked node with in-place storage for @c T.
 *  - @c slab_mempool<T> — on-demand slab allocator for nodes.
 *  - @c queue<T> — intrusive doubly-linked FIFO queue.
 */
#ifndef ACE_COMMON_QUEUE_H
#define ACE_COMMON_QUEUE_H

#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include "ace/core/tools/macro.h"
#include "ace/core/tools/testing_toolkit.h"

namespace ace::core::tools {

    /** @brief Debug-only slab fault injection shared by all payload types on the current thread. */
    struct slab_mempool_testing
        : testing_mixin<slab_mempool_testing> {
        /**
         * @brief Replaces the callback before slab allocation (false) or registration (true).
         * @param hook Callback that may throw; nullptr disables injection.
         * @return Previous callback, for scoped restoration.
         * @warning Test-only; restore before leaving the current-thread test scope.
         */
        static auto set_growth_for_testing(void (*hook)(bool)) noexcept -> void (*)(bool) {
            return std::exchange(_slab_growth_hook, hook);
        }
    protected:
        inline static thread_local void (*_slab_growth_hook)(bool) = nullptr;
    };

    template <typename T>
    class queue;

    template <typename T>
    class slab_mempool;

    /**
     * @brief Doubly-linked node with in-place aligned storage for @c T.
     *
     * @details Each node can unlink itself from its owning queue via
     * @c remove() — used by the time wheel for O(1) timer cancellation.
     *
     * @tparam T  The stored element type.
     */
    template<typename T>
    struct q_node {
        q_node* prev = nullptr;          ///< Previous node in the queue.
        q_node* next = nullptr;          ///< Next node in the queue.
        queue<T>* owning_queue = nullptr; ///< Queue this node currently belongs to.

        slab_mempool<T>* source = nullptr; ///< Original storage owner, independent of queue transfers.
        alignas(T) unsigned char storage[sizeof(T)]{}; ///< In-place aligned storage for @c T.

        /// @brief Access a live payload in node storage without moving it.
        T* data() noexcept { return std::launder(reinterpret_cast<T*>(storage)); }
        /// @brief Inspect a live payload without changing queue membership.
        [[nodiscard]] const T* data() const noexcept { return std::launder(reinterpret_cast<const T*>(storage)); }

        /// @brief Begin payload lifetime in a reserved node by copying the source.
        /// @param val Value to copy into storage.
        void construct(const T& val) noexcept(std::is_nothrow_copy_constructible_v<T>) {
            new (storage) T(val);
        }
        /// @brief Begin payload lifetime in a reserved node by transferring the source.
        /// @param val Value to move into storage.
        void construct(T&& val) noexcept(std::is_nothrow_move_constructible_v<T>) {
            new (storage) T(std::move(val));
        }
        /// @brief End payload lifetime before the node returns to the free list.
        void destruct() noexcept { data()->~T(); }

        /**
         * @brief Unlinks this node from its owning queue in O(1).
         * @return @c true if the node was removed, @c false if it is not queued.
         */
        bool remove() noexcept ;
    };

    /**
     * @brief Slab-allocated memory pool for @c q_node<T>.
     *
     * @details While any node is in use, recycle individual returns in FIFO
     * order. The last return restarts sequential allocation across the existing
     * slabs in O(1), so a batch of mixed deadlines cannot scramble later scans.
     * A detached node still counts as live until explicitly returned.
     * @warning Single-threaded. Queues borrow the pool by reference and each
     * node stores its address. Keep the pool in place until all its queues and
     * nodes are gone, including nodes transferred to a different queue.
     *
     * @tparam T  The element type stored in the nodes.
     */
    template<typename T>
    class slab_mempool : public slab_mempool_testing::debug_tools {
        static constexpr std::size_t CHUNK_SIZE = 1024; ///< Nodes per slab allocation.

        /// @brief Keep the order of allocations independent of the order of releases.
        struct slab {
            slab* next = nullptr;
            q_node<T> nodes[CHUNK_SIZE];
        };
        q_node<T>* free_head = nullptr; ///< First reusable node in a partially occupied pool.
        q_node<T>* free_tail = nullptr; ///< Last return, meaningful only while free_head is set.
        std::size_t cursor = CHUNK_SIZE; ///< Next unused slot in the current slab.
        std::size_t live = 0; ///< Includes nodes held by callers outside a queue.
        slab* first = nullptr;
        slab* current = nullptr;

        /**
         * @brief Publish a whole slab only after allocation and registration succeed.
         * @return A new unlinked slab, ready for publication.
         * @throws std::bad_alloc if storage cannot be acquired.
         * @details Keep the once-per-slab allocation path out of timer and I/O enqueue sites.
         */
        static ACE_NOINLINE slab* grow() {
            []<typename toolkit_t = slab_mempool_testing::debug_tools> {
                if constexpr (is_debug) {
                    if (toolkit_t::_slab_growth_hook)
                        toolkit_t::_slab_growth_hook(false);
                }
            }();
            auto storage = std::make_unique<slab>();
            []<typename toolkit_t = slab_mempool_testing::debug_tools> {
                if constexpr (is_debug) {
                    if (toolkit_t::_slab_growth_hook)
                        toolkit_t::_slab_growth_hook(true);
                }
            }();
            return storage.release();
        }

    public:
        /// @brief Constructs an empty pool; allocation errors occur at alloc(), not TLS initialization.
        slab_mempool() noexcept = default;

        /// @brief Each slab chain must have a single owner.
        slab_mempool(const slab_mempool&) = delete;
        /// @brief Preserve the storage backing outstanding nodes of both pools.
        slab_mempool& operator=(const slab_mempool&) = delete;
        /// @brief Keep the address recorded by queues and detached nodes stable.
        slab_mempool(slab_mempool&&) = delete;
        /// @brief Moving a queue must leave its original pool in place.
        slab_mempool& operator=(slab_mempool&&) = delete;

        /// @brief Return all slab storage after queues and detached nodes stop using it.
        ~slab_mempool() {
            while (first) {
                auto* old = std::exchange(first, first->next);
                delete old;
            }
        }

        /**
         * @brief Reuse a free node, allocating a slab only when existing capacity is exhausted.
         * @return A cleared node ready for use.
         * @throws std::bad_alloc if slab allocation fails.
         * The pool remains usable after failure.
         */
        q_node<T>* alloc() {
            q_node<T>* node;
            if (free_head) {
                node = free_head;
                free_head = node->next;
            } else {
                if (cursor == CHUNK_SIZE) {
                    auto*& next = current ? current->next : first;
                    if (not next) next = grow();
                    current = next;
                    cursor = 0;
                }
                node = &current->nodes[cursor++];
            }
            node->source = this;
            ++live;
            node->prev = node->next = nullptr;
            node->owning_queue = nullptr;
            return node;
        }

        /**
         * @brief Make an unused node available to later enqueues without another allocation.
         * @param node Detached node whose payload has already been destroyed.
         * @details Charge the return to the original pool. A caller-supplied
         * node has no slab storage for the queue to reclaim.
         */
        void free(q_node<T>* node) noexcept {
            node->prev = node->next = nullptr;
            node->owning_queue = nullptr;
            auto* pool = node->source;
            if (not pool) return;
            if (pool->free_head) pool->free_tail->next = node;
            else pool->free_head = node;
            pool->free_tail = node;
            if (--pool->live == 0) {
                pool->current = pool->first;
                pool->cursor = 0;
                pool->free_head = nullptr;
            }
        }
    };

    /**
     * @brief Intrusive doubly-linked FIFO queue with O(1) node ejection.
     *
     * @details Nodes are allocated from a @c slab_mempool.  The key feature
     * is @c remove_node() / @c q_node::remove() — a node can detach itself
     * mid-queue in O(1), which is essential for timer cancellation in the
     * time wheel.
     *
     * @tparam T  The stored element type.
     */
    template<typename T>
    class queue {
        static_assert(std::is_nothrow_destructible_v<T>,
            "queue payload destructors must be noexcept");
        q_node<T>* head = nullptr;          ///< First node of the queue.
        q_node<T>* tail = nullptr;          ///< Last node of the queue.
        slab_mempool<T>& mempool;           ///< Shared node allocator.

    public:
        /**
         * @brief Reuse a caller-owned slab pool so queues can share node capacity.
         * @param mp The slab pool to allocate nodes from.
         */
        explicit queue(slab_mempool<T>& mp) : mempool(mp) {}

        /**
         * @brief Destroys remaining payloads and returns their nodes to the shared pool.
         * @details Takes O(N) time for N remaining nodes and does not allocate.
         * Nodes transferred through unlink() or pop() belong to the caller and
         * are not released here. Other queues sharing the pool remain valid.
         * @warning The pool must outlive this queue. Destruction requires exclusive
         * access, as do the other queue operations.
         */
        ~queue() noexcept {
            while (head) remove_node(head);
        }

        /**
         * @brief Move constructor — transfers the nodes and nulls the source.
         * @param q Source queue to move from.
         * @details Takes O(N) time to rebind each node to this queue, without
         * moving payloads or allocating. Existing node pointers remain valid;
         * q_node::remove() still takes O(1) and targets the new owner even after
         * the source is destroyed. The source remains empty and reusable.
         * @warning The shared slab pool must outlive both queues and their nodes.
         * Like other queue operations, moving requires exclusive access.
         */
        queue(queue&& q)  noexcept : mempool(q.mempool) {
            this->head = q.head;
            this->tail = q.tail;
            q.head = nullptr;
            q.tail = nullptr;
            for (auto* node = head; node; node = node->next)
                node->owning_queue = this;
        }

        /**
         * @brief Detaches a node without destroying its element.
         * @param node Node to unlink.
         */
        void unlink(q_node<T>* node) noexcept {
            if (node->prev) node->prev->next = node->next;
            else head = node->next;

            if (node->next) node->next->prev = node->prev;
            else tail = node->prev;

            node->prev = node->next = nullptr;
            node->owning_queue = nullptr;
        }

        /**
         * @brief Destroys, unlinks and frees a node in one step.
         * @param node Node to remove.
         */
        void remove_node(q_node<T>* node) noexcept {
            node->destruct();
            unlink(node);
            mempool.free(node);
        }

        /**
         * @brief Appends a copied element to the queue.
         * @param val Element to copy.
         * @return The newly enqueued node.
         */
        q_node<T>* enqueue(const T& val) {
            q_node<T>* node = mempool.alloc();
            try {
                node->construct(val);
            } catch (...) {
                mempool.free(node);
                throw;
            }
            node->owning_queue = this;
            node->prev = tail;
            node->next = nullptr;
            if (tail) tail->next = node;
            else head = node;
            tail = node;
            return node;
        }

        /**
         * @brief Appends a moved element to the queue.
         * @param val Element to move.
         * @return The newly enqueued node.
         */
        q_node<T>* enqueue(T&& val) {
            q_node<T>* node = mempool.alloc();
            try {
                node->construct(std::move(val));
            } catch (...) {
                mempool.free(node);
                throw;
            }
            node->owning_queue = this;
            node->prev = tail;
            node->next = nullptr;
            if (tail) tail->next = node;
            else head = node;
            tail = node;
            return node;
        }

        /**
         * @brief Appends an already-constructed node.
         * @param node Detached node whose payload ownership is transferred.
         * @return Pointer to the enqueued node.
         * @warning The original pool or caller-provided storage must outlive
         * the node's use here. Removal returns storage to its original owner.
         */
        q_node<T>* enqueue(q_node<T>&& node) noexcept {
            node.owning_queue = this;
            node.prev = tail;
            node.next = nullptr;
            if (tail) tail->next = &node;
            else head = &node;
            tail = &node;
            return &node;
        }

        /// @brief Visit queued nodes for selective removal without transferring ownership.
        [[nodiscard]] q_node<T>* first() noexcept { return head; }

        /// @brief @c true when the queue holds no nodes.
        [[nodiscard]] bool empty() const noexcept { return head == nullptr; }

        /**
         * @brief Removes the head element and returns its value.
         * @warning Assumes the queue is not empty (for performance).
         * @return The head element.
         */
        T dequeue() noexcept(std::is_nothrow_move_constructible_v<T>) {
            // NOTE: Assumes queue is not empty (for performance)
            q_node<T>* node = head;
            T val = std::forward<T>(*node->data());
            remove_node(node);
            return val;
        }

        /**
         * @brief Unlinks the head node without destroying its element.
         * @return The unlinked node (moved-out).
         */
        q_node<T>&& pop() noexcept {
            q_node<T>* node = head;
            unlink(node);
            return std::move(*node);
        }
    };

    template<typename T>
    /**
     * @brief Unlinks this node from its owning queue.
     * @return @c false when the node is not owned by any queue.
     */
    bool q_node<T>::remove() noexcept {
        if (not owning_queue) [[unlikely]] return false;
        owning_queue->remove_node(this);
        return true;
    }
}

#endif // ACE_COMMON_QUEUE_H
