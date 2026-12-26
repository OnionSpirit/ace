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

#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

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

        alignas(T) unsigned char storage[sizeof(T)]{}; ///< In-place aligned storage for @c T.

        /// @brief Access a live payload in node storage without moving it.
        T* data() noexcept { return reinterpret_cast<T*>(storage); }
        /// @brief Inspect a live payload without changing queue membership.
        [[nodiscard]] const T* data() const noexcept { return reinterpret_cast<const T*>(storage); }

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
     * @details Allocates memory in chunks of 1024 nodes.  Freed nodes are
     * returned to a free list for reuse.  Not thread-safe — intended for
     * single-runner use.
     *
     * @tparam T  The element type stored in the nodes.
     */
    template<typename T>
    class slab_mempool : public slab_mempool_testing::debug_tools {
        q_node<T>* free_head = nullptr;          ///< Head of the free-node list.
        q_node<T>* free_tail = nullptr;          ///< Tail of the free-node list.
        std::vector<q_node<T>*> slabs;           ///< All allocated slabs (for destruction).
        static constexpr size_t CHUNK_SIZE = 1024; ///< Nodes per slab allocation.

        /**
         * @brief Publish a whole slab only after allocation and registration succeed.
         * @details Keep the once-per-slab allocation path out of timer and I/O enqueue sites.
         */
        ACE_COLD ACE_NOINLINE void grow() {
            []<typename toolkit_t = slab_mempool_testing::debug_tools> {
                if constexpr (is_debug) {
                    if (toolkit_t::_slab_growth_hook)
                        toolkit_t::_slab_growth_hook(false);
                }
            }();
            auto slab_owner = std::make_unique<q_node<T>[]>(CHUNK_SIZE);
            q_node<T>* slab = slab_owner.get();
            []<typename toolkit_t = slab_mempool_testing::debug_tools> {
                if constexpr (is_debug) {
                    if (toolkit_t::_slab_growth_hook)
                        toolkit_t::_slab_growth_hook(true);
                }
            }();
            slabs.push_back(slab);

            for (size_t i = 0; i < CHUNK_SIZE - 1; ++i) {
                slab[i].next = &slab[i + 1];
            }
            slab[CHUNK_SIZE - 1].next = nullptr;

            if (!free_head) {
                free_head = slab;
                free_tail = &slab[CHUNK_SIZE - 1];
            } else {
                free_tail->next = slab;
                free_tail = &slab[CHUNK_SIZE - 1];
            }
            (void)slab_owner.release();
        }

    public:
        /// @brief Constructs an empty pool; allocation errors occur at alloc(), not TLS initialization.
        slab_mempool() noexcept = default;

        /// @brief Return all slab storage after queues and detached nodes stop using it.
        ~slab_mempool() {
            for (auto* s : slabs) delete[] s;
        }

        /**
         * @brief Reuse a free node, allocating a slab only when existing capacity is exhausted.
         * @return A cleared node ready for use.
         * @throws std::bad_alloc if slab allocation or ownership registration fails.
         * The pool remains usable after failure.
         */
        q_node<T>* alloc() {
            if (!free_head) grow();
            q_node<T>* node = free_head;
            free_head = node->next;
            if (!free_head) free_tail = nullptr;
            node->prev = node->next = nullptr;
            node->owning_queue = nullptr;
            return node;
        }

        /**
         * @brief Make an unused node available to later enqueues without another allocation.
         * @param node Node to release.
         */
        void free(q_node<T>* node) noexcept {
            node->prev = node->next = nullptr;
            node->owning_queue = nullptr;
            if (!free_head) {
                free_head = free_tail = node;
            } else {
                free_tail->next = node;
                free_tail = node;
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
         * @param node Node to take ownership of.
         * @return Pointer to the enqueued node.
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
