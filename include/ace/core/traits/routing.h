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
 * | @c promise_router_handle   | Provide join / cancel access to a promise's control block. |
 *
 * Runner routers are owned by @c router_slot. Built-in control routers are
 * reconstructed on demand; stateful custom control routers live in the promise.
 */
#ifndef ACE_ROUTER_H
#define ACE_ROUTER_H

#include <concepts>
#include <stdexcept>
#include <memory>
#include <type_traits>
#include <utility>
#include "ace/core/arena.h"

namespace ace::core::traits {

    /**
     * @brief Abstract interface for routers that forward coroutine asyncs
     *        from the runner into a future's waiting structure.
     *
     * @details Derived routers are created by futures (e.g., @c channel,
     * @c timeout, @c cutex) and owned by the coroutine's @c router_slot.
     * The runner calls @c redirect() after detecting the slot is occupied.
     *
     * @tparam forwarded_node_t Queue-node representation transferred to the future
     *                           (typically @c ace::omni_node).
     */
    template <typename forwarded_node_t>
    struct runner_router_handle {

        /** @brief Let concrete futures supply forwarding behavior without base-owned state. */
        runner_router_handle() noexcept = default;

        /** @brief Allow concrete routers to copy their operation state through this stateless base. */
        runner_router_handle(const runner_router_handle&) noexcept = default;

        /** @brief Allow concrete routers to transfer operation state through this stateless base. */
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

        /** @brief Permit concrete operation cleanup when a router slot releases its interface. */
        virtual ~runner_router_handle() = default;
    };

    /**
     * @brief Abstract interface for routers that manage a coroutine's
     *        external control block (join / cancel from outside the scheduler).
     *
     * @details A @c control_block_handle calls the operations bound to its
     * prefix. They resolve a built-in router on demand or reuse the custom
     * router owned by the frame. External code can use:
     *  - @c redirect(waiter) — register a waiter that will be resumed when the
     *    producer coroutine finishes.
     *  - @c cancel() — request cancellation of the producer coroutine.
     */
    struct promise_router_handle {

        /** @brief Provide a stateless observer interface for rule-specific coroutine control. */
        promise_router_handle() noexcept = default;

        /**
         * @brief Register an external waiter that will be notified on finish.
         * @param waiter Opaque task-queue node to register for completion notification.
         * @return @c true if the waiter was successfully registered.
         */
        virtual bool redirect(void* waiter) noexcept = 0;

        /**
         * @brief Cancel the associated coroutine.
         */
        virtual void cancel() noexcept = 0;

        /**
         * @brief Transfer a completed coroutine result into caller-provided storage.
         * @return Whether the implementation supplied a result; the caller checks completion.
         */
        virtual bool return_value(void*) noexcept = 0;

        /**
         * @brief Consume a pending automaton value so production may resume.
         * @details Transfers @c _return_value to the storage addressed by the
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
         * @brief Destroy the managed coroutine frame after its final reference is released.
         */
        virtual void destroy() noexcept = 0;

        /** @brief Permit cleanup of a custom router through its observer interface. */
        virtual ~promise_router_handle() = default;
    };

    namespace detail {

        /**
         * @brief Type-erased owner of an arena-allocated router.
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
            /// @brief Destroy the concrete router before its allocation returns to the arena.
            virtual ~router_owner() = default;
        };

        /**
         * @brief Stores a concrete router at a stable address for its entire lifetime.
         * @tparam handle_t Router interface.
         * @tparam router_t Concrete router type.
         */
        template<typename handle_t, typename router_t>
        struct owned_router final : router_owner<handle_t> {
            router_t value; ///< Concrete state kept stable across slot moves and forwarding.

            /// @brief Publish the interface only after successful construction.
            template<typename arg_t>
            explicit owned_router(arg_t&& arg) : value(std::forward<arg_t>(arg)) {
                this->router = std::addressof(value);
            }

            /// @brief Copy the concrete router into independent storage or reject a move-only type.
            std::unique_ptr<router_owner<handle_t>> clone() const override {
                if constexpr (std::is_copy_constructible_v<router_t>)
                    return std::make_unique<owned_router>(value);
                else
                    throw std::logic_error("router is not copy constructible");
            }
        };
    }

    /**
     * @brief Single-pointer owner of an optional arena-allocated router.
     * @details An empty slot allocates nothing. Installing a concrete router or
     * copying a populated slot allocates one chunk. Moves and nesting transfer
     * only its owning pointer, so source storage can be reused immediately.
     * The concrete router may have any size that fits the arena budget and
     * must not require alignment greater than @c arena::kAlignment.
     * Borrowed references held by the router must still outlive its use.
     * @tparam router_handle_t Interface of the stored routers.
     * @warning Synchronize access to the slot. Ownership may pass to another
     * thread, which returns storage through the arena's foreign-release protocol.
     */
    template<typename router_handle_t>
    struct router_slot {
    private:
        using owner_t = detail::router_owner<router_handle_t>;
        std::unique_ptr<owner_t> _owner; ///< One arena allocation, empty until installation.

        /// @brief Construct a replacement before releasing the old router, preserving it on failure.
        template<typename arg_t>
        router_slot& install(arg_t&& router) {
            using owned_t = detail::owned_router<router_handle_t, std::remove_cvref_t<arg_t>>;
            static_assert(alignof(owned_t) <= arena::kAlignment,
                "router alignment exceeds arena alignment");
            // make_unique uses the owner's arena-specific allocation and rollback.
            if (get() != std::addressof(router))
                _owner = std::make_unique<owned_t>(std::forward<arg_t>(router));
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
            : _owner(source ? source._owner->clone() : nullptr) {}

        /// @brief Transfer the pointer, leaving the source empty.
        constexpr router_slot(router_slot&&) noexcept = default;

        /// @brief Replace the router with an independent copy, preserving the old one on failure.
        router_slot& operator=(const router_slot& source) {
            if (this != std::addressof(source)) *this = router_slot(source);
            return *this;
        }

        /// @brief Take the source pointer, releasing any previous router.
        constexpr router_slot& operator=(router_slot&&) noexcept = default;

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
         * @param source Source slot. Empty and self transfers have no effect.
         * @return This slot.
         */
        router_slot& operator<<(router_slot& source) noexcept {
            if (source) _owner = std::move(source._owner);
            return *this;
        }

        /// @brief Forward the active router to an outer coroutine without allocating.
        void forward_from(router_slot& source) noexcept { *this << source; }

        /// @brief Destroy the active router and return its chunk to the arena.
        constexpr void release() noexcept {
            // A reattached task often arrives with a slot already cleared by its router.
            if (_owner) _owner.reset();
        }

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
