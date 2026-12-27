/**
 * @file async.h
 * @brief Core coroutine async type (@c ace::core::async<returnT, Rule>)
 *        and the public @c ace::async<T> / @c ace::promise<T> aliases.
 *
 * @details This file defines the central type of the ACE framework.
 * @c async<returnT, promise_rule_t> is a C++20 coroutine type that:
 *
 *  - Inherits from @c busy_future_traits<async> so that it can be directly
 *    @c co_await-ed from another coroutine (nested coroutines).
 *  - Owns its @c std::coroutine_handle and destroys it on destruction.
 *  - Carries a @c runner_router_slot_t that futures use to redirect the
 *    async into their own waiting structures (router pattern).
 *  - Can expose a @c control_block_handle via @c observe() for external
 *    join / cancel operations.
 *
 * ### Public aliases
 *
 * @code{.cpp}
 * // Lazy coroutine — suspends at creation (initial_suspend = suspend_always)
 * template<typename T = void> using ace::async = ace::core::async<T, ace::core::lazy_rule>;
 *
 * // Eager coroutine — runs immediately (initial_suspend = suspend_never)
 * template<typename T = void> using ace::promise = ace::core::async<T, ace::core::eager_rule>;
 * @endcode
 *
 * @see ace::async, ace::promise, ace::core::traits::promise_traits,
 *      ace::core::control_block
 */
#ifndef ACE_ASYNC_H
#define ACE_ASYNC_H

#include <coroutine>
#include <memory>
#include <optional>
#include <cstdint>
#include <utility>
#include <stdexcept>
#include <cstring>
#include <expected>
#include <cstdio>
#include <exception>
#include <variant>

#include <nukes/dynamic/regular_queue.h>
#include <nukes/details/prefetch.h>

#include "ace/core/traits/future.h"
#include "ace/core/traits/promise.h"
#include "ace/core/tools/macro.h"
#include "ace/core/control.h"
#include "ace/core/traits/routing.h"
#include "ace/core/config.h"
#include "nukes/dynamic/mpsc_queue.h"
#include "tools/omniptr.h"


namespace ace::core {

    struct runner;

    namespace detail {
        /**
         * @brief Consume the failure on the direct await path.
         * @param slot Exception captured by the child promise.
         * @throws The captured exception or std::logic_error on a second attempt.
         */
        [[noreturn]] ACE_COLD ACE_NOINLINE inline void rethrow_failure(std::exception_ptr& slot) {
            if (auto failure = std::exchange(slot, {}))
                std::rethrow_exception(failure);
            throw std::logic_error("async failure already consumed");
        }

        /**
         * @brief Share the empty-await diagnostic across coroutine types.
         * @throws std::invalid_argument Always, including for a moved-from task.
         */
        [[noreturn]] ACE_COLD ACE_NOINLINE inline void throw_empty_async() {
            throw std::invalid_argument("cannot await an empty async");
        }

        /// @brief Active while forced teardown prevents suspended code from releasing guards.
        inline thread_local const control_block* teardown_frame = nullptr;

        /**
         * @brief Test whether an object belongs to the suspended frame being destroyed.
         * @param object Address of a coroutine-local object.
         * @return False for unrelated coroutines run synchronously by a destructor.
         */
        inline bool destroying_local(const void* object) noexcept {
            const auto* block = teardown_frame;
            if (not block) return false;
            const auto offset = reinterpret_cast<std::uintptr_t>(object)
                              - reinterpret_cast<std::uintptr_t>(block);
            return offset < block->_frame_size;
        }

        /**
         * @brief Destroy a frame, distinguishing forced teardown from ordinary scope exit.
         * @param frame Suspended or completed frame whose final reference was released.
         * @details Nested frame destruction must preserve the enclosing teardown state.
         */
        inline void destroy_frame(std::coroutine_handle<> frame) noexcept {
            if (frame.done()) {
                frame.destroy();
                return;
            }
            const auto* previous = std::exchange(teardown_frame,
                control_block::get_block_from_address(frame.address()));
            frame.destroy();
            teardown_frame = previous;
        }
    }

