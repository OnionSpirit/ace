/**
 * @file routing.h
 * @brief Router interfaces and the @c router_slot in-place storage.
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
 * | @c control_router_handle   | Provide join / cancel access to a promise's control block. |
 *
 * Both are stored in-place inside @c router_slot to avoid heap indirection.
 */
#ifndef ACE_ROUTER_H
#define ACE_ROUTER_H

#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include "memory.h"
#include "ace/core/tools/macro.h"

namespace ace::core::traits {

    /**
     * @brief Abstract interface for routers that forward coroutine asyncs
     *        from the runner into a future's waiting structure.
     *
     * @details Derived routers are created by futures (e.g., @c channel,
     * @c timeout, @c cutex) and stored inside the coroutine's @c router_slot.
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

    /**
     * @brief In-place storage that holds exactly one router object.
     *
     * @details @c router_slot avoids a heap allocation by storing the
     * router in a fixed-size aligned byte array (@c _area).  A raw pointer
     * @c _router is used as a discriminant (null ↔ empty).
     *
     * The slot supports four operations:
     *  - @b Assignment (@c operator=) — placement-new a new router,
     *    destroying the previous one if present.
     *  - @b Relocation (@c operator<<) — move the concrete object into independent storage.
     *  - @b Forwarding (@c forward_from) — transfer ownership while retaining source storage.
     *  - @b Release (@c release()) — explicitly destroy and nullify.
     *
     * @tparam router_handle_t  The abstract base type of stored routers.
     * @tparam slot_memsize_v      Maximum byte size of a concrete router
     *                             object.  Defaults to @c ACE_ROUTER_MEM_SIZE.
     *
     * @warning All concrete routers stored in this slot @b must fit within
     * @c slot_memsize_v bytes and have alignment at most @c ACE_BUS_SIZE.
     * Compile-time assertions enforce these storage requirements.
     */
    template <typename router_handle_t, std::size_t slot_memsize_v = ACE_ROUTER_MEM_SIZE>
    struct router_slot {

        /// @brief Construct an empty slot without initializing unused raw storage.
        router_slot() noexcept {}

        /// @brief Copy the concrete router into independent storage.
        /// @throws std::logic_error if the concrete router is not copy constructible.
        router_slot(const router_slot& source) {
            if (source._router) {
                _router = source._relocate(_area, source._router, true, slot_memsize_v);
                _relocate = source._relocate;
            }
        }

        /// @brief Move the concrete router into independent storage.
        router_slot(router_slot&& source) noexcept { *this << source; }

        /// @brief Copy the concrete router, retaining independent storage.
        /// @throws std::logic_error if the source router occupies this slot's storage.
        router_slot& operator=(const router_slot& source) {
            if (this == std::addressof(source)) return *this;
            release();
            if (source._router) {
                _router = source._relocate(_area, source._router, true, slot_memsize_v);
                _relocate = source._relocate;
            }
            return *this;
        }

        /// @brief Move the concrete router, retaining independent storage.
        router_slot& operator=(router_slot&& source) noexcept {
            if (this == std::addressof(source)) return *this;
            release();
            return *this << source;
        }

        /**
         * @brief Copy-assign a concrete router into this slot.
         * @details Destroys the previous router before copy construction.
         * @tparam router_t  Concrete router type (must derive from
         *                      @c router_handle_t).
         * @param router  Router to copy-construct in-place.
         * @return Reference to @c *this.
         */
        template <typename router_t>
        requires std::derived_from<router_t, router_handle_t>
        router_slot& operator =(const router_t& router) {
            static_assert(sizeof(router_t) <= slot_memsize_v,
            "[router_carry]: router size can't be larger than passed slot memsize");
            static_assert(alignof(router_t) <= ACE_BUS_SIZE,
                "router alignment exceeds slot alignment");
            if (dynamic_cast<const void*>(_router) == dynamic_cast<const void*>(std::addressof(router)))
                return *this;
            release();
            _router = new (_area) router_t(router);
            _relocate = relocate<router_t>;
            return *this;
        }

