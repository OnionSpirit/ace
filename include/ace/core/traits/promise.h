/**
 * @file promise.h
 * @brief Promise traits, return-value specializations, and lifecycle states
 *        for ACE coroutines.
 *
 * @details This file defines the building blocks that the C++20 coroutine
 * machinery requires from a promise type:
 *
 *  - <b>@c promise_lifecycle</b> — lifecycle state enum shared between
 *    the runner and the coroutine.
 *  - <b>@c lazy_rule / @c eager_rule / @c automaton_rule</b> — rule bases that
 *    control whether a coroutine suspends at creation (@c lazy_rule, used by
 *    @c ace::async) or runs immediately (@c eager_rule, used by
 *    @c ace::promise), and that add @c return_value() / @c yield_value() /
 *    @c return_void() to a promise type.
 *  - <b>@c promise_traits<derived_t, promise_rule_t, return_t></b> — full
 *    promise base that aggregates the rule base,
 *    @c await_transform() overloads for all future concepts,
 *    intrusive @c operator new / @c operator delete for control-block
 *    prefix allocation, and optional tracing support.
 *
 * @see ace::async, ace::core::control_block
 */
#ifndef ACE_PROMISE_H
#define ACE_PROMISE_H

#include <concepts>
#include <coroutine>
#include <limits>
#include <type_traits>
#include <memory>
#include <variant>
#include <utility>

#include "ace/core/traits/future.h"
#include "ace/core/control.h"
#include "ace/core/tools/macro.h"
#include "ace/core/tools/id_alloc.h"
#include "ace/core/arena.h"
#include "ace/core/config.h"

namespace ace::core::detail {
    /// @brief Destroy an ACE frame while preserving forced teardown context.
    inline void destroy_frame(std::coroutine_handle<> frame) noexcept;
}

namespace ace::core::traits {
    template <typename async_t, typename returnT, template <typename> typename promise_rule_t>
    class promise_router;
}

namespace ace::core {

    /**
     * @brief Mandatory state shared by all promise specializations.
     * @details Each frame owns one set of flags. Nested awaits and cutex
     * acquisitions borrow its address to update only the roaming policy.
     * @warning Adjacent bit-fields share a memory location. Serialize writes
     * with all other accesses, including across runner handoffs.
     */
    struct promise_flags {
        bool emergency : 1 { cfg::g_config._emergency_default }; ///< Fire backups on unhandled exceptions.
        bool roaming : 1 { false }; ///< The task may migrate between runners.
        bool polling : 1 { false }; ///< The task belongs in the low-priority service pool.
        bool insured : 1 { false }; ///< The top backup is a one-shot insure record.
        bool insured_prev : 1 { false }; ///< Insure was armed at the previous await boundary.
        bool observer_visit : 1 { false }; ///< A bare reattach operand visits its target without moving observer state.
        bool channel_parked : 1 { false }; ///< The owner must retire a parked channel registration on dequeue.
        bool reserved : 1 { false }; ///< Initialize the entire byte so construction need not preserve padding bits.
    };

    /**
     * @brief Base that exposes the control-block pointer and the lifecycle
     *        status accessors to promise types.
     */
    struct promise_primitives {

        /**
         * @brief Control router implementation supplied to coroutine types.
         * @tparam async_t Owning coroutine type.
         * @tparam returnT Value produced by the coroutine.
         * @tparam promise_rule_t Coroutine rule template.
         */
        template <typename async_t, typename returnT, template <typename> typename promise_rule_t>
        using promise_router = traits::promise_router<async_t, returnT, promise_rule_t>;

    private:
        /**
         * @brief Keep exception construction out of the hot lifecycle accessors.
         * @param message Diagnostic for the attempted read or write.
         * @throws std::runtime_error Always, as the promise has no control block.
         */
        [[noreturn, gnu::cold]] static void missing_block(const char* message) {
            throw std::runtime_error(message);
        }

    public:
        control_block*     _block  { nullptr };  ///< Pointer to the intrusive control block (set on coroutine construction).

        /**
         * @brief Read the current lifecycle status from the control block.
         * @return Current @c promise_lifecycle value.
         * @throw std::runtime_error if the control block pointer is null.
         */
        [[nodiscard]] promise_lifecycle status() {
            if (not _block)
                missing_block("trying to get status from a frame control block that is null");
            return _block->_status;
        }