    /**
     * @brief Owns one coroutine frame and exposes nested awaiting and external observation.
     *
     * @details @c async<returnT, promise_rule_t> represents a single
     * coroutine instance.  It is move-only (copy is deleted) and owns the
     * underlying @c std::coroutine_handle.
     *
     * The type itself satisfies the @c busy_future_traits concept so that one
     * async can be directly @c co_await-ed inside another, enabling nested
     * coroutines.
     *
     * @tparam returnT        Value type returned by @c co_return.
     *                        Defaults to @c void.
     * @tparam promise_rule_t Return and initial suspension policy type.
     *
     * @see ace::async, ace::promise
     */
    template<typename returnT =void, template <typename> typename promise_rule_t = lazy_rule>
    requires is_rule<promise_rule_t>
    struct ACE_AWAIT_NODISCARD async : traits::busy_future_traits<async<returnT, promise_rule_t>> {

        IMPORT_BUSY_FUTURE_ENV(async)

        struct promise_type;

        /// @brief Selects initial suspension, return storage and observer operations.
        typedef promise_rule_t<returnT> rule_t;

        /// @brief Type of the underlying coroutine handle.
        typedef std::coroutine_handle<promise_type>                            coroutine_t;
        /// @brief Queue type used as the runner's task pool.
        typedef nukes::dynamic::reg_queue<async<>>                             runner_pool_t;
        /// @brief Queue type used for cross-thread task insertion from other runners.
        typedef nukes::dynamic::mpsc_queue<async<>>                            insert_pool_t;
        /**
         * @brief Transfer a node from either the local or cross-thread task queue.
         * @details Name the node types directly so the queues need no storage
         * policy until the task payload and its allocator are both complete.
         */
        using omni_node = tools::omniptr<nukes::detail::nodes::dyn_reg_node<async<>>,
            nukes::detail::nodes::dyn_node<async<>>>;
        /// @brief Carries runner affinity before and after the task is bound to a queue.
        typedef tools::omniptr<runner, runner_pool_t>                          omni_runner;
        /// @brief Abstract router interface for this async type.
        typedef traits::runner_router_handle<omni_node>                        runner_router;
        /// @brief Single-pointer slot for an arena-allocated router.
        typedef traits::router_slot<runner_router>                             runner_router_slot_t;

        coroutine_t _coroutine; ///< Underlying coroutine handle.  Null after move.

        /// @brief Inherit the active runner pool at creation, or defer binding outside a runner.
        static runner_pool_t* get_current_pool() noexcept;

        /// @brief Default constructor — creates an empty @c async with a null coroutine handle.
        async() = default;

        /**
         * @brief Move constructor.  Transfers ownership of the coroutine handle.
         * @param ctx  Source async.  Its @c _coroutine is set to null.
         */
        async(async && ctx) noexcept {
            _coroutine = std::forward<coroutine_t>(ctx._coroutine);
            ctx._coroutine = nullptr;
        };

        /**
         * @brief Release the previous coroutine and take ownership of the source.
         * @details Cancels an incomplete frame, wakes waiters and releases the owner reference exactly as destruction does.
         * Observers can keep the previous frame alive until their final release.
         * Self-move is a no-op.
         * @param ctx Source async; emptied unless it is @c *this.
         * @return Reference to @c *this.
         */
        async &operator=(async && ctx)  noexcept {
            if (this == &ctx) return *this;
            {
                // Reuse the destructor lifecycle without ending this object's lifetime.
                async previous(std::move(*this));
            }
            _coroutine = std::forward<coroutine_t>(ctx._coroutine);
            ctx._coroutine = nullptr;
            return *this;
        };

        async(const async &) = delete;             ///< Contexts are move-only.
        async &operator=(const async &) = delete;  ///< Contexts are move-only.

        /**
         * @brief Construct from a raw coroutine handle.
         * @details Used internally by @c promise_type::get_return_object().
         * @param handler  Coroutine handle to take ownership of.
         */
        explicit async(coroutine_t &&handler) : _coroutine{handler} {
            _coroutine.promise().setup_control_block(_coroutine);
        };

        /**
         * @brief Determine whether this owner still has an unfinished coroutine.
         * @details Returns @c true iff all of the following hold:
         *  - The handle is non-null.
         *  - The coroutine has not finished (@c !done()).
         * @return @c true if resumable.
         */
        [[nodiscard]] bool is_exist() const noexcept {
            return _coroutine and not _coroutine.done();
        }

        /// @brief Equivalent to @c is_exist().
        explicit operator bool() const { return is_exist(); }

