/**
 * @file cutex.h
 * @brief Cooperative Userspace MuTEX (@c ace::cutex) and its RAII proxy.
 *
 * @details The @b cutex is a cooperative, non-blocking mutual exclusion
 * primitive designed for use inside ACE coroutines.
 *
 * ### Fast path (uncontended)
 * @c await_ready() acquires a free lock with one compare-exchange.
 * No router is allocated on this path.
 *
 * ### Slow path (contended)
 * @c await_suspend() prepares a router. At dispatch, the router retries
 * acquisition and publishes a waiter through the roaming MPSC queue. The
 * temporary router is retired on the registering runner before publication.
 * A wait abandoned before dispatch has no counted reservation to undo.
 * Unlock only retries during the gap between reservation and queue linkage.
 *
 * ### Usage
 * @code{.cpp}
 * ace::cutex mtx;
 *
 * ace::task task() {
 *     ace::guard guard(mtx);
 *     co_await guard.isolate();  // May migrate to the releasing runner.
 *     // critical section
 *     co_await guard.release();  // Return to the original runner.
 * }
 * @endcode
 *
 * @see ace::guard, ace::futures::capture_future, ace::futures::cutex::proxy
 */
#ifndef ACE_FUTURE_CUTEX_H
#define ACE_FUTURE_CUTEX_H

#include <thread>
#include <nukes/dynamic/roaming_mpsc_queue.h>

#include <ace/core/traits/future.h>
#include <ace/core/runner.h>
#include <ace/core/async.h>

#include <ace/futures/reattach.h>
#include <ace/futures/roaming.h>

#include "ace/console.h"


namespace ace::futures {

    /**
     * @brief Core cutex state — user counter and the waiter queue.
     */
    struct cutex_control {

        // NOTE: <int> instead of <uint64_t> because unsigned type may ruin process on overflow after subtract
        std::atomic<long>                           _users            {0};            ///< Number of active users (0 = unlocked).
        nukes::dynamic::roaming_mpsc_queue<task>    _waiters          { };            ///< Tasks waiting to acquire the mutex.

        std::atomic_flag _gate = ATOMIC_FLAG_INIT; ///< Publication gate for standalone low-level controls.

        /// @brief Enter the short publication section, never held over reattachment.
        void lock_waiters() noexcept {
            while (_gate.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
        }

        /// @brief Publish the queue state to the next participant.
        void unlock_waiters() noexcept { _gate.clear(std::memory_order_release); }

        /**
         * @brief Attempt to acquire the mutex without suspending.
         * @details Atomically increments @c _users.  If the pre-increment value
         * was 0, the lock is acquired.
         * @return @c true if the lock was acquired.
         */
        bool try_lock() noexcept;

        /**
         * @brief Attempt to wake one waiter from @c _waiters.
         * @details Pops one context from the waiters queue and calls
         * @c runner::reattach(). When roaming is allowed and a runner is active, the target
         * is re-pointed to the current thread before waking (rescheduling);
         * otherwise a thread-safe cross-runner reattach is used.
         * @return @c true if a waiter was successfully notified.
         */
        bool notify() { return notify_impl(false); }

        /// @brief Explicitly retry notification until a waiter arrives or no users remain.
        task pending_notify() noexcept;

    private:
        friend class cutex;

        /**
         * @brief Transfer lock ownership to a queued task without allocating a new node.
         * @param managed True for a guard-owned control whose queue serializes consumers.
         * @return True when a waiter was published to a runner.
         */
        bool notify_impl(bool managed);
    };


    /**
     * @brief Internal implementation of the cutex locking future.
     * @c capture_future is the awaitable returned by @c cutex::capture().
     * It is separated from @c cutex itself to enforce RAII discipline through
     * the @c proxy wrapper.
     *
     * @b resumeType - @c void
     *
     * @see ace::futures::cutex
     */
    class ACE_AWAIT_NODISCARD capture_future : public core::traits::future_traits<capture_future> {

        friend class cutex;
        struct cutex_router;
        friend cutex_router;

        cutex_control* _control { nullptr }; ///< Underlying cutex state.

    public:

        omni_runner _runner {};      ///< Runner captured at suspension time.
        bool _roaming { false };     ///< Whether the waiter may migrate while waiting.
        bool _roaming_state {};      ///< Original roaming value of the caller, restored on resume.

        /// @brief Retain acquisition and migration state until the guard releases ownership.
        struct return_state {
            core::runner* runner {}; ///< Original runner for a contended isolate().
            bool roaming {};         ///< Caller policy before suspension.
            bool released {true};    ///< No acquisition in progress on the associated guard.
            bool registered {};      ///< The guard has acquired or entered the waiter queue.
        };