        /**
         * @brief Write a new lifecycle status to the control block.
         * @param status  New @c promise_lifecycle value.
         * @return The stored status value.
         * @throw std::runtime_error if the control block pointer is null.
         */
        promise_lifecycle status(const promise_lifecycle status) {
            if (not _block)
                missing_block("trying to set status to a frame control block that is null");
            return _block->_status = status;
        }
    };


    /**
     * @brief Base that provides @c return_value() and @c yield_value()
     *        to a promise type for non-void coroutines.
     *
     * @details This specialization handles coroutines that return a value via
     * @c co_return expr or produce intermediate values via @c co_yield expr.
     *
     * @tparam returnT   The value type returned by @c co_return.
     */
    template <typename returnT>
    struct automaton_rule : promise_primitives {

        static_assert(not std::is_void_v<returnT>, "It is forbidden to create an <automaton> with <void> return type");

        alignas(ACE_BUS_SIZE) returnT _return_value {}; ///< Storage for the value produced by @c co_return.

        /**
         * @brief Called by the coroutine machinery when @c co_return expr is executed.
         * @details Stores the value and transitions status to @c e_finished.
         * @param return_value  Value produced by @c co_return.
         * @return @c std::suspend_never — no suspension after returning.
         */
        auto return_value(returnT return_value) {
            _return_value = std::forward<std::remove_reference_t<returnT>>(return_value);
            status(e_finished);
            return std::suspend_never{};
        }

        /**
         * @brief Called by the coroutine machinery when @c co_yield expr is executed.
         * @details Stores the intermediate value and transitions status to
         * @c e_executed_with_value, then suspends the coroutine.
         * @param yield_value  Value produced by @c co_yield.
         * @return @c std::suspend_always — suspends after yielding.
         */
        auto yield_value(returnT yield_value) {
            status(e_executed_with_value);
            _return_value = yield_value;
            return std::suspend_always{};
        }

        /// @brief Returns @c std::suspend_always — suspends at creation.
        consteval static auto initial_result() noexcept { return std::suspend_always{}; };
    };


    /**
     * @brief Base that provides @c return_value()
     *        to a promise type for lazy non-void coroutines.
     *
     * @details This specialization handles lazy coroutines that return a value via
     * @c co_return expr.
     * Used by @c ace::async<T>. @c initial_suspend() returns
     * @c std::suspend_always, so the coroutine does not run until it is
     * explicitly scheduled or awaited.
     *
     * @tparam returnT   The value type returned by @c co_return.
     */
    template <typename returnT>
    struct lazy_rule : promise_primitives {

        alignas(ACE_BUS_SIZE) returnT _return_value {}; ///< Storage for the value produced by @c co_return.

        /**
         * @brief Called by the coroutine machinery when @c co_return expr is executed.
         * @details Stores the value and transitions status to @c e_finished.
         * @param return_value  Value produced by @c co_return.
         * @return @c std::suspend_never — no suspension after returning.
         */
        auto return_value(returnT return_value) {
            _return_value = std::forward<std::remove_reference_t<returnT>>(return_value);
            status(e_finished);
            return std::suspend_never{};
        }

        /// @brief Returns @c std::suspend_always — suspends at creation (lazy).
        consteval static auto initial_result() noexcept { return std::suspend_always{}; };
    };


    /**
     * @brief Base specialization for @c void-returning lazy coroutines.
     *
     * @details This specialization handles lazy coroutines that return @c void.
     * Provides @c return_void() instead of @c return_value().
     * Used by @c ace::async<void>. @c initial_suspend() returns
     * @c std::suspend_always, so the coroutine does not run until it is
     * explicitly scheduled or awaited.
     *
     */
    template <>
    struct lazy_rule<void> : promise_primitives {

        /**
         * @brief Called by the coroutine machinery when @c co_return (no value) is executed.
         * @return @c std::suspend_never — no suspension.
         */
        auto return_void() {
            status(e_finished);
            return std::suspend_never{};
        }

        /// @brief Returns @c std::suspend_always — suspends at creation (lazy).
        consteval static auto initial_result() noexcept { return std::suspend_always{}; };
    };


    /**
     * @brief Base that provides @c return_value() and @c yield_value()
     *        to a promise type for non-void eager coroutines.
     *
     * @details This specialization handles eager coroutines that return a value via
     * @c co_return expr.
     * Used by @c ace::promise<T>. @c initial_suspend() returns
     * @c std::suspend_never, so the coroutine body runs as soon as the
     * return object is constructed.
     *
     * @tparam returnT   The value type returned by @c co_return.
     */
    template <typename returnT>
    struct eager_rule : promise_primitives {