        /**
         * @brief Forward scheduling state without retaining any parent pointers.
         * @param flags Parent scheduling policy. Only roaming propagates.
         * @param router Parent slot receiving the unique router owner.
         * @details Completion belongs to this coroutine alone. The parent may
         * catch a failure in await_resume() and successfully continue.
         */
        void propagate(promise_flags& flags, runner_router_slot_t& router) noexcept {
            flags.roaming = _coroutine.promise()._flags.roaming;
            router.forward_from(_coroutine.promise()._runner_router);
        }

        /**
         * @brief Resume a nested awaitable and forward its active router.
         * @param parent Only the caller performing this poll may receive the router.
         * @return True if the caller may resume and extract the result.
         */
        bool poll(traits::poll_context& parent) override;

        /**
         * @brief Cancel incomplete work before releasing the owning reference.
         * @details Observers see cancellation immediately. Suspended locals live
         * until the last reference, including any outstanding I/O, is released.
         * Report only failures that never reached a direct awaiting caller.
         */
        ACE_INLINE ~async() override {
            // After a move the compiler can discard the entire empty cleanup.
            if (_coroutine) release_owner();
        }

    private:
        /**
         * @brief Retire a non-empty task and release its owning reference.
         * @details Keep cancellation and final frame destruction shared by all
         * callers. The last release may invalidate the promise immediately.
         */
        ACE_NOINLINE void release_owner() noexcept {
            auto& promise = _coroutine.promise();
            const auto state = promise.status();
            // A cancellation request has already marked the frame. Its
            // waiters, active router and owner reference still need retiring.
            if (state != e_finished and state != e_canceled) [[unlikely]]
                retire_unfinished(state);
            if constexpr (is_spawnable_rule<promise_rule_t>) {
                if (promise._waiters) [[unlikely]]
                    release_waiters();
            }
            if (promise._runner_router) [[unlikely]] {
                promise._runner_router->cancel();
                promise._runner_router.release();
            }
            if (control_block::untrack(promise._block))
                detail::destroy_frame(_coroutine);
        }

        /**
         * @brief Separate cancellation and unconsumed diagnostics from normal completion.
         * @param state Lifecycle immediately before the owner gives up its frame.
         */
        ACE_NOINLINE void retire_unfinished(promise_lifecycle state) noexcept {
            auto& promise = _coroutine.promise();
            if (state != e_failed) promise.status(e_canceled);
            else if (promise._exception) std::fputs("Unhandled exception.\n", stderr);
        }

    public:
        /**
         * @brief Release the currently-held future and clear the busy-future pointer.
         * @details Called by the runner before resuming an async that was
         * previously forwarded by a router.
         */
        void release_future() {
            _coroutine.promise()._runner_router.release();
            _coroutine.promise()._pending_poll = nullptr;
        }

        /**
         * @brief Release the currently-held future router.
         * @details Called by the runner at reattach operation
         */
        void release_router() {
            _coroutine.promise()._runner_router.release();
        }

        /**
         * @brief Check whether the async is ready to be resumed by the runner.
         * @details Returns @c true if no busy future is pending, or if the
         * pending busy future has become ready (@c await_ready() returns @c true),
         * and no router is currently installed in the @c _runner_router slot.
         * @return @c true if the runner may resume this async.
         */
        bool is_resumable();

        /**
         * @brief Create a @c control_block_handle that allows external
         *        join / cancel operations on this coroutine.
         * @details Ensures that the control block is bound to the promise.
         * Safe to call multiple times. Subsequent calls
         * return handles that share the same underlying block.
         * @return A new @c control_block_handle holding a reference to the frame.
         * @throws std::invalid_argument if the async has no coroutine frame.
         */
        control_block_handle observe() {
            if (not _coroutine) throw std::invalid_argument("cannot observe an empty async");
            // NOTE: Setting up promise block by coroutine
            _coroutine.promise().setup_control_block(_coroutine);
            return control_block_handle{ _coroutine };
        }

        /**
         * @brief Wake all coroutines that are waiting for this async to finish.
         * @details Drains the @c _waiters queue and re-attaches each async to
         * its own runner pool.  Called automatically from the destructor.
         */
        void release_waiters();

