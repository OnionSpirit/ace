/**
 * @file task_nodes.h
 * @brief Keep task storage local to a queue while nodes travel between runners.
 *
 * @details A task may pass through a regular queue, an insertion queue and a
 * roaming cutex waiter queue without changing its node. All three must agree
 * on how to release it, including during queue destruction.
 */
#ifndef ACE_TASK_NODES_H
#define ACE_TASK_NODES_H

#include <atomic>
#include <cstddef>
#include <memory>
#include <thread>
#include <type_traits>
#include <utility>
#include <nukes/dynamic/regular_freelist.h>
#include <nukes/dynamic/serialized_freelist.h>

#include "ace/core/async.h"

namespace ace::core::detail {

    /**
     * @brief Supply both Nukes task node representations from stable, reusable pages.
     * @details A queue owns a pool and each checked-out slot pins that pool until
     * its payload has been destroyed. This lets a receiving runner finish a task
     * after the original runner has gone away. Only metadata changes need the gate.
     */
    class task_nodes {
        using regular = nukes::detail::nodes::dyn_reg_node<task>;
        using atomic = nukes::detail::nodes::dyn_node<task>;
        struct pool;

        /**
         * @brief Let either queue representation identify its storage after a transfer.
         * @details A slot consists of two adjacent cells. A live node is a direct
         * union member, so its address converts back to the first cell even when
         * the task is polymorphic. The second cell keeps the owner and free link
         * alive across node destruction and raw returns.
         */
        union cell {
            /// @brief Preserve both the payload and queue link when returning a live node.
            struct links {
                pool* home;
                cell* next;
            };

            regular local;
            atomic remote;
            links owner;

            /// @brief Start empty. The pool constructs the selected node only on capture.
            cell() noexcept {}
            /// @brief The pool destroys the active node before releasing its page.
            ~cell() noexcept {}

            /// @brief Access the persistent links from the first cell of a slot.
            links& meta() noexcept { return this[1].owner; }

            /**
             * @brief Address the representation selected by the allocating queue.
             * @tparam Node The regular or atomic Nukes node type.
             * @return Address of the selected member for construction or live access.
             */
            template<typename Node>
            Node* as() noexcept {
                if constexpr (std::is_same_v<Node, regular>) return &local;
                else return &remote;
            }

            /**
             * @brief Recover the containing union while its node is still alive.
             * @param node Exclusive task node previously captured from a compatible queue.
             * @return First cell of the slot holding this node.
             */
            static cell* from(void* node) noexcept { return static_cast<cell*>(node); }
        };
        static_assert(sizeof(regular) == sizeof(atomic));
        static_assert(alignof(regular) == alignof(atomic));

        /// @brief Keep metadata accessible via array indexing from the captured cell.
        struct slot {
            cell cells[2];
            /// @brief Start the link lifetime once, independent of later node lifetimes.
            slot() noexcept { std::construct_at(&cells[1].owner); }
        };

        static constexpr std::size_t capacity = 256;

        /// @brief Grow by bounded chunks without moving any parked tasks.
        struct page {
            page* next = nullptr;
            slot slots[capacity];
        };

        /**
         * @brief Allocate from the same thread-independent storage as other Nukes nodes.
         * @tparam T The pool state or one page of unoccupied slots.
         * @return A constructed block, or null on allocation failure.
         */
        template<typename T>
        static ACE_COLD T* allocate() noexcept {
            static_assert(std::is_nothrow_default_constructible_v<T>);
            try {
                auto* storage = nukes_node_arena::allocate(sizeof(T), alignof(T));
                return std::construct_at(static_cast<T*>(storage));
            } catch (...) {
                return nullptr;
            }
        }

        /**
         * @brief Reclaim an empty block even if the allocating thread has exited.
         * @tparam T Original allocation type.
         * @param block Exclusive storage with no remaining live task nodes.
         */
        template<typename T>
        static ACE_COLD void dispose(T* block) noexcept {
            std::destroy_at(block);
            nukes_node_arena::deallocate(block, sizeof(T), alignof(T));
        }