        alignas(ACE_BUS_SIZE) returnT _return_value {}; ///< Storage for the value produced by @c co_return.

        /**
         * @brief Called by the coroutine machinery when @c co_return expr is executed.
         * @details Stores the value and transitions status to @c e_finished.
         * @param return_value  Value produced by @c co_return.
         * @return @c std::suspend_never — no suspension after returning.
         */
        auto return_value(returnT return_value) {
            _return_value = std::forward<std::remove_reference_t<returnT>>(return_value);
            status(e_finished);
            return std::suspend_never{};
        }

        /// @brief Returns @c std::suspend_never — no suspension at creation.
        consteval static auto initial_result() noexcept { return std::suspend_never{}; };
    };


    /**
     * @brief CRTP mixin specialization for @c void-returning eager coroutines.
     *
     * @details This specialization handles eager coroutines that return @c void.
     * Used by @c ace::promise<void>. @c initial_suspend() returns
     * @c std::suspend_never, so the coroutine body runs as soon as the
     * return object is constructed.
     *
     */
    template <>
    struct eager_rule<void> : promise_primitives {

        /**
         * @brief Called by the coroutine machinery when @c co_return (no value) is executed.
         * @return @c std::suspend_never — no suspension.
         */
        auto return_void() {
            status(e_finished);
            return std::suspend_never{};
        }

        /// @brief Returns @c std::suspend_never — no suspension at creation.
        consteval static auto initial_result() noexcept { return std::suspend_never{}; };
    };

    /**
     * @brief Concept that validates a coroutine rule object.
     *
     * @details A type satisfies @c is_rule if:
     *  1. Its @c std::monostate instantiation derives from @c promise_primitives.
     *  2. Its static @c initial_result() returns either @c std::suspend_never or
     *     @c std::suspend_always.
     *
     * @tparam rule_t  The coroutine rule type to check.
     */
    template <template <typename> typename rule_t>
    concept is_rule =
        std::derived_from<rule_t<std::monostate>, promise_primitives>
        and
        (
            std::same_as<decltype(rule_t<std::monostate>::initial_result()), std::suspend_never>
            or
            std::same_as<decltype(rule_t<std::monostate>::initial_result()), std::suspend_always>
        );

    /**
     * @brief Concept that validates a rule that allowed to be spawned.
     *
     * @tparam rule_t  The coroutine rule type to check.
     */
    template <template <typename> typename rule_t>
    concept is_spawnable_rule =
        std::same_as<rule_t<std::monostate>, automaton_rule<std::monostate>> or
        std::same_as<rule_t<std::monostate>, lazy_rule<std::monostate>>;

    /**
     * @brief Concept that validates a rule that is a automaton.
     *
     * @tparam rule_t  The coroutine rule type to check.
     */
    template <template <typename> typename rule_t>
    concept is_automaton_rule =
        std::same_as<rule_t<std::monostate>, automaton_rule<std::monostate>>;

}

namespace ace::core::traits {

    /**
     * @brief Rule-provided router for external join, cancel and yield operations.
     * @details Resolves the owning coroutine from a stored frame address. The
     * built-in router is constructed on demand by the control block operations.
     * Waiter-related operations are compiled in only for spawnable rules
     * (@c lazy_rule / @c automaton_rule) via
     * @c if constexpr (is_spawnable_rule<promise_rule_t>).
     * @tparam async_t Owning coroutine type whose frame address is retained.
     * @tparam returnT Return or yield value type.
     * @tparam promise_rule_t Rule controlling waiter and yield support.
     */
    template <typename async_t, typename returnT, template <typename> typename promise_rule_t>
    class promise_router : public promise_router_handle {
        using coroutine_t = typename async_t::coroutine_t;
        using promise_type = typename async_t::promise_type;
        using omni_node = typename async_t::omni_node;
        using runner_pool_t = typename async_t::runner_pool_t;

        /// @brief Address of the coroutine frame this router manages.
        void* _address { nullptr };

    public:

        /// @brief Default constructor — creates an unbound router.
        promise_router() = default;

        /**
         * @brief Bind the router to a coroutine frame.
         * @param coroutine  Coroutine whose frame address will be stored.
         */
        explicit promise_router(const coroutine_t& coroutine)
            : _address(coroutine.address()) {}