        /**
         * @brief Get or allocate the debug trace ID for this async.
         * @details The trace ID is unique for the lifetime of the async and
         * can be used to correlate log entries across asynchronous boundaries.
         * Repeated calls return the same ID even after moving the async.
         * @warning Serialize calls on the same coroutine.
         * @return The allocated trace ID on success, or an error string if the
         *         coroutine handle is null.
         */
        std::expected<std::size_t, std::string_view> track() {
            if (_coroutine)
                return _coroutine.promise().setup_trace();
            return std::unexpected("async is already dead.");
        }

        /**
         * @brief Prefetch the coroutine frame's cache lines for temporal locality.
         * @details Reads the frame size from the control block prefix and issues
         * @c nukes::detail::prefetch hints for each cache line of the frame,
         * preparing it for an imminent resume.
         */
        void prefetch() const {
            const control_block* frame = control_block::get_block_from_address(_coroutine.address());
            const std::size_t frame_size = frame->_frame_size;
            const auto* frame_bytes = reinterpret_cast<const uint8_t*>(frame);
            for (std::size_t offset = 0; offset < frame_size; offset += ACE_CACHE_LINE_SIZE) {
                const void* cacheline_ptr = frame_bytes + offset;
                nukes::detail::prefetch<nukes::detail::e_temporal>(cacheline_ptr);
            }
        }

        /// @brief Control router selected by the coroutine rule.
        using promise_router = typename rule_t::template promise_router<async, returnT, promise_rule_t>;

        /// @brief Only the built-in router can be reconstructed from a frame address alone.
        static constexpr bool builtin_router = std::same_as<
            promise_router, traits::promise_router<async, returnT, promise_rule_t>>;

        /// @brief Empty storage for the built-in router, distinct from the void carrier.
        struct empty_router_storage {};

        /// @brief Custom routers may be stateful and require a handle at construction.
        using self_router_storage = std::conditional_t<builtin_router,
            empty_router_storage, std::optional<promise_router>>;

        /**
         * @brief Per-frame state required for routing and direct-await failure delivery.
         */
        struct mandatory_locals {
            runner_router_slot_t   _runner_router {};        ///< Arena-backed router owner.  Set by the awaited future; read by the runner.
            omni_runner            _runner {nullptr};     ///< Pointer to the owning runner's MPSC task queue.  Set by @c runner::attach().
            [[no_unique_address]] self_router_storage _self_router; ///< Per-frame state for custom routers only.
            std::exception_ptr _exception {}; ///< Failure awaiting consumption by a direct caller.
        };

        /**
         * @brief Mandatory promise type fields plus the @c _waiters queue for lazy coroutines.
         * @details @c _waiters holds the asyncs waiting for this coroutine to
         * finish; @c release_waiters() drains it on destruction.
         */
        struct lazy_locals : mandatory_locals {
            std::shared_ptr<runner_pool_t> _waiters;
            // Valued tasks borrow the carrier only for the lifetime of its suspension.
            // Keep the handle type dependent so async<void> can finish its definition.
            [[no_unique_address]] std::conditional_t<std::is_void_v<returnT>,
                std::monostate, typename std::conditional_t<std::is_void_v<returnT>,
                    async, async<void>>::coroutine_t> _carrier {};
        };

        /**
         * @brief Mandatory promise type fields plus @c _waiters and the @c _yield_waiter node for automaton coroutines.
         * @details @c _yield_waiter is the node woken when the next @c co_yield
         * value is produced.
         */
        struct automaton_locals : lazy_locals { omni_node _yield_waiter; };

        /**
         * @brief Supply all optional frame fields to custom coroutine rules.
         */
        struct full_locals : automaton_locals { };

        /**
         * @brief Rule-dependent field set selected for the promise type.
         * @details @c lazy_rule → @c lazy_locals (adds @c _waiters),
         * @c eager_rule → @c mandatory_locals, @c automaton_rule →
         * @c automaton_locals (adds @c _yield_waiter), anything else →
         * @c full_locals.
         */
        typedef
            std::conditional_t<std::same_as<rule_t, lazy_rule<returnT>>,
                lazy_locals,
            std::conditional_t<std::same_as<rule_t, eager_rule<returnT>>,
                mandatory_locals,
            std::conditional_t<std::same_as<rule_t, automaton_rule<returnT>>,
                automaton_locals,
                full_locals
        >>> promise_locals;