        /**
         * @brief Move-assign a concrete router into this slot.
         * @details Calls @c release() first to destroy any existing router,
         * then move-constructs the new one in-place.
         * @tparam router_t  Concrete router type (must derive from
         *                      @c router_handle_t).
         * @param router  Router to move-construct in-place.
         * @return Reference to @c *this.
         */
        template <typename router_t>
        requires std::derived_from<router_t, router_handle_t>
        router_slot& operator =(router_t&& router) {
            static_assert(sizeof(router_t) <= slot_memsize_v,
            "[router_carry]: router size can't be larger than passed slot memsize");
            static_assert(alignof(router_t) <= ACE_BUS_SIZE,
                "router alignment exceeds slot alignment");
            if (dynamic_cast<const void*>(_router) == dynamic_cast<const void*>(std::addressof(router)))
                return *this;
            release();
            _router = new (_area) router_t(std::forward<router_t>(router));
            _relocate = relocate<std::remove_reference_t<router_t>>;
            return *this;
        }

        /**
         * @brief Relocate a router into this slot and empty its source.
         * @details The destination owns its storage independently of the source.
         * The concrete move constructor must not throw. Empty and self transfers
         * preserve the destination. The concrete router must fit this slot.
         * @tparam carry_t Compatible router slot type.
         * @param carry Source slot.
         * @return Reference to this slot.
         */
        template<typename carry_t>
        requires requires { carry_t::_router; carry_t::_area; carry_t::_relocate; }
        router_slot& operator <<(carry_t& carry) noexcept {
            if (static_cast<const void*>(this) == static_cast<const void*>(std::addressof(carry)))
                return *this;
            if (not carry._router) return *this;
            release();
            _router = carry._relocate(_area, carry._router, false, slot_memsize_v);
            _relocate = carry._relocate;
            carry.reset();
            return *this;
        }

        /**
         * @brief Forward ownership while retaining the router in source storage.
         * @details The source storage must outlive release of this slot and must
         * not be reused to construct another router before that release. Nested
         * coroutine frames satisfy this when the outer router is released before
         * the inner frame is resumed or destroyed. No object relocation occurs.
         * @param source Source slot whose router becomes owned by this slot.
         */
        void forward_from(router_slot& source) noexcept {
            if (this == std::addressof(source)) return;
            if (not source._router) return;
            release();
            _router = source._router;
            _relocate = source._relocate;
            source.reset();
        }

        /**
         * @brief Destroy the held router and set the pointer to null.
         * @details Calls the virtual destructor of the concrete router type.
         */
        void release() {
            if (_router) {
                _router->~router_handle_t();
                _router = nullptr;
                _relocate = nullptr;
            }
        }

        /**
         * @brief Null the router pointer without calling its destructor.
         * @details Use this when ownership has been transferred elsewhere
         * (e.g., via @c operator<<).
         */
        void reset() {
            _router = nullptr;
            _relocate = nullptr;
        }

        /// @brief Access the held router.  Returns @c nullptr if empty.
        [[nodiscard]] router_handle_t* get() const { return _router; }

        /// @brief Arrow operator for direct method access on the router.
        router_handle_t* operator->() const { return get(); }

        /// @brief @c true if a router is currently held.
        explicit operator bool() const { return _router != nullptr; };

        /** @brief Destructor: releases the held router. */
        ~router_slot() { release(); };

        /** @brief Relocate a concrete router, respecting its object lifetime. */
        template<typename router_t>
        static router_handle_t* relocate(void* destination, router_handle_t* source,
                                         bool copy, std::size_t capacity) {
            if (sizeof(router_t) > capacity)
                throw std::logic_error("router exceeds destination capacity");
            auto* concrete = dynamic_cast<router_t*>(source);
            // A forwarded router may be returned to its original storage.
            // Its lifetime is already active there, so only move ownership.
            if (destination == static_cast<void*>(concrete)) {
                if (copy)
                    throw std::logic_error("cannot copy a router into its own storage");
                return source;
            }
            if (copy) {
                if constexpr (std::is_copy_constructible_v<router_t>)
                    return new (destination) router_t(*concrete);
                else
                    throw std::logic_error("router is not copy constructible");
            }
            auto* result = new (destination) router_t(std::move_if_noexcept(*concrete));
            concrete->~router_t();
            return result;
        }

        router_handle_t* (*_relocate)(void*, router_handle_t*, bool, std::size_t) {};
        router_handle_t* _router {nullptr};                        ///< Owned router in local or forwarded storage.
        alignas(ACE_BUS_SIZE) uint8_t _area [slot_memsize_v];            ///< Raw storage initialized by placement construction.
    };

}

#endif //ACE_ROUTER_H
