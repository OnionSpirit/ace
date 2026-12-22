/**
 * @file routing.h
 * @brief Router interfaces and arena-backed @c router_slot ownership.
 *
 * @details The <b>router pattern</b> is the primary mechanism by which ACE
 * decouples task forwarding from the runner's internal queue.
 *
 * ### How it works
 *
 * 1. A coroutine calls @c co_await some_future.
 * 2. The future's @c await_suspend() places a concrete router object into
 *    the @c router_slot stored in the coroutine's @c promise_type.
 * 3. The runner calls @c async::awake().  After resuming, it checks whether
 *    @c _runner_router is set.  If so, it calls
 *    @c router->redirect(node) instead of re-queuing.
 * 4. A successful redirect transfers the node to the future's waiting
 *    structure (e.g., a channel waiters queue or a time-wheel slot). A false
 *    result asks the runner to clear the router and reattach immediately.
 * 5. When the future becomes ready, it calls @c runner::reattach(async) to
 *    return the async to its original runner.
 *
 * ### Two router families
 *
 * | Interface | Purpose |
 * |---|---|
 * | @c runner_router_handle<C> | Move a task into a future's storage and optionally cancel it. |
 * | @c async_router_handle   | Provide join / cancel access to a promise's control block. |
 *
 * Runner routers are owned by @c router_slot. Control routers live in the promise.
 */
#ifndef ACE_ROUTER_H
#define ACE_ROUTER_H

#include <concepts>
#include <stdexcept>
#include <memory>
#include <type_traits>
#include <utility>
#include "ace/core/arena.h"
#include "ace/core/tools/macro.h"

namespace ace::core::traits {

    /**
     * @brief Abstract interface for routers that forward coroutine asyncs
     *        from the runner into a future's waiting structure.
     *
     * @details Derived routers are created by futures (e.g., @c channel,
     * @c timeout, @c cutex) and owned by the coroutine's @c router_slot.
     * The runner calls @c redirect() after detecting the slot is occupied.
     *
     * @tparam forwarded_node_t The coroutine async type being forwarded
     *                           (typically @c ace::task).
     */
    template <typename forwarded_node_t>
    struct runner_router_handle {

        /** @brief Default constructor. */
        runner_router_handle() noexcept = default;

        /** @brief Copy constructor. */
        runner_router_handle(const runner_router_handle&) noexcept = default;

        /** @brief Move constructor. */
        runner_router_handle(runner_router_handle&&) noexcept = default;

        /**
         * @brief Attempts to transfer the coroutine async into future storage.
         * @param node Queue node for the suspended coroutine async to enqueue.
         * @return @c true when the router accepted ownership; @c false when the
         * runner must clear the router and immediately reattach the node.
         */
        virtual bool redirect(forwarded_node_t node) {
            throw std::logic_error("runner_router_handle::redirect(...) - called but not overridden");
        };

        /**
         * @brief Cancel the pending operation.
         * @details The default implementation is a no-op; derived routers
         * override it to cancel the pending operation and wake all associated
         * waiters.
         */
        virtual void cancel() {};

        /** @brief Default destructor. */
        virtual ~runner_router_handle() = default;
    };

    /**
     * @brief Abstract interface for routers that manage a coroutine's
     *        external control block (join / cancel from outside the scheduler).
     *
     * @details This router is installed into a @c control_block by
     * @c async::setup_control_block() and accessed through
     * @c control_block_handle.  It allows external code to:
     *  - @c redirect(waiter) — register a waiter that will be resumed when the
     *    producer coroutine finishes.
     *  - @c cancel() — request cancellation of the producer coroutine.
     */
    struct async_router_handle {

        /** @brief Default constructor. */
        async_router_handle() noexcept = default;

        /**
         * @brief Register an external waiter that will be notified on finish.
         * @param waiter  Pointer to the @c ace::task async to notify.
         * @return @c true if the waiter was successfully registered.
         */
        virtual bool redirect(void* waiter) noexcept = 0;

        /**
         * @brief Cancel the associated coroutine.
         */
        virtual void cancel() noexcept = 0;

        /**
         * @brief Taking return value from a task
         * @return @c false if it is not automaton or task doesn't finished
         */
        virtual bool return_value(void*) noexcept = 0;