    private:
        bool _managed {}; ///< Guard-owned reservations use the queue's own consumer lock.
        volatile return_state* _return {}; ///< Guard storage valid through acquisition.
        core::promise_flags* _caller_flags {}; ///< Borrowed until resume. Restore only the roaming bit.

        /// @brief Only a guard can provide a private control with balanced releases.
        capture_future(cutex_control& control, bool roaming, volatile return_state& state) noexcept
            : capture_future(&control, roaming, &state) { _managed = true; }

    public:
        IMPORT_FUTURE_ENV(capture_future)

        /// @brief Default construction is forbidden — a control block is required.
        capture_future() = delete;

        /**
         * @brief Binds the future to a cutex control block.
         * @param control_  Cutex state to lock.
         * @param roaming   Whether migration is allowed while waiting.
         * @param state Optional guard storage that must outlive suspension.
         */
        explicit capture_future(cutex_control* control_, const bool roaming = false,
                                volatile return_state* state = nullptr) noexcept
            : _control(control_)
            , _roaming(roaming), _return(state) {}

        /// @brief C++20 awaitable protocol — attempt fast-path acquire.
        bool await_ready() override {
            long expected = 0;
            if (not _control->_users.compare_exchange_strong(expected, 1,
                    std::memory_order_acquire, std::memory_order_relaxed)) return false;
            if (_return) _return->registered = true;
            return true;
        }

        /**
         * @brief C++20 awaitable protocol — suspend and enqueue for wakeup.
         * @details Installs a @c cutex_router so the runner forwards the
         * calling context into @c _waiters.
         * @param coroutine  Handle to the suspending coroutine's promise.
         * @return False if the lock became available before or during router construction.
         * @throws std::bad_alloc if registration failed. The guard remains unlocked.
         */
        bool await_suspend(auto coroutine);

        /// @brief Restore the caller's migration policy once ownership transfers.
        void await_resume() {
            if (_caller_flags) _caller_flags->roaming = _roaming_state;
        }

        /// @brief Leave acquisition ownership with the guard that requested it.
        ~capture_future() override = default;

    };

    /**
     * @brief Cooperative Userspace MuTEX — public API wrapper.
     *
     * @details Use a separate @c ace::guard for each coroutine. The cutex
     * must outlive all guards and waiters.
     */
    class cutex {

        /**
         * @brief Unlocks the cutex and wakes the next waiter.
         */
        void release() noexcept;

        cutex_control _control { }; ///< Core mutex state.

    public:

        /// @brief Default constructor — unlocked mutex.
        cutex() = default;

        class proxy;

        cutex(const cutex&) = delete; ///< Mutexes are not copyable.
        cutex(cutex&&) = delete;      ///< Mutexes are not movable.

        /// @brief Release mutex storage after all guards and waiters have gone.
        ~cutex() = default;
    };

    /**
     * @brief Guard for one coroutine, supporting both capture() and isolate().
     *
     * @details Ordinary and volatile guards reject a second acquisition until
     * @c release(). Destruction unlocks a captured mutex. After @c isolate(),
     * always await @c release() because a destructor cannot migrate the caller.
     * @warning Sharing a proxy between coroutines is undefined behaviour.
     */
    class cutex::proxy {

        cutex& _cutex;                    ///< Managed mutex.
        capture_future::return_state _return {}; ///< Shared with the pending capture; proxy must outlive it.
        bool _is_isolated { false };         ///< Explicit release required.

    public:

        /// @brief Default construction is forbidden — a cutex is required.
        proxy() = delete;
        /// @brief Copying a proxy is forbidden.
        proxy(const proxy&) = delete;
        /// @brief Moving a proxy is forbidden.
        proxy(proxy&&) = delete;

        /**
         * @brief Construct a proxy bound to the given cutex.
         * @param cx  The cutex to manage.  Must outlive this proxy.
         */
        explicit proxy(cutex& cx) : _cutex(cx) { }

        /**
         * @brief Acquire the cutex.
         * @return Awaitable that keeps the caller on its current runner.
         * @throws std::logic_error on duplicate acquisition.
         */
        ACE_AWAIT_NODISCARD auto capture(this auto& self) -> capture_future {
            if (not self._return.released)
                throw std::logic_error {"duplicated 'capture()/isolate()' operation before 'release()'"};
            self._return.released = false;
            self._is_isolated = false;
            return capture_future{self._cutex._control, false, self._return};
        }

        /**
         * @brief Allow migration to the releasing runner under contention.
         * @return Awaitable that records the original runner on suspension.
         * @throws std::logic_error on duplicate acquisition.
         * @warning Await release before leaving scope. Avoid thread-local data while locked.
         */
        ACE_AWAIT_NODISCARD auto isolate(this auto& self) -> capture_future {
            if (not self._return.released)
                throw std::logic_error {"duplicated 'capture()/isolate()' operation before 'release()'"};
            self._return.released = false;
            self._is_isolated = true;
            self._return.runner = nullptr;
            return capture_future{self._cutex._control, true, self._return};
        }