        /**
         * @brief C++20 promise type for @c async<returnT, promise_rule_t>.
         *
         * @details Inherits return-value machinery and @c await_transform
         * overloads, trace ID and packed @c _flags from @c promise_traits.
         * A single @c promise_locals base holds the following fields:
         *
         *  | Field | Type | Purpose |
         *  |---|---|---|
         *  | @c _runner_router | @c runner_router_slot_t | Owning pointer to the active router. |
         *  | @c _runner | @c omni_runner | Pointer to the owning runner / runner pool. |
         *  | @c _self_router | @c self_router_storage | Custom router, empty for built-in rules. |
         *  | @c _exception | @c std::exception_ptr | Original failure, consumed by direct await. |
         *  | @c _waiters | @c shared_ptr<runner_pool_t> | Queue of asyncs waiting for this one to finish (lazy / automaton). |
         *  | @c _yield_waiter | @c omni_node | Waiter to wake on the next @c co_yield value (automaton). |
         */
        struct promise_type : traits::promise_traits<promise_type, promise_rule_t, returnT>, promise_locals {
            DECLARE_PROMISE_TRAITS(promise_type, promise_rule_t, returnT)
            IMPORT_PROMISE_TRAITS_ENV
            using promise_traits_t::_flags;

            /// @brief Start the frame with the selected rule and no outstanding waiter or failure.
            promise_type() = default;

            /// @brief Release per-frame state only after the final owning or observing reference is gone.
            ~promise_type() = default;

            /**
             * @brief C++20 protocol — initial suspension point.
             * @return @c std::suspend_always for @c ace::async (lazy), or
             *         @c std::suspend_never for @c ace::promise (eager).
             */
            [[nodiscard]] auto initial_suspend() noexcept {
                // NOTE: Fetching runner ptr
                promise_locals::_runner = get_current_pool();
                return rule_t::initial_result();
            }

            /**
             * @brief C++20 protocol — final suspension point.
             * @return @c std::suspend_always — coroutine frame is kept alive
             *         until explicitly destroyed.
             */
            static auto final_suspend() noexcept {
                return std::suspend_always{};
            }

            /**
             * @brief Capture the failure after unwinding the coroutine body.
             * @details The runtime performs final suspension. A direct await
             * rethrows inside the caller, outside the scheduler's noexcept poll.
             */
            void unhandled_exception() noexcept {
                promise_locals::_exception = std::current_exception();
                status(e_failed);
            }

            /**
             * @brief C++20 protocol — construct the return object.
             * @return A @c async that wraps the coroutine handle for this
             *         promise.
             */
            auto get_return_object() noexcept { return async{coroutine_t::from_promise(*this)}; }

            /**
             * @brief Bind the frame prefix when constructing its owning async.
             *
             * @details Bind a custom router once, then publish the operations for
             * this promise type. Repeated observations retain the same state.
             *
             * @tparam promise_t  Promise type of the coroutine handle.
             * @param self  Handle to the owning coroutine.
             */
            template <typename promise_t>
            void setup_control_block(const std::coroutine_handle<promise_t>& self) {
                if (_block) return;
                _block = control_block::get_block_from_address(self.address());
                if constexpr (not builtin_router)
                    promise_locals::_self_router = promise_router(self);
                _block->_operations = &operations;
            }

        private:
            /**
             * @brief Resolve a control operation against the frame that owns the prefix.
             * @param block Live control block bound by this promise specialization.
             * @return A temporary built-in router or a reference to the frame's custom router.
             * @warning The destroy operation invalidates the block and the custom router.
             */
            static decltype(auto) router_for(control_block* block) noexcept {
                auto self = coroutine_t::from_address(block->frame_address());
                if constexpr (builtin_router)
                    return promise_router(self);
                else
                    return static_cast<traits::promise_router_handle&>(*self.promise()._self_router);
            }

            /// @brief Immutable operations shared by all instances of this promise type.
            inline static constexpr control_block::router_ops operations {
                .destroy = [](control_block* block) noexcept { router_for(block).destroy(); },
                .cancel = [](control_block* block) noexcept { router_for(block).cancel(); },
                .return_value = [](control_block* block, void* out) noexcept { return router_for(block).return_value(out); },
                .yield_value = [](control_block* block, void* out) noexcept { return router_for(block).yield_value(out); },
                .has_yield = [](control_block* block) noexcept { return router_for(block).has_yield(); },
                .set_yield_waiter = [](control_block* block, void* node) noexcept { return router_for(block).set_yield_waiter(node); },
                .cancel_yield = [](control_block* block) noexcept { return router_for(block).cancel_yield(); },
                .redirect = [](control_block* block, void* node) noexcept { return router_for(block).redirect(node); },
            };

        };