        /**
         * @brief Taking a yielded value from automaton coroutine
         * @details Copies @c _return_value to the storage addressed by the
         * unnamed pointer argument and sets status to @c e_executed.
         * @return @c true if value was captured, @c false otherwise
         */
        virtual bool yield_value(void*) noexcept { return false; }

        /**
         * @brief Check if coroutine has a yielded value ready
         * @return @c true if status is e_executed_with_value and not done
         */
        virtual bool has_yield() noexcept { return false; }

        /**
         * @brief Register a waiter to be resumed on the next yielded value.
         * @details The unnamed pointer argument addresses the @c omni_node
         * waiter to register.
         * @return @c true if the waiter was registered, @c false otherwise.
         */
        virtual bool set_yield_waiter(void* /* omni_node */) noexcept { return false; }

        /**
         * @brief Cancel a previously registered yield waiter.
         * @return @c true if the yield waiter was canceled, @c false otherwise.
         */
        virtual bool cancel_yield() noexcept { return false; }

        /**
         * @brief manual destroy of the stack frame
         */
        virtual void destroy() noexcept = 0;

        /** @brief Default destructor. */
        virtual ~async_router_handle() = default;
    };

    namespace detail {

        /**
         * @brief Type-erased arena allocation shared by all slot capacities.
         * @tparam handle_t Interface exposed by the slot.
         * @details The interface may be a non-leading base of a final router.
         * Keep its adjusted address alongside the object, outside the promise.
         */
        template<typename handle_t>
        struct router_owner {
            handle_t* router; ///< Borrowed interface of the embedded concrete router.

            /// @brief Allocate one owner and its router in the current thread's arena.
            static void* operator new(std::size_t bytes) {
                return arena::get_instance().allocate(bytes);
            }

            /// @brief Return storage on destruction or failed construction, including foreign releases.
            static void operator delete(void* storage) noexcept {
                arena::get_instance().deallocate(storage, 0);
            }

            /// @brief Make an independent copy or throw if the router is move-only.
            virtual std::unique_ptr<router_owner> clone() const = 0;
            /// @brief Concrete size for transfers to a smaller capacity.
            virtual std::size_t size() const noexcept = 0;
            virtual ~router_owner() = default;
        };

        /**
         * @brief Stores a concrete router at a stable address for its entire lifetime.
         * @tparam handle_t Router interface.
         * @tparam router_t Concrete router type.
         */
        template<typename handle_t, typename router_t>
        struct owned_router final : router_owner<handle_t> {
            router_t value;

            /// @brief Publish the interface only after successful construction.
            template<typename arg_t>
            explicit owned_router(arg_t&& arg) : value(std::forward<arg_t>(arg)) {
                this->router = std::addressof(value);
            }

            std::unique_ptr<router_owner<handle_t>> clone() const override {
                if constexpr (std::is_copy_constructible_v<router_t>)
                    return std::make_unique<owned_router>(value);
                else
                    throw std::logic_error("router is not copy constructible");
            }

            std::size_t size() const noexcept override { return sizeof(router_t); }
        };
    }

    /**
     * @brief Single-pointer owner of an optional arena-allocated router.
     * @details An empty slot allocates nothing. Installing a concrete router or
     * copying a populated slot allocates one chunk. Moves and nesting transfer
     * only its owning pointer, so source storage can be reused immediately.
     * Borrowed references held by the router must still outlive its use.
     * @tparam router_handle_t Interface of the stored routers.
     * @tparam slot_memsize_v Maximum concrete router size in bytes.
     * @warning Synchronize access to the slot. Ownership may pass to another
     * thread, which returns storage through the arena's foreign-release protocol.
     */
    template<typename router_handle_t, std::size_t slot_memsize_v = ACE_ROUTER_MEM_SIZE>
    struct router_slot {
    private:
        template<typename, std::size_t> friend struct router_slot;
        using owner_t = detail::router_owner<router_handle_t>;
        owner_t* _owner {}; ///< Sole owner of the arena allocation, null in an empty slot.

        /// @brief Adopt the new owner before destroying the previous router.
        constexpr void replace(owner_t* next) noexcept {
            if (auto* previous = std::exchange(_owner, next)) delete previous;
        }