        /**
         * @brief Cancel the managed coroutine.
         * @details Forwards the cancellation to the active runner router (if
         * any), releases it, marks the promise status @c e_canceled and fires
         * the registered backup callbacks.
         */
        void cancel() noexcept override {
            if (not _address) [[unlikely]] return;
            auto handle = coroutine_t::from_address(_address);
            if (handle and handle.promise()._runner_router) [[likely]] {
                handle.promise()._runner_router->cancel();
                handle.promise()._runner_router.release();
            }
            if constexpr (not std::is_void_v<returnT> and is_spawnable_rule<promise_rule_t>) {
                if (auto carrier = handle.promise()._carrier) {
                    // Only channel nodes retain their router until owner dequeue.
                    // Other routers may retire concurrently on a foreign runner.
                    if (carrier.promise()._flags.channel_parked) {
                        auto& slot = carrier.promise()._runner_router;
                        if (slot) {
                            slot->cancel();
                            slot.release();
                        }
                    }
                }
            }
            handle.promise().status(e_canceled);
            handle.promise().fire_backups();
        }

        /**
         * @brief Register a waiter that should be resumed when this async finishes.
         * @details For spawnable rules (lazy / automaton), append to the
         * existing queue so earlier joiners remain registered until
         * @c release_waiters(). No-op for eager coroutines.
         * @param undefined_waiter  Waiter node (@c omni_node) to register.
         * @return @c false if unbound, the waiter is null or queue allocation fails.
         * A rejected node remains with the runner for immediate reattachment.
         */
        bool redirect(void* undefined_waiter) noexcept override {
            if constexpr (is_spawnable_rule<promise_rule_t>) {
                if (not _address or not undefined_waiter) [[unlikely]] return false;
                auto handle = coroutine_t::from_address(_address);
                auto waiter = omni_node(undefined_waiter);
                auto& waiters = handle.promise()._waiters;
                if (not waiters) {
                    try {
                        waiters = std::allocate_shared<runner_pool_t>(arena_allocator<runner_pool_t>{});
                    } catch (const std::bad_alloc&) {
                        // The runner calls redirect outside the coroutine exception boundary.
                        return false;
                    }
                }
                waiters->push_node(std::forward<omni_node>(waiter));
            }
            return true;
        }

        /**
         * @brief Copy the stored @c co_return value into caller-provided memory.
         * @param mem_ptr  Pointer to a @c returnT slot that receives the value.
         * @return @c false if the router is unbound, @c true otherwise.
         */
        bool return_value(void* mem_ptr) noexcept override {
            if constexpr (requires(promise_type promise_t) { promise_t._return_value; }) {
                if (not _address) [[unlikely]] return false;
                auto handle = coroutine_t::from_address(_address);
                auto ref = static_cast<returnT*>(mem_ptr);
                *ref = std::forward<returnT>(handle.promise()._return_value);
            }
            return true;
        }

        /**
         * @brief Copy the pending @c co_yield value into caller-provided memory.
         * @details Only for automaton rules and only while the promise status is
         * @c e_executed_with_value; afterwards the status is reset to
         * @c e_executed so the automaton can resume producing.
         * @param mem_ptr  Pointer to a @c returnT slot that receives the value.
         * @return @c false if unbound or no yield value is pending,
         *         @c true otherwise.
         */
        bool yield_value(void* mem_ptr) noexcept override {
            if constexpr (is_automaton_rule<promise_rule_t>) {
                if (not _address) [[unlikely]] return false;
                auto handle = coroutine_t::from_address(_address);
                if (handle.promise().status() not_eq e_executed_with_value) return false;
                auto ref = static_cast<returnT*>(mem_ptr);
                *ref = std::forward<returnT>(handle.promise()._return_value);
                handle.promise().status(e_executed);
            }
            return true;
        }

        /// @brief Whether a @c co_yield value is currently pending (automaton only).
        bool has_yield() noexcept override {
            if constexpr (is_automaton_rule<promise_rule_t>) {
                if (not _address) return false;
                auto handle = coroutine_t::from_address(_address);
                return handle.promise().status() == e_executed_with_value and not handle.done();
            }
            return false;
        }

        /**
         * @brief Register a waiter for the next @c co_yield value (automaton only).
         * @param node_ptr  Waiter node (@c omni_node) to wake on the next yield.
         * @return @c false if unbound or the node is null, @c true otherwise.
         */
        bool set_yield_waiter(void* node_ptr) noexcept override {
            if constexpr (is_automaton_rule<promise_rule_t>) {
                if (not _address or not node_ptr) return false;
                auto handle = coroutine_t::from_address(_address);
                handle.promise()._yield_waiter = omni_node(node_ptr);
            }
            return true;
        }

