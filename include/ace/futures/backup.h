/**
 * @file backup.h
 * @brief Coroutine-local cancellation guards with optional task cleanup.
 *
 * @details Keep the result of @c co_await in a local variable. Its destructor
 * invokes the payload only when its coroutine has status @c e_canceled.
 * Successful scope exit and exception unwinding leave the payload inactive.
 * @c detach() disables the guard explicitly.
 *
 * @code{.cpp}
 * ace::task transaction() {
 *     auto guard = co_await ace::backup([] { rollback(); });
 *     co_await commit();
 *     guard.detach();
 * }
 * @endcode
 *
 * Synchronous callbacks execute during frame destruction in reverse
 * construction order. A task or task-returning callback is scheduled separately;
 * several asynchronous cleanups have no completion ordering guarantee. Such
 * callbacks must own their resources or borrow objects that outlive the cleanup
 * task, because the canceled frame can be released before cleanup runs.
 */
#ifndef ACE_FUTURE_BACKUP_H
#define ACE_FUTURE_BACKUP_H

#include <concepts>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <ace/core/traits/future.h>
#include <ace/core/dispatcher.h>

namespace ace::futures {

    template <typename PayloadT>
    class backup;

    namespace detail {

        /**
         * @brief Prefer lifecycle-aware cleanup while accepting plain callbacks and tasks.
         * @tparam PayloadT Stored callable or @c ace::task.
         * @param payload Owned payload that can be consumed once.
         * @return Nothing for a synchronous callback or its cleanup task.
         */
        template <typename PayloadT>
        decltype(auto) invoke_backup(PayloadT& payload) {
            if constexpr (std::same_as<PayloadT, ace::task>)
                return std::move(payload);
            else if constexpr (std::invocable<PayloadT&, core::promise_lifecycle>)
                return std::invoke(payload, core::e_canceled);
            else
                return std::invoke(payload);
        }

        /**
         * @brief Keep a coroutine callback's closure alive until its task finishes.
         * @tparam PayloadT Callable returning @c ace::task.
         * @param payload Closure owned by this wrapper's coroutine frame.
         * @return Reserved lazy cleanup task.
         */
        template <typename PayloadT>
        ace::task invoke_backup_task(PayloadT payload) {
            co_await invoke_backup(payload);
        }

        /**
         * @brief Validate that a borrowed guard lives inside its owning frame.
         * @param block Owner's live control block, borrowed without reference counting.
         * @param guard_address Address of the object receiving the binding.
         * @return The same borrowed control block.
         * @throws std::invalid_argument if the guard was constructed outside the frame.
         */
        inline const core::control_block* bind_backup(
                const core::control_block* block, std::uintptr_t guard_address) {
            if (not block)
                throw std::invalid_argument("backup requires an enclosing coroutine");
            const auto offset = guard_address - reinterpret_cast<std::uintptr_t>(block);
            if (offset >= block->_frame_size)
                throw std::invalid_argument("backup guard must be a coroutine-local object");
            return block;
        }

        /**
         * @brief Report a synchronous cleanup failure without interrupting other guards.
         * @details Called inside a catch handler. No exception escapes a destructor.
         */
        inline void report_backup_exception() noexcept {
            try {
                throw;
            } catch (const std::exception& error) {
                std::fprintf(stderr, "backup callback failed: %s\n", error.what());
            } catch (...) {
                std::fputs("backup callback failed with an unknown exception\n", stderr);
            }
        }

        /**
         * @brief Own a callable inside its coroutine without owning that coroutine.
         * @tparam PayloadT Decayed callback or task type.
         * @tparam async_v Whether invocation produces a cleanup task.
         */
        template <typename PayloadT, bool async_v = std::same_as<
                std::remove_cvref_t<decltype(invoke_backup(std::declval<PayloadT&>()))>, ace::task>>
        class [[nodiscard("keep the backup guard in a local variable")]] backup_guard;

        /**
         * @brief Local cancellation guard for a synchronous callback.
         * @tparam PayloadT Callable accepting no arguments or the lifecycle status.
         * @warning Access and destruction must be serialized with the owning coroutine.
         */
        template <typename PayloadT>
        class backup_guard<PayloadT, false> {
            friend class ace::futures::backup<PayloadT>;

            const core::control_block* _block; ///< Borrowed until this local is destroyed.
            [[no_unique_address]] PayloadT _payload; ///< Inline callable, including move-only captures.

            /** @brief Bind the inline callback to its enclosing coroutine frame. */
            backup_guard(const core::control_block* block, PayloadT&& payload)
                : _block(bind_backup(block, reinterpret_cast<std::uintptr_t>(this))),
                  _payload(std::move(payload)) {
                static_assert(std::same_as<decltype(invoke_backup(_payload)), void>,
                    "backup callbacks must return void or ace::task");
            }

        public:
            /// @brief A borrowed guard cannot be copied outside its owning scope.
            backup_guard(const backup_guard&) = delete;
            /// @brief A borrowed guard cannot be moved outside its owning scope.
            backup_guard(backup_guard&&) = delete;
            /// @brief Assignment cannot replace a live borrowed binding.
            backup_guard& operator=(const backup_guard&) = delete;
            /// @brief Assignment cannot transfer a borrowed binding.
            backup_guard& operator=(backup_guard&&) = delete;

            /**
             * @brief Invoke the callback if its frame is being destroyed after cancellation.
             * @details Callback exceptions are reported to stderr and suppressed, allowing
             * other local guards to finish. No extra storage or observer is allocated.
             */
            ~backup_guard() noexcept {
                if (not _block) return;
                if (_block->_status != core::e_canceled) return;
                try {
                    invoke_backup(_payload);
                } catch (...) {
                    report_backup_exception();
                }
            }