        template<typename arg_t>
        router_slot& install(arg_t&& router) {
            using router_t = std::remove_cvref_t<arg_t>;
            static_assert(sizeof(router_t) <= slot_memsize_v,
                "[router_carry]: router size can't be larger than passed slot memsize");
            static_assert(alignof(router_t) <= ACE_BUS_SIZE,
                "router alignment exceeds slot alignment");
            if (get() != std::addressof(router))
                replace(new detail::owned_router<router_handle_t, router_t>(
                    std::forward<arg_t>(router)));
            return *this;
        }

    public:
        /// @brief Construct an empty slot without touching the arena.
        router_slot() noexcept = default;

        /**
         * @brief Create an independent copy of the active router, if present.
         * @param source Slot to copy.
         * @throws std::logic_error for a move-only router.
         * @throws std::bad_alloc if the arena cannot allocate a copy.
         */
        router_slot(const router_slot& source)
            : _owner(source ? source._owner->clone().release() : nullptr) {}

        /// @brief Transfer the pointer, leaving the source empty.
        constexpr router_slot(router_slot&& source) noexcept : _owner(std::exchange(source._owner, nullptr)) {}

        /// @brief Destroy the owned router, including after transfer to another thread.
        constexpr ~router_slot() { release(); }

        /// @brief Replace the router with an independent copy, preserving the old one on failure.
        router_slot& operator=(const router_slot& source) {
            if (this != std::addressof(source)) *this = router_slot(source);
            return *this;
        }

        /// @brief Take the source pointer, releasing any previous router.
        constexpr router_slot& operator=(router_slot&& source) noexcept {
            replace(std::exchange(source._owner, nullptr));
            return *this;
        }

        /**
         * @brief Install a copy of a concrete router.
         * @tparam router_t Concrete router type.
         * @param router Router to copy.
         * @return This slot.
         * @throws std::bad_alloc on arena exhaustion. Construction exceptions propagate.
         */
        template<typename router_t>
        requires std::derived_from<router_t, router_handle_t>
        router_slot& operator=(const router_t& router) { return install(router); }

        /**
         * @brief Move a concrete router into a new arena allocation.
         * @tparam router_t Concrete router type.
         * @param router Router to move.
         * @return This slot.
         * @throws std::bad_alloc on arena exhaustion. Construction exceptions propagate.
         */
        template<typename router_t>
        requires std::derived_from<router_t, router_handle_t>
        router_slot& operator=(router_t&& router) { return install(std::forward<router_t>(router)); }

        /**
         * @brief Transfer ownership without relocating the router.
         * @tparam capacity Source slot capacity.
         * @param source Source slot. Empty and self transfers have no effect.
         * @return This slot.
         * @throws std::logic_error if the concrete router exceeds the destination
         * capacity. Both slots then retain their original owners.
         */
        template<std::size_t capacity>
        router_slot& operator<<(router_slot<router_handle_t, capacity>& source)
            noexcept(capacity <= slot_memsize_v) {
            if (not source) return *this;
            if constexpr (capacity > slot_memsize_v) {
                if (source._owner->size() > slot_memsize_v)
                    throw std::logic_error("router exceeds destination capacity");
            }
            replace(std::exchange(source._owner, nullptr));
            return *this;
        }

        /// @brief Forward the active router to an outer coroutine without allocating.
        void forward_from(router_slot& source) noexcept { *this << source; }

        /// @brief Destroy the active router and return its chunk to the arena.
        constexpr void release() noexcept { replace(nullptr); }

        /**
         * @brief Detach the router and return its ownership without relocating it.
         * @return A slot owning the previous router. Discarding it releases the
         * router at the end of the full expression.
         */
        router_slot reset() noexcept { return std::move(*this); }

        /// @brief Borrow the router until release or replacement, or return null.
        [[nodiscard]] router_handle_t* get() const noexcept {
            return _owner ? _owner->router : nullptr;
        }

        /// @brief Access a nonempty slot's router.
        router_handle_t* operator->() const noexcept { return get(); }

        /// @brief Whether the slot owns a router.
        explicit operator bool() const noexcept { return static_cast<bool>(_owner); }
    };

}

#endif //ACE_ROUTER_H