        /**
         * @brief Return the registered yield waiter to its runner (automaton only).
         * @details Clears registration before returning ownership so cancellation
         * can reclaim the waiting coroutine. Does not consume a yield or cancel
         * the automaton. Repeated calls without a new waiter have no effect.
         * @return @c false for an unbound automaton router, @c true otherwise.
         */
        bool cancel_yield() noexcept override;

        /// @brief Destroy the coroutine frame via the stored address.
        void destroy() noexcept override {
            if (not _address) [[unlikely]] return;
            auto handle = coroutine_t::from_address(_address);
            core::detail::destroy_frame(handle);
        }

        /// @brief Defaulted destructor.
        ~promise_router() override = default;
    };

    /**
     * @brief Full promise base class for ACE coroutines.
     *
     * @details @c promise_traits<derived_t, promise_rule_t, return_t> combines:
     *  - Return-value machinery from the rule base @c promise_rule_t<return_t>.
     *  - @c await_transform() overloads that route @c co_await expressions to
     *    the appropriate future concept (@c is_future_accurate vs
     *    @c is_busy_future_accurate).
     *  - <b>Intrusive memory layout</b>: @c operator new allocates a
     *    @c control_block immediately before the compiler-owned coroutine
     *    frame, enabling external handles without a separate allocation.
     *  - Optional tracing support via @c setup_trace().
     *
     * @tparam derived_t  Derived type of inherited trait user
     *
     * @tparam promise_rule_t Rule type that defines initial and return actions
     *
     * @tparam return_t  The value type returned by @c co_return inside the
     *                   coroutine.  Use @c void for coroutines that do not
     *                   return a value.
     *
     * @par Memory layout
     * @code
     * [ control_block | compiler-owned coroutine frame ]
     *  ▲               ▲
     *  block_ptr       frame_ptr  (returned by operator new)
     * @endcode
     */
    template <typename derived_t, template <typename> typename promise_rule_t, typename return_t>
    requires is_rule<promise_rule_t>
    struct promise_traits : promise_rule_t<return_t> {

        typedef future_handle* future_handler_ptr_t; ///< Pointer type for the currently awaited busy future.

        typedef promise_rule_t<return_t> rule_t;

        using rule_t::status;

        /** @brief Default constructor. */
        promise_traits() = default;

        /**
         * @brief Destructor.  Releases the tracing ID if one was allocated.
         */
        ~promise_traits() {
            if (_has_trace) [[unlikely]]
                tools::async_id_allocator::get_instance().id_free(_trace_id);
        };

        /**
         * @brief Pass-through for @c co_await std::suspend_always{}.
         * @details Clears the busy future pointer and marks status as
         * @c e_executed.
         * @param e  The suspend object.
         * @return The same @c std::suspend_always value.
         */
        std::suspend_always await_transform(const std::suspend_always& e) {
            status(e_executed);
            _busy_future = nullptr;
            static_cast<derived_t*>(this)->begin_op();
            return e;
        }

        /**
         * @brief Pass-through for @c co_await std::suspend_never{}.
         * @param e  The suspend object.
         * @return The same @c std::suspend_never value.
         */
        std::suspend_never await_transform(const std::suspend_never& e) {
            status(e_executed);
            _busy_future = nullptr;
            static_cast<derived_t*>(this)->begin_op();
            return e;
        }

        /**
         * @brief @c await_transform for lvalue-ref futures (@c is_future concept).
         * @details Resets @c _busy_future because a regular future takes over
         * forwarding control via the router mechanism.
         * @tparam futureT  A type satisfying @c ace::core::meta::is_future_accurate.
         * @param future    The future to await.
         * @return          The same lvalue reference.
         */
        template <typename futureT>
        requires meta::is_future_accurate<std::remove_reference_t<futureT>, derived_t>
        futureT& await_transform(futureT& future) {
            status(e_executed);
            _busy_future = nullptr;
            static_cast<derived_t*>(this)->begin_op();
            return future;
        }

        /**
         * @brief @c await_transform for rvalue-ref futures (@c is_future concept).
         * @tparam futureT  A type satisfying @c ace::core::meta::is_future_accurate.
         * @param future    The future to await.
         * @return          An rvalue reference to the future.
         */
        template <typename futureT>
        requires meta::is_future_accurate<std::remove_reference_t<futureT>, derived_t>
        futureT&& await_transform(futureT&& future) {
            status(e_executed);
            _busy_future = nullptr;
            static_cast<derived_t*>(this)->begin_op();
            return future;
        }