        /**
         * @brief Unlock and return to the original runner after a contended isolate().
         * @return Eager completion, also safe to await on an unlocked guard.
         */
        ACE_AWAIT_NODISCARD promise<> release(this auto& self) noexcept {
            if (self._return.released) co_return;
            self._return.released = true;
            if (not self._return.registered) co_return;
            self._return.registered = false;
            self._cutex.release();
            const bool isolated = self._is_isolated;
            self._is_isolated = false;
            if (isolated and self._return.runner != nullptr) {
                const bool caller_roaming = self._return.roaming;
                co_await ace::reattach{self._return.runner};
                co_await roaming(caller_roaming);
            }
        }

        /**
         * @brief Unlock without migrating the task.
         * @details Forced teardown releases a guard stored directly in the suspended
         * coroutine frame without a diagnostic. Guards stored outside the frame
         * must be explicitly released after isolate() before destruction.
         * @throws std::logic_error after unlocking on normal scope exit without @c release() after @c isolate().
         * @warning A second exception during stack unwinding terminates the process.
         */
        ~proxy() noexcept(false) {
            if (_return.registered) {
                _cutex.release();
                if (_is_isolated and not core::detail::destroying_local(this))
                    throw std::logic_error {"'isolate()' requires an explicit 'release()'"};
            }
        }
    };

} // end namespace ace::futures

// NOTE: The short aliases ace::cutex / ace::guard / ace::cutex_control /
// ace::capture_future are only exposed when ace/ace.h (quick-start header) was
// included before this file — its ACE_H guard switches aliases on. The guard
// also makes ace::reattach visible (from futures/reattach.h), which is
// referenced by cutex::proxy::release().
#ifdef ACE_H
namespace ace {
    /// @brief Short alias for the cutex type.
    using cutex = futures::cutex;
    /// @brief RAII guard for a cutex — an alias for @c cutex::proxy.
    using guard = cutex::proxy;
    /// @brief Core cutex state (user counter and the waiter queue).
    using cutex_control = futures::cutex_control;
    /// @brief Awaitable returned by @c cutex::proxy::capture() and @c cutex::proxy::isolate().
    using capture_future = futures::capture_future;
}
#endif

//==============================- DEFINITIONS -==================================

#define ACE_FUTURE_CAPTURE_FUTURE_SPACE \
ace::futures::capture_future::

#define ACE_FUTURE_CAPTURE_FUTURE_MEMBER(returnT) \
returnT ACE_FUTURE_CAPTURE_FUTURE_SPACE

#define ACE_FUTURE_CUTEX_CORE_SPACE \
ace::futures::cutex_control::

#define ACE_FUTURE_CUTEX_CONTROL_MEMBER(returnT) \
returnT ACE_FUTURE_CUTEX_CORE_SPACE


/**
 * @brief Router that enqueues waiting tasks into the cutex waiter queue.
 *
 * @details On @c redirect() the suspended task is pushed into the cutex's
 * waiter storage; cancellation is a no-op (waiters are woken by
 * @c cutex_control::notify() on release).
 */
struct ACE_FUTURE_CAPTURE_FUTURE_SPACE cutex_router : runner_router {

    /// @brief Default construction is forbidden — a capture future is required.
    cutex_router() = delete;

    /**
     * @brief Binds the router to the owning capture future.
     * @param cutex_ Pointer to the capture future.
     */
    explicit cutex_router(capture_future* cutex_)
        : _cutex(cutex_) {};

    /**
     * @brief Enqueues the waiting task into the cutex's waiter queue.
     * @param node Task node of the suspended waiter.
     */
    bool redirect(omni_node node) override {
        auto* control = _cutex->_control;
        auto* state = _cutex->_return;
        const bool managed = _cutex->_managed;
        // The router has no cancellation work once the queue owns the node.
        // Destroy it locally before the reservation. Do not touch this afterwards.
        node->_data.release_router();
        if (not managed) control->lock_waiters();
        if (state) state->registered = true;
        if (control->try_lock()) {
            if (not managed) control->unlock_waiters();
            // The runner immediately reattaches this node without parking it.
            return false;
        }
        // The dispatcher may become idle while an external guard owns the lock.
        auto* source = node->_data._coroutine.promise()._runner.as<core::runner>();
        source->register_external_operation();
        // No allocation, suspension or throwing work is allowed after reservation.
        // A managed waiter can resume as soon as the producer links its node.
        control->_waiters.push_node(node);
        if (not managed) control->unlock_waiters();
        return true;
    }