        /// @brief Track outstanding nodes separately from the queue's lifetime.
        struct pool {
            std::atomic_flag gate = ATOMIC_FLAG_INIT;
            bool retired = false; ///< The last foreign return must free this pool.
            bool occupied = false; ///< The first slot is checked out, normally as an MPSC dummy.
            bool local = false; ///< Select the original node type for destruction after migration.
            std::size_t live = 0; ///< Includes the first slot and live raw returns.
            std::size_t peak = 0; ///< Previously issued capacity for the freelist empty snapshot.
            page* first = nullptr;
            page* current = nullptr;
            std::size_t cursor = 0;
            cell* released = nullptr; ///< Individually reusable slots while other tasks remain active.
            cell* raw = nullptr; ///< Nodes returned with live payloads.
            slot initial; ///< Permit an empty queue to keep its dummy without allocating a page.

            /// @brief Serialize only this pool's metadata, including cross-runner returns.
            void lock() noexcept {
                while (gate.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
            }

            /// @brief Publish the updated links before another producer can acquire a slot.
            void unlock() noexcept { gate.clear(std::memory_order_release); }

            /**
             * @brief Continue through existing pages or add one outside the gate.
             * @return False on allocation failure, with the gate still held.
             * @details Page links remain stable until pool teardown. A concurrent
             * producer may fill this link, or a return may rewind the cursor
             * during allocation. The caller rechecks both under the gate.
             */
            ACE_COLD ACE_NOINLINE bool advance() noexcept {
                auto*& next = current ? current->next : first;
                if (next) {
                    current = next;
                    cursor = 0;
                    return true;
                }
                unlock();
                auto* spare = allocate<page>();
                lock();
                if (not next) next = spare;
                else if (spare) {
                    unlock();
                    dispose(spare);
                    lock();
                }
                return next != nullptr;
            }

            /**
             * @brief Reserve one slot before constructing its payload outside the gate.
             * @tparam Node Representation requested by the capturing queue.
             * @return A live node, or null if growth failed.
             */
            template<typename Node>
            ACE_NOINLINE Node* acquire() noexcept {
                lock();
                cell* item;
                for (;;) {
                    if (raw) {
                        item = raw;
                        raw = item->meta().next;
                        unlock();
                        return item->as<Node>();
                    }
                    if (released) {
                        item = released;
                        released = item->meta().next;
                    } else if (not occupied) {
                        item = initial.cells;
                        occupied = true;
                    } else if (not current or cursor == capacity) {
                        if (not advance()) {
                            unlock();
                            return nullptr;
                        }
                        continue;
                    } else {
                        item = current->slots[cursor++].cells;
                    }
                    break;
                }
                if (++live > peak) peak = live;
                unlock();
                item->meta().home = this;
                static_assert(std::is_nothrow_default_constructible_v<Node>);
                return std::construct_at(item->as<Node>());
            }

            /// @brief Free retained pages after the last owner leaves. Consumes the locked pool.
            ACE_COLD ACE_NOINLINE void destroy() noexcept {
                while (first) {
                    auto* head = std::exchange(first, first->next);
                    dispose(head);
                }
                dispose(this);
            }

            /**
             * @brief Destroy a task before making its storage available to any producer.
             * @param item Exclusively owned slot, potentially received from another queue.
             * @details Frame destruction can synchronously publish more work. The
             * slot pins its home pool until all callbacks finish outside the gate.
             */
            static ACE_NOINLINE void release(cell* item) noexcept {
                auto* source = item->meta().home;
                if (source->local) std::destroy_at(item->as<regular>());
                else std::destroy_at(item->as<atomic>());
                source->recycle(item);
            }

            /**
             * @brief Return a destroyed slot to its original pool in constant time.
             * @param item Storage whose node lifetime has ended.
             * @details Only a completely drained sequence of pages may rewind.
             * The separate first slot may still hold a queue's permanent dummy.
             */
            void recycle(cell* item) noexcept {
                lock();
                if (item == initial.cells) occupied = false;
                else {
                    item->meta().next = released;
                    released = item;
                }
                if (--live == static_cast<std::size_t>(occupied)) {
                    if (retired and not occupied) return destroy();
                    released = nullptr;
                    current = first;
                    cursor = 0;
                }
                unlock();
            }

            /// @brief Drop queue ownership while permitting outstanding tasks to finish elsewhere.
            ACE_COLD ACE_NOINLINE void retire() noexcept {
                while (raw) {
                    auto* head = std::exchange(raw, raw->meta().next);
                    release(head);
                }
                lock();
                retired = true;
                if (live == 0) destroy();
                else unlock();
            }
        };