        // -----------------------------------------------------------------------
        // Awaitable interface (busy_future_traits — used when nested co_await)
        // -----------------------------------------------------------------------

        /**
         * @brief C++20 awaitable protocol — check if coroutine is already done.
         * @details Returns @c true (no suspension) when the coroutine is done,
         * cancelled, or has a pending @c co_yield value (which is consumed
         * here). Otherwise resumes on the active runner, including after
         * migration of the outer node, and re-checks completion.
         * @return @c true if the outer coroutine should not suspend.
         * @throws std::invalid_argument if the async has no coroutine frame.
         */
        bool await_ready() override { return drive(); }

    private:
        /**
         * @brief Advance a ready coroutine from either entry to the await protocol.
         * @return True when the result can be consumed without another suspension.
         * @throws std::invalid_argument if the coroutine has no frame.
         */
        ACE_INLINE bool drive() {
            if (not _coroutine) detail::throw_empty_async();
            if (_coroutine.done()) return true;
            if (_coroutine.promise().status() == e_canceled) return true;
            // NOTE: Necessary to create execution gap to read yield value from calling side
            if (_coroutine.promise().status() == e_executed_with_value) {
                _coroutine.promise().status(e_executed);
                return true;
            }
            if (is_resumable()) {
                release_future();
                // Only the outer node is routed. Refresh its nested task before
                // user code can query the runner or spawn work on it.
                if (auto* active = get_current_pool()) _coroutine.promise()._runner = active;
                _coroutine.resume();
                return _coroutine.done();
            }
            return false;
        }

    public:
        /**
         * @brief C++20 awaitable protocol — suspend the outer coroutine.
         * @details Copies the runner pool pointer from the outer promise (in
         * case it was null), borrows its scheduling state and
         * forwards the active router without changing the parent lifecycle.
         * @tparam promiseT  Promise type of the outer coroutine.
         * @param outer      Handle to the outer (calling) coroutine.
         * @return Always @c true — the outer coroutine suspends and is resumed
         *         later through the router installed by the runner.
         */
        template<typename promiseT>
        bool await_suspend(std::coroutine_handle<promiseT> outer) {
            // NOTE: Secure if _runner is null
            _coroutine.promise()._runner = outer.promise()._runner;
            propagate(outer.promise()._flags, outer.promise()._runner_router);
            return true;
        }

        /**
         * @brief Consume the result of a direct await.
         * @return The stored result, or nothing for a void coroutine.
         * @throws The original exception if the coroutine failed.
         * @throws std::logic_error if a failure has already been consumed.
         * @warning Only one caller may consume the result. Observer joins use
         * the terminal status independently and never take this exception.
         */
        returnT await_resume() {
            auto& promise = _coroutine.promise();
            if (promise.status() == e_failed) [[unlikely]]
                detail::rethrow_failure(promise._exception);
            if constexpr (requires { promise._return_value; })
                return std::forward<returnT>(promise._return_value);
        }

        // -----------------------------------------------------------------------
        // Runner interface
        // -----------------------------------------------------------------------

        /**
         * @brief Resume the coroutine from the runner.
         *
         * @details Checks whether the coroutine is in a resumable state, clears
         * the current future binding, and calls @c _coroutine.resume().
         * The lifecycle status after the resume is written to @c *_res if the
         * pointer is non-null.
         *
         * @param _res  Optional output pointer that receives the
         *              @c promise_lifecycle value after the resume.
         * @return The return value of the coroutine (only meaningful for
         *         non-@c void types after @c e_finished).
         */
        returnT awake(promise_lifecycle *const _res = nullptr) noexcept {
            // NOTE: Checking if promise is ready
            const bool is_ready {
                is_exist()
                and _coroutine.promise().status() not_eq e_failed
                and _coroutine.promise().status() not_eq e_finished
                and _coroutine.promise().status() not_eq e_canceled
                and is_resumable()
            };
            // NOTE: Releasing future and resume async
            if (is_ready) {
                release_future();
                _coroutine.resume();
            }
            // NOTE: For user provided touch result ptr
            if (_res != nullptr) [[likely]]
                *_res = _coroutine.promise().status();
            if constexpr (not std::same_as<void, returnT>)
                return this->_coroutine.promise()._return_value;
            else return;
        }

    };