            /// @brief Disable the callback. Repeated calls are harmless.
            void detach() noexcept { _block = nullptr; }
        };

        /**
         * @brief Local cancellation guard owning a reserved asynchronous cleanup task.
         * @tparam PayloadT Task or task-returning callback.
         * @warning Referenced resources must outlive the scheduled cleanup. Access and
         * destruction must be serialized with the owning coroutine. Scheduling failure
         * terminates the process because a destructor cannot report lost cleanup.
         */
        template <typename PayloadT>
        class backup_guard<PayloadT, true> {
            friend class ace::futures::backup<PayloadT>;

            const core::control_block* _block; ///< Borrowed without an observer reference.
            ace::task _task; ///< Reserved execution frame that owns any callback closure.

            /** @brief Reserve cleanup execution while construction can still throw. */
            static ace::task prepare(PayloadT&& payload) {
                if constexpr (std::same_as<PayloadT, ace::task>) {
                    if (not payload.is_exist())
                        throw std::invalid_argument("backup requires a nonempty cleanup task");
                    return std::move(payload);
                } else {
                    return invoke_backup_task(std::move(payload));
                }
            }

            /** @brief Bind a reserved cleanup task to its enclosing coroutine frame. */
            backup_guard(const core::control_block* block, PayloadT&& payload)
                : _block(bind_backup(block, reinterpret_cast<std::uintptr_t>(this))),
                  _task(prepare(std::move(payload))) {}

        public:
            /// @brief A borrowed guard cannot be copied outside its owning scope.
            backup_guard(const backup_guard&) = delete;
            /// @brief A borrowed guard cannot be moved outside its owning scope.
            backup_guard(backup_guard&&) = delete;
            /// @brief Assignment cannot replace a live borrowed binding.
            backup_guard& operator=(const backup_guard&) = delete;
            /// @brief Assignment cannot transfer a borrowed binding.
            backup_guard& operator=(backup_guard&&) = delete;

            /**
             * @brief Schedule the reserved task if its owner was canceled.
             * @details Uses automatic scheduling to avoid retaining a runner address
             * across reload or delayed frame destruction on another thread. Scheduling
             * allocates no new coroutine frame; task-node publication can still throw.
             */
            ~backup_guard() noexcept {
                if (not _block) return;
                if (_block->_status != core::e_canceled) return;
                try {
                    ace::schedule(std::move(_task));
                } catch (...) {
                    std::fputs("failed to schedule backup cleanup\n", stderr);
                    std::terminate();
                }
            }

            /// @brief Disable execution and release the reserved task immediately.
            void detach() noexcept {
                _block = nullptr;
                _task = {};
            }
        };

    } // namespace detail

    /**
     * @brief Bind a cancellation guard to the coroutine awaiting this command.
     * @tparam PayloadT Decayed callable or @c ace::task type, deduced at construction.
     * @details Awaiting never suspends. Keep the returned immovable guard in a local
     * variable until cleanup is no longer needed, then call @c detach() or leave its
     * scope. A callback can accept no arguments or a @c core::promise_lifecycle,
     * and returns either @c void or @c ace::task. The status overload takes priority.
     * @warning This is cancellation cleanup. Exceptions escaping the coroutine body
     * are handled by ordinary @c try / @c catch around the corresponding @c co_await.
     */
    template <typename PayloadT>
    class ACE_AWAIT_NODISCARD backup : public core::traits::future_traits<backup<PayloadT>> {
        PayloadT _payload; ///< Owned until moved into the returned local guard.
        const core::control_block* _block {}; ///< Borrowed during the non-suspending await.

    public:
        IMPORT_FUTURE_ENV(backup)

        /**
         * @brief Own a callback or lazy cleanup task until its local guard is bound.
         * @tparam ValueT Payload constructor argument type.
         * @param payload Callback or task forwarded into inline storage.
         * @throws Any exception from construction of the stored payload.
         */
        template <typename ValueT>
        requires std::constructible_from<PayloadT, ValueT>
        explicit backup(ValueT&& payload) : _payload(std::forward<ValueT>(payload)) {}

        /// @brief Await commands own their payload uniquely.
        backup(const backup&) = delete;
        /// @brief Await commands are consumed directly through co_await.
        backup(backup&&) = delete;
        /// @brief Await command assignment is forbidden.
        backup& operator=(const backup&) = delete;
        /// @brief Await command move assignment is forbidden.
        backup& operator=(backup&&) = delete;

        /**
         * @brief Borrow the awaiting coroutine's lifecycle without retaining its frame.
         * @param coroutine Enclosing ACE coroutine whose locals own the returned guard.
         * @return Always @c false, so execution continues immediately.
         */
        bool await_suspend(auto coroutine) noexcept {
            _block = coroutine.promise()._block;
            return false;
        }

        /**
         * @brief Construct an immovable local guard using guaranteed copy elision.
         * @return Guard whose lifetime is bounded by the enclosing coroutine scope.
         * @throws std::bad_alloc when an asynchronous callback's execution frame
         * cannot be reserved. Payload moves may also throw.
         * @throws std::invalid_argument for a nonlocal guard or empty task payload.
         */
        [[nodiscard("keep the backup guard in a local variable")]]
        detail::backup_guard<PayloadT> await_resume() {
            return detail::backup_guard<PayloadT>(_block, std::move(_payload));
        }
    };

    /// @brief Store a decayed payload type without type-erased callback allocation.
    template <typename PayloadT>
    backup(PayloadT&&) -> backup<std::decay_t<PayloadT>>;

} // namespace ace::futures

#ifdef ACE_H
namespace ace {
    /// @brief Short name exposed when the quick-start header is included first.
    using futures::backup;
}
#endif

#endif // ACE_FUTURE_BACKUP_H
