/**
 * @file spawn.h
 * @brief Awaitable command that spawns a parallel task in the current runner.
 *
 * @details @c ace::futures::spawn is used via @c co_await ace::spawn(task).
 * It differs from @c ace::schedule() in two ways:
 *
 *  1. <b>Same runner</b> — the new task is attached to the *same* runner as the
 *     calling coroutine (no cross-runner transfer).
 *  2. <b>No roaming</b> — both the spawner and the spawned task have @c _flags.roaming
 *     set to @c false, preventing the balancer from migrating either.
 *
 * The @c await_suspend() returns @c false so the calling coroutine continues
 * executing immediately after the spawn — there is no suspension.
 *
 * @par Example
 * @code{.cpp}
 * auto handle = co_await ace::spawn(child());
 * // parent continues here; child runs concurrently on the same runner
 * co_await handle.join();
 * @endcode
 *
 * @see ace::futures::async_handle, ace::schedule
 */
#ifndef ACE_FUTURE_SPAWN_H
#define ACE_FUTURE_SPAWN_H

#include <ace/core/traits/future.h>
#include <ace/core/runner.h>
#include <ace/core/async_handle.h>

namespace ace::futures {

    /**
     * @brief Awaitable that attaches a new task to the current runner.
     *
     * @details Constructed by @c ace::spawn() and consumed by @c co_await.
     * Non-copyable, non-default-constructible.
     */
    template <typename resume_t = void, template <typename> typename rule_t = core::lazy_rule>
        requires ace::core::is_spawnable_rule<rule_t>
    class ACE_AWAIT_NODISCARD spawn final : public core::traits::future_traits<spawn<resume_t, rule_t>> {

        typedef async<resume_t, rule_t> async_t;

        async_t                     _task {}; ///< The task to be spawned.
        core::control_block_handle  _handle;  ///< Control block handle obtained before attaching.

    public:

        IMPORT_FUTURE_ENV(spawn)

        /// @brief Default construction is forbidden — a task is required.
        spawn() = delete;
        /// @brief Copying a spawn command is forbidden.
        spawn(const spawn&) = delete;
        /// @brief Copy assignment is forbidden.
        spawn& operator=(const spawn&) = delete;

        /**
         * @brief Construct and immediately call @c observe() on the task.
         * @details @c observe() must be called *before* attaching the task to
         * the runner because the runner may execute and finish the task before
         * @c await_resume() is called.
         * @param new_task  The task to spawn.
         */
        [[nodiscard]] explicit spawn(async_t&& new_task)
            : _task(std::move(new_task))
            , _handle(_task.observe()) {}

        /**
         * @brief C++20 awaitable protocol — attach the task without suspending.
         * @details Disables roaming on both tasks, attaches the child task to
         * the current runner, and returns @c false so the calling coroutine
         * is not suspended.
         * @param coroutine  Handle to the calling coroutine's promise.
         * @return Always @c false — the caller is never suspended.
         */
        bool await_suspend(auto coroutine) {
            auto* runner_ptr = coroutine.promise()._runner.template as<core::runner>();
            _task._coroutine.promise()._flags.roaming = coroutine.promise()._flags.roaming = false;
            runner_ptr->attach(std::forward<async_t>(_task));
            return false;
        }

        /**
         * @brief C++20 awaitable protocol — return the task handle.
         * @return An @c async_handle wrapping the spawned task's control block.
         */
        core::async_handle<resume_t, rule_t> await_resume() const { return core::async_handle<resume_t, rule_t>{_handle}; }

    };

}

// NOTE: The short alias ace::spawn is only exposed when ace/ace.h (quick-start
// header) was included before this file — its ACE_H guard switches aliases on.
#ifdef ACE_H
namespace ace {
    /**
     * @brief Start a child on the current runner through the quick-start namespace.
     * @tparam resume_t         Task result type (@c void for fire-and-forget).
     * @tparam promise_rule_t   Coroutine rule tag (must be spawnable).
     */
    template <typename resume_t = void, template <typename> typename promise_rule_t = core::lazy_rule>
        requires ace::core::is_spawnable_rule<promise_rule_t>
    using spawn = futures::spawn<resume_t, promise_rule_t>;
}
#endif

#endif // ACE_FUTURE_SPAWN_H