    public:
        /**
         * @brief Adapt Nukes capture and release to the common task storage.
         * @tparam Local Whether newly captured nodes use the regular queue representation.
         * @warning Synchronize queue moves and destruction with its users.
         * Other queues may still release nodes previously acquired here.
         */
        template<bool Local>
        class list {
            using Node = std::conditional_t<Local, regular, atomic>;
            std::atomic<pool*> _pool {}; ///< Lazily allocated so an observer-only queue stays small.

            /// @brief Publish a single pool even if several producers first capture concurrently.
            ACE_COLD ACE_NOINLINE pool* create() noexcept {
                auto* fresh = allocate<pool>();
                if (not fresh) return nullptr;
                fresh->local = Local;
                pool* active = nullptr;
                if (_pool.compare_exchange_strong(active, fresh, std::memory_order_acq_rel))
                    return fresh;
                dispose(fresh);
                return active;
            }

            /// @brief Reuse the published pool or retry after a failed first allocation.
            pool* get() noexcept {
                auto* active = _pool.load(std::memory_order_acquire);
                return active ? active : create();
            }

        public:
            list() noexcept = default;
            ~list() {
                if (auto* active = _pool.load(std::memory_order_relaxed)) active->retire();
            }

            /**
             * @brief Transfer the stable owner without relocating nodes.
             * @param other Source list, left empty.
             */
            list(list&& other) noexcept : _pool(other._pool.exchange(nullptr)) {}

            /**
             * @brief Retire the previous pool and leave the moved-from queue reusable.
             * @param other Source list. Self-move preserves the pool.
             * @return This list with the transferred storage.
             */
            list& operator=(list&& other) noexcept {
                if (this != &other) {
                    auto* old = _pool.exchange(other._pool.exchange(nullptr));
                    if (old) old->retire();
                }
                return *this;
            }

            /**
             * @brief Supply storage with a live payload for queue insertion.
             * @param result Receives a node or null on allocation failure.
             * @return True on successful capture.
             */
            [[nodiscard]] bool capture(Node*& result) noexcept {
                pool* active = get();
                result = active ? active->acquire<Node>() : nullptr;
                return result != nullptr;
            }

            /**
             * @brief Retire a node through the pool that supplied its storage.
             * @param node Exclusive node, cleared before payload destruction.
             * @return False for a null input.
             */
            bool release(Node*& node) noexcept {
                if (not node) return false;
                pool::release(cell::from(std::exchange(node, nullptr)));
                return true;
            }

            /**
             * @brief Queue a live payload for reuse without ending its lifetime.
             * @param node Exclusive node of this representation, retained until capture or destruction.
             * @return False for null or when the receiving pool could not be created.
             */
            bool raw_release(void* node) noexcept {
                if (not node) return false;
                pool* active = get();
                if (not active) return false;
                auto* item = cell::from(node);
                active->lock();
                item->meta().next = active->raw;
                active->raw = item;
                active->unlock();
                return true;
            }

            /// @brief Return true if no previously issued slot is available for reuse.
            [[nodiscard]] bool empty() const noexcept {
                auto* active = _pool.load(std::memory_order_acquire);
                if (not active) return true;
                active->lock();
                const bool exhausted = not active->raw and active->live == active->peak;
                active->unlock();
                return exhausted;
            }
        };

        using concurrent_list = list<false>;
        using local_list = list<true>;
    };
}

namespace nukes::dynamic::reclamation_detail {
    /// @brief Give MPSC, roaming MPSC and MPMC task queues the same release protocol.
    template<>
    class serialized_freelist<detail::nodes::dyn_node<ace::task>>
        : public ace::core::detail::task_nodes::concurrent_list {};
}

namespace nukes::dynamic {
    /**
     * @brief Let local queues also return nodes received through an ACE router.
     * @tparam N Reserved Nukes freelist parameter.
     */
    template<std::size_t N>
    struct reg_freelist<detail::nodes::dyn_reg_node<ace::task>, N>
        : ace::core::detail::task_nodes::local_list {};
}

#endif // ACE_TASK_NODES_H