    /**
     * @brief Cancellation is a no-op — waiters are released via @c cutex_control::notify().
     */
    void cancel() override {  }

    ~cutex_router() override = default;

    capture_future* _cutex; ///< Owning capture future.
};

inline ACE_FUTURE_CUTEX_CONTROL_MEMBER(bool)
/**
 * @brief Fast-path lock acquire.
 * @return @c true when the lock was acquired (pre-increment value was 0).
 */
try_lock() noexcept { return _users.fetch_add(1, std::memory_order_acq_rel) == 0; }

inline ACE_FUTURE_CUTEX_CONTROL_MEMBER(bool)
/**
 * @brief Wakes one waiter, migrating it if allowed.
 * @param managed Whether the releasing guard owns the private control.
 * @return @c true when a waiter was notified, @c false when the queue was empty.
 */
notify_impl(const bool managed) {
    // Standalone users may call notify without a matching reservation.
    // The managed queue already serializes its roaming consumer internally.
    if (not managed) lock_waiters();
    auto* waiter_node = _waiters.pop_node();
    if (not managed) unlock_waiters();
    if (not waiter_node) return false;

    // Publication transfers ownership, so retain the original address before migration.
    auto* source = waiter_node->_data._coroutine.promise()._runner.as<core::runner>();
    // NOTE: Reattaching fast if pool is the same
    if (core::runner::get() == waiter_node->_data._coroutine.promise()._runner)
        core::runner::reattach_front(waiter_node);

    // NOTE: Rescheduling waiter if rescheduling allowed
    else if (static_cast<bool>(core::runner::get()) and waiter_node->_data._coroutine.promise()._flags.roaming) {
        waiter_node->_data._coroutine.promise()._runner = core::runner::get();
        core::runner::reattach_front(waiter_node);
    }
    // NOTE: Threadsafe reattach at worst case
    else
        core::runner::reattach(waiter_node);

    source->release_external_operation();
    return true;
}

inline ACE_FUTURE_CUTEX_CONTROL_MEMBER(ace::task)
/**
 * @brief Deadlock recovery — retries notification while users remain.
 */
pending_notify() noexcept {
    do {
        if (notify()) co_return;
        // NOTE: If notify still has no success, suspend and retry
        co_await suspend();
    } while (_users.load(std::memory_order_acquire) > 0);
}

ACE_FUTURE_CAPTURE_FUTURE_MEMBER(bool)
/**
 * @brief Installs the cutex router and stores the caller's context.
 * @param coroutine Caller coroutine promise accessor.
 * @return True only if another owner still holds the lock.
 * @throws std::bad_alloc before registering the waiter if router allocation fails.
 */
await_suspend(auto coroutine) {
    // A previous owner may have left since await_ready. Avoid allocating in
    // that case, even if the arena has reached its limit.
    if (_control->_users.load(std::memory_order_relaxed) == 0 and await_ready()) return false;
    // The guard remains unregistered until acquisition or queue publication.
    auto& slot = coroutine.promise()._runner_router;
    try {
        slot = cutex_router{this};
    } catch (...) {
        if (_return) _return->released = true;
        throw;
    }
    if (_control->_users.load(std::memory_order_relaxed) == 0 and await_ready()) {
        slot.release();
        return false;
    }
    _runner = coroutine.promise()._runner;
    _roaming_state = coroutine.promise()._flags.roaming;
    _caller_flags = &coroutine.promise()._flags;
    if (_return != nullptr and _roaming) {
        // A nested lazy task may suspend before async::await_suspend binds its runner.
        auto active = core::runner::get();
        _return->runner = active ? active : _runner;
        _return->roaming = _roaming_state;
    }
    coroutine.promise()._flags.roaming = _roaming;
    return true;
}

#undef ACE_FUTURE_CAPTURE_FUTURE_MEMBER
#undef ACE_FUTURE_CAPTURE_FUTURE_SPACE

#define ACE_FUTURE_CUTEX_SPACE \
ace::futures::cutex::

#define ACE_FUTURE_CUTEX_MEMBER(returnT) \
returnT ACE_FUTURE_CUTEX_SPACE


inline ACE_FUTURE_CUTEX_MEMBER(void)
/**
 * @brief Unlocks the cutex and wakes the next waiter.
 */
release() noexcept {
    if (_control._users.fetch_sub(1, std::memory_order_acq_rel) == 1) return;
    // Each counted waiter has already secured its node. Only an in-flight
    // MPSC producer can delay the link. Retain the handoff until it is visible.
    while (not _control.notify_impl(true)) std::this_thread::yield();
}

#undef ACE_FUTURE_CUTEX_MEMBER
#undef ACE_FUTURE_CUTEX_SPACE
#endif //ACE_FUTURE_CUTEX_H