        /**
         * @brief @c await_transform for lvalue-ref busy futures (@c is_busy_future).
         * @details Sets @c _busy_future so the runner can call @c await_ready()
         * repeatedly before re-queuing the task (active polling).
         * @tparam futureT  A type satisfying @c ace::core::meta::is_busy_future_accurate.
         * @param future    The busy future to await.
         * @return          The same lvalue reference.
         */
        template <typename futureT>
        requires meta::is_busy_future_accurate<std::remove_reference_t<futureT>, derived_t>
        futureT& await_transform(futureT& future) {
            status(e_executed);
            _busy_future = &future;
            static_cast<derived_t*>(this)->begin_op();
            return future;
        }

        /**
         * @brief @c await_transform for rvalue-ref busy futures (@c is_busy_future).
         * @tparam futureT  A type satisfying @c ace::core::meta::is_busy_future_accurate.
         * @param future    The busy future to await.
         * @return          An rvalue reference to the future.
         */
        template <typename futureT>
        requires meta::is_busy_future_accurate<std::remove_reference_t<futureT>, derived_t>
        futureT&& await_transform(futureT&& future) {
            status(e_executed);
            _busy_future = &future;
            static_cast<derived_t*>(this)->begin_op();
            return std::forward<futureT>(future);
        }

        /**
         * @brief Allocate a coroutine frame immediately after its control block.
         * @details The frame has arena::kAlignment (16-byte) alignment. Objects
         * requiring stricter alignment must live outside the frame and outlive
         * every coroutine access, including cancellation and retained observers.
         * The allocation contains only the control block and compiler frame.
         * @param mem_size Compiler-requested coroutine frame size.
         * @return Frame address immediately after its control block.
         * @throws std::bad_alloc if the size exceeds metadata capacity or the
         *         arena cannot allocate storage.
         */
        void* operator new(size_t mem_size) {
            constexpr auto max_frame_size = std::numeric_limits<uint32_t>::max();
            if (mem_size > max_frame_size - control_block_size)
                throw std::bad_alloc {};
            const auto frame_size = mem_size + control_block_size;
            auto* block = new (arena::get_instance().allocate(frame_size)) control_block();
            block->_frame_size = frame_size;
            return reinterpret_cast<uint8_t*>(block) + control_block_size;
        }

        /**
         * @brief Release the block-and-frame allocation after the final reference.
         * @param mem_ptr Pointer returned by the frame allocator.
         * @param mem_size Compiler-provided frame size (arena reads its own header).
         */
        void operator delete(void* mem_ptr, size_t mem_size) noexcept {
            // NOTE: Delete only after the owning async and all observers release the block.
            if (control_block* block = control_block::get_block_from_address(mem_ptr); control_block::is_untracked(block)) {
                block->~control_block();
                arena::get_instance().deallocate(block, mem_size);
            }
        }

        /**
         * @brief Acquire the trace ID on first use and retain it until destruction.
         * @return The same ID for every call on this frame, including after an async move.
         * @warning Calls on the same frame must be serialized.
         */
        std::size_t setup_trace() {
            if (not _has_trace) {
                _trace_id = tools::async_id_allocator::get_instance().id_alloc();
                _has_trace = true;
            }
            return _trace_id;
        }

        future_handler_ptr_t        _busy_future  { nullptr };  ///< Pointer to the currently active busy future, or @c nullptr.
        std::size_t _trace_id {}; ///< Valid only when tracked. All ID values, including zero, are usable.
        promise_flags _flags; ///< Per-frame policy, backup and scheduling state.
        bool _has_trace {}; ///< Shares padding with the flags, but occupies a distinct memory location.
    };

    /** @brief Declares a @c promise_traits_t typedef for a derived promise type. */
#define DECLARE_PROMISE_TRAITS(derived_t, promise_rule_t, return_type_t) typedef ace::core::traits::promise_traits<derived_t, promise_rule_t, return_type_t> promise_traits_t;

    /** @brief Imports the @c promise_traits environment: busy future pointer, control block and status. */
#define IMPORT_PROMISE_TRAITS_ENV               \
    using promise_traits_t::_busy_future;       \
    using promise_traits_t::_block;             \
    using promise_traits_t::status;

}

#endif // ACE_PROMISE_H
