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

    template<typename T>
    struct q_node;

    /**
     * @brief Keep queue membership independent of the pool that supplied a node.
     * @details Ordinary queues have null ends and an explicit owner so a caller
     * can check membership before unlinking, as deferred I/O cancellation does.
     * Timer links instead join both ends to the slot's embedded anchor.
     * @tparam T Payload whose users determine the required membership checks.
     */
    template<typename T>
    struct q_links {
        q_node<T>* prev = nullptr;        ///< Previous node, or null at the head.
        q_node<T>* next = nullptr;        ///< Next node, or null at the tail.
        queue<T>* owning_queue = nullptr; ///< Current queue, cleared on detachment.
        static constexpr bool anchored = false; ///< Remove endpoints through their queue.
    };

    /**
     * @brief Keep a payload at a stable address during transfers and O(1) removal.
     * @details Links can change while a node is detached. Its storage owner
     * remains the same until the payload is destroyed and the node returned.
     * @tparam T Element constructed in the node's storage.
     */
    template<typename T>
    struct q_node : q_links<T> {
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
        bool remove() noexcept;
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
                // Free lists contain only detached nodes and end in null.
                free_head = static_cast<q_node<T>*>(node->next);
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
            static_cast<q_links<T>&>(*node) = {};
            return node;
        }

        /**
         * @brief Make an unused node available to later enqueues without another allocation.
         * @param node Detached node whose payload has already been destroyed.
         * @details Charge the return to the original pool. A caller-supplied
         * node has no slab storage for the queue to reclaim.
         */
        void free(q_node<T>* node) noexcept { recycle(node); }

    private:
        friend struct q_node<T>;

        /**
         * @brief Return storage even when the node can unlink without a queue pointer.
         * @param node Unlinked node with no live payload. Caller-owned storage stays detached.
         */
        static void recycle(q_node<T>* node) noexcept {
            static_cast<q_links<T>&>(*node) = {};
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
        static constexpr bool anchored = q_links<T>::anchored; ///< Whether the root links back to itself.

        /// @brief Hold the same two endpoints as an anchor without needing a third owner pointer.
        struct ends {
            q_node<T>* next = nullptr; ///< First queued node.
            q_node<T>* prev = nullptr; ///< Last queued node.
        };
        std::conditional_t<anchored, q_links<T>, ends> root; ///< No payload is allocated for an empty queue.
        slab_mempool<T>& mempool; ///< Source of new nodes. Transferred nodes retain their own source.

        /// @brief Set up an empty queue during construction or after transferring all its nodes.
        void reset_links() noexcept {
            if constexpr (anchored) root = {&root, &root};
            else root = {};
        }

    public:
        /**
         * @brief Reuse a caller-owned slab pool so queues can share node capacity.
         * @param mp The slab pool to allocate nodes from.
         */
        explicit queue(slab_mempool<T>& mp) : mempool(mp) { reset_links(); }

        /**
         * @brief Destroys remaining payloads and returns their nodes to the shared pool.
         * @details Takes O(N) time for N remaining nodes and does not allocate.
         * Nodes transferred through unlink() or pop() belong to the caller and
         * are not released here. Other queues sharing the pool remain valid.
         * @warning The pool must outlive this queue. Destruction requires exclusive
         * access, as do the other queue operations.
         */
        ~queue() noexcept {
            while (auto* node = first()) remove_node(node);
        }

        /**
         * @brief Transfer nodes without moving payloads or allocating.
         * @param q Source queue to move from.
         * @details Rebind the explicit owners in O(N), or repair the two
         * endpoints of an anchored queue in O(1). Existing node pointers
         * remain valid and support O(1) removal even after the source is
         * destroyed. The source remains empty and reusable.
         * @warning The shared slab pool must outlive both queues and their nodes.
         * Like other queue operations, moving requires exclusive access.
         */
        queue(queue&& q) noexcept : mempool(q.mempool) {
            if (q.empty()) {
                reset_links();
                return;
            }
            root = q.root;
            q.reset_links();
            if constexpr (anchored) {
                root.prev->next = &root;
                root.next->prev = &root;
            } else {
                for (auto* node = first(); node; node = node->next)
                    node->owning_queue = this;
            }
        }

        /**
         * @brief Transfer a live node to the caller without returning its storage.
         * @param node Node currently linked to this queue.
         */
        void unlink(q_node<T>* node) noexcept {
            if constexpr (anchored) node->disconnect();
            else {
                if (node->prev) node->prev->next = node->next;
                else root.next = node->next;
                if (node->next) node->next->prev = node->prev;
                else root.prev = node->prev;
                static_cast<q_links<T>&>(*node) = {};
            }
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
            return enqueue(std::move(*node));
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
            return enqueue(std::move(*node));
        }

        /**
         * @brief Appends an already-constructed node.
         * @param node Detached node whose payload ownership is transferred.
         * @return Pointer to the enqueued node.
         * @warning The original pool or caller-provided storage must outlive
         * the node's use here. Removal returns storage to its original owner.
         */
        q_node<T>* enqueue(q_node<T>&& node) noexcept {
            node.prev = root.prev;
            if constexpr (anchored) {
                node.next = &root;
                root.prev->next = &node;
            } else {
                node.owning_queue = this;
                node.next = nullptr;
                if (root.prev) root.prev->next = &node;
                else root.next = &node;
            }
            root.prev = &node;
            return &node;
        }

        /**
         * @brief Save the next node before unlinking the current one in a selective scan.
         * @param node Node currently linked to this queue.
         * @return Its successor, or null at the end. The root has no live payload.
         */
        [[nodiscard]] q_node<T>* next(const q_node<T>* node) const noexcept {
            if constexpr (anchored) {
                if (node->next == &root) return nullptr;
            }
            return static_cast<q_node<T>*>(node->next);
        }

        /// @brief Borrow the first node for removal, returning null when the queue is empty.
        [[nodiscard]] q_node<T>* first() noexcept {
            if constexpr (anchored) {
                if (empty()) return nullptr;
            }
            return static_cast<q_node<T>*>(root.next);
        }

        /// @brief Check for pending payloads without exposing an empty queue's anchor.
        [[nodiscard]] bool empty() const noexcept {
            if constexpr (anchored) return root.next == &root;
            else return root.next == nullptr;
        }

        /**
         * @brief Removes the head element and returns its value.
         * @warning Assumes the queue is not empty (for performance).
         * @return The head element.
         */
        T dequeue() noexcept(std::is_nothrow_move_constructible_v<T>) {
            // NOTE: Assumes queue is not empty (for performance)
            q_node<T>* node = static_cast<q_node<T>*>(root.next);
            T val = std::forward<T>(*node->data());
            remove_node(node);
            return val;
        }

        /**
         * @brief Unlinks the head node without destroying its element.
         * @return The original detached node. Requeue it or release its payload and storage.
         * @warning The queue must be nonempty.
         */
        q_node<T>&& pop() noexcept {
            q_node<T>* node = static_cast<q_node<T>*>(root.next);
            unlink(node);
            return std::move(*node);
        }
    };

    /**
     * @brief Retire a payload directly through its neighbours or its explicit queue owner.
     * @return Whether this call removed a linked node.
     */
    template<typename T>
    bool q_node<T>::remove() noexcept {
        if constexpr (q_links<T>::anchored) {
            if (not this->prev) [[unlikely]] return false;
            destruct();
            this->disconnect();
            slab_mempool<T>::recycle(this);
        } else {
            if (not this->owning_queue) [[unlikely]] return false;
            this->owning_queue->remove_node(this);
        }
        return true;
    }
}

#endif // ACE_COMMON_QUEUE_H