    /// @brief Non-owning scheduling state passed only for one readiness check.
    struct traits::poll_context {
        promise_flags& flags; ///< Scheduling policy of the current caller.
        async<>::runner_router_slot_t& router; ///< Slot accepting the next active router.
    };

    template<typename returnT, template<typename> typename rule>
    requires is_rule<rule>
    ACE_INLINE bool async<returnT, rule>::is_resumable() {
        if (not _coroutine) return false;
        auto& promise = _coroutine.promise();
        // An eager operation may still own its initial router. Route it before retrying.
        if (promise._runner_router) return false;
        if (not promise._pending_poll) return true;
        traits::poll_context context {promise._flags, promise._runner_router};
        return promise._pending_poll->poll(context);
    }

    template<typename returnT, template<typename> typename rule>
    requires is_rule<rule>
    bool async<returnT, rule>::poll(traits::poll_context& parent) {
        const bool ready = drive();
        // A reattached operation may install a new router even without resuming.
        propagate(parent.flags, parent.router);
        return ready;
    }

}

namespace ace {

    /// @brief Public lifecycle state of an ACE coroutine.
    using core::promise_lifecycle;

    /**
     * @brief Generic coroutine type — lazy by default (suspends at creation).
     * @tparam returnT          Value type returned by @c co_return.
     * @tparam promise_rule_t   Initial suspension / yield policy rule.
     */
    // NOTE: Type alias for any type of coroutines (default: lazy)
    template<typename returnT =void, template <typename> typename promise_rule_t = core::lazy_rule>
    requires core::is_rule<promise_rule_t>
    using async = core::async<returnT, promise_rule_t>;

    /**
     * @brief Eager coroutine type — starts executing immediately on creation.
     * @tparam returnT  Value type returned by @c co_return.
     */
    // NOTE: Type alias for eager coroutines
    template<typename returnT =void>
    using promise = core::async<returnT, core::eager_rule>;

    /**
     * @brief Lazy coroutine with @c co_yield support.
     * @tparam returnT  Value type produced by @c co_yield / @c co_return.
     */
    // NOTE: Type alias for lazy generators
    template<typename returnT =void>
    using automaton = core::async<returnT, core::automaton_rule>;

    /**
     * @brief Runner task type — lazy @c void coroutine for @c schedule() / @c spawn().
     */
    // NOTE: Type alias for runner task coroutines
    using task = core::async<>;

    /**
     * @brief Wrap a typed coroutine into a @c task so it can be scheduled.
     * @tparam async_return_t  Return type of the wrapped coroutine.
     * @tparam async_rule_t    Rule of the wrapped coroutine.
     * @param some_context     Typed coroutine to co_await and wrap.
     * @return A @c task that awaits the wrapped coroutine to completion.
     */
    // NOTE: Wrapper to spawn and manage coroutines in runner pool
    template <typename async_return_t, template <typename> typename async_rule_t>
    task task_wrap(core::async<async_return_t, async_rule_t> some_context) {
        co_await some_context;
        co_return;
    }

    /// @brief Task pool queue type used by the runner (see @c core::async::runner_pool_t).
    // NOTE: Type of a pool for runner [Relates 'async' and 'runner']
    typedef task::runner_pool_t runner_pool_t;

    /// @brief Queue type for cross-thread task insertion (see @c core::async::insert_pool_t).
    // NOTE: Type of a pool for task insertion [Relates 'async' and 'runner']
    typedef task::insert_pool_t insert_pool_t;

    /// @brief Common transfer entity for an async task node (see @c core::async::omni_node).
    // NOTE: Common transfer entity for the async task
    typedef task::omni_node omni_node;

    /// @brief Unified runner access pointer (see @c core::async::omni_runner).
    // NOTE: Unified runner access ptr
    typedef task::omni_runner omni_runner;

    /// @brief Router interface used between runner and futures (see @c core::async::runner_router).
    // NOTE: Type of a router handler for runner and future objects [Relates 'future' and 'runner']
    typedef task::runner_router runner_router;

    /// @brief Suspend the coroutine until a later scheduler resume.
    // NOTE: Type alias for std standard type
    typedef std::suspend_always suspend;
}

// A direct async.h include must see the same task node lifetime rules as a runner.
#include "ace/core/task_nodes.h"

#endif // ACE_ASYNC_H
