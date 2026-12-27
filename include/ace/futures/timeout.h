/**
 * @file timeout.h
 * @brief Timer futures: @c ace::futures::timeout and @c ace::futures::expire.
 *
 * @details Both types suspend the calling coroutine for a time interval and
 * resume it via the @c clock service.
 *
 * ### How it works
 *
 * 1. @c co_await timeout(dur) calls @c await_suspend().
 * 2. A @c timeout_router is placed in the promise's router slot.
 * 3. The runner sees the router and calls @c router.redirect(node).
 * 4. A non-positive relative wait returns to the ready queue. For a positive
 *    wait, @c clock::subscribe(node, dur) inserts the node into the wheel.
 * 5. When @c dur elapses the clock's @c ping() releases the task back to its
 *    runner via @c runner::reattach().
 *
 * @c expire is a thin wrapper around @c timeout that accepts an @b absolute
 * @c timepoint_t instead of a relative duration.
 *
 * @par Example
 * @code{.cpp}
 * using namespace std::chrono_literals;
 *
 * ace::task timed() {
 *     co_await ace::futures::timeout(500ms);
 *
 *     auto deadline = std::chrono::ceil<std::chrono::milliseconds>(
 *         std::chrono::steady_clock::now()) + 2s;
 *     co_await ace::futures::expire(deadline);
 *     co_return;
 * }
 * @endcode
 */
#ifndef ACE_FUTURE_TIMEOUT_H
#define ACE_FUTURE_TIMEOUT_H

#include <exception>
#include <utility>

#include <ace/services/clock.h>
#include <ace/core/traits/future.h>
#include <ace/core/async.h>
#include <ace/core/tools/macro.h>

using namespace std::chrono_literals;

namespace ace::futures {

struct expire;

/**
 * @brief Future that suspends the coroutine for a relative duration.
 *
 * @details Positive durations are rounded up to milliseconds at construction
 * time. Registration samples monotonic time directly and immediately inserts
 * the resulting absolute deadline into the wheel. Zero and negative durations
 * still yield to the scheduler without starting the clock. Scheduler load
 * may delay completion. A positive timeout never precedes its armed deadline.
 */
class ACE_AWAIT_NODISCARD timeout : public core::traits::future_traits<timeout> {

    services::duration_t _time {}; ///< Delay or milliseconds since the steady epoch, never both.
    bool _absolute {}; ///< Keep an absolute deadline fixed while the coroutine waits to be scheduled.

    /**
     * @brief Preserve an absolute deadline without converting it into a relative wait.
     * @param expires Absolute monotonic deadline to preserve until routing.
     */
    explicit timeout(const services::timepoint_t expires)
        : _time(expires.time_since_epoch())
        , _absolute(true) {}

    std::exception_ptr _error; ///< Registration failure rethrown inside the awaiting coroutine.

    struct timeout_router;
    friend timeout_router;
    friend expire;

public:

    IMPORT_FUTURE_ENV(timeout)

    /**
     * @brief Retain a relative wait, rounding positive fractions up to a clock tick.
     * @tparam I  Integer representation type of the duration.
     * @tparam T  Period type of the duration.
     * @param t Duration to wait. Positive values are rounded up to
     * @c std::chrono::milliseconds; non-positive values become zero.
     */
    template <typename I, typename T>
    requires std::is_integral_v<I>
    explicit timeout(std::chrono::duration<I, T> t) {
        if (t <= decltype(t)::zero()) [[unlikely]] {
            _time = services::duration_t::zero();
            return;
        }
        // Positive sub-millisecond waits round up to the wheel tick so they
        // cannot become immediate and complete before the requested duration.
        _time = std::chrono::ceil<std::chrono::milliseconds>(t);
    };

    /// @brief Yield once without registering a deadline.
    timeout() = default;

    /**
     * @brief Preserve the suspension until the runner can route this wait.
     * @param coroutine  Handle to the suspending coroutine's promise.
     * @return Always @c true — the coroutine always suspends.
     */
    bool await_suspend(auto coroutine);

    /**
     * @brief Completes the wait or rethrows a clock registration failure.
     * @throws std::bad_alloc if service startup or timer insertion ran out of memory.
     * @throws std::overflow_error if the relative deadline cannot be represented.
     * The exception is delivered inside the awaiting coroutine and can be caught there.
     */
    void await_resume() {
        if (_error)
            std::rethrow_exception(std::exchange(_error, {}));
    }
};

/**
 * @brief Future that suspends the coroutine until an absolute timepoint.
 *
 * @details Preserves the supplied absolute deadline until the future is routed
 * to the clock. Delaying construction, scheduling or @c co_await therefore
 * never shifts the deadline as a relative timeout would.
 *
 * @par Example
 * @code{.cpp}
 * auto deadline = std::chrono::ceil<std::chrono::milliseconds>(
 *     std::chrono::steady_clock::now()) + std::chrono::seconds(5);
 * co_await ace::futures::expire(deadline);
 * @endcode
 */
struct ACE_AWAIT_NODISCARD expire : timeout {
    /**
     * @brief Preserve the deadline even if scheduling delays the start of the wait.
     * @param expires Absolute monotonic deadline preserved until routing.
     */
    explicit expire(services::timepoint_t expires)
        : timeout(expires) {}

    /// @brief Yield once without registering a deadline.
    expire() = default;
};

} // end namespace ace::futures

// NOTE: The short aliases ace::timeout / ace::expire are only exposed when
// ace/ace.h (quick-start header) was included before this file — its ACE_H
// guard switches aliases on.
#ifdef ACE_H
namespace ace {
    /// @brief Wait for a relative delay through the quick-start namespace.
    using timeout = futures::timeout;
    /// @brief Wait for an absolute deadline through the quick-start namespace.
    using expire = futures::expire;
}
#endif


//==============================- DEFINITIONS -==================================


#define ACE_FUTURE_TIMEOUT_SPACE \
ace::futures::timeout::

#define ACE_FUTURE_TIMEOUT_MEMBER(returnT) \
returnT ACE_FUTURE_TIMEOUT_SPACE

/**
 * @brief Router that registers a suspended task in the clock service.
 *
 * @details The runner requeues an immediate yield directly. Otherwise the
 * router subscribes the task to the wheel and detaches it on cancellation.
 */
struct ACE_FUTURE_TIMEOUT_SPACE timeout_router : runner_router {

    /// @brief Default construction is forbidden — a timeout owner is required.
    timeout_router() = delete;

    /**
     * @brief Binds the router to the owning timeout.
     * @param timeout_ Pointer to the owning timeout future.
     */
    explicit timeout_router(timeout* timeout_)
        : _timeout(timeout_) {};

    /**
     * @brief Register a deadline or return an immediate wait to the scheduling queue.
     * @param node Task node to schedule for wake-up.
     * @return Whether the clock took ownership. A declined redirect requeues
     * the task, preserving the suspension of an eager child before its first poll.
     */
    bool redirect(const omni_node node) override {
        if (not _timeout->_absolute and _timeout->_time == services::duration_t::zero())
            return false;
        try {
            auto* inserted = _timeout->_absolute
                ? services::clock::subscribe_at(node, services::timepoint_t{_timeout->_time})
                : services::clock::subscribe(node, _timeout->_time);
            // Immediate reattachment destroys this router inside subscribe().
            // Only a retained timer leaves the router alive for this assignment.
            if (inserted)
                _injected_node = inserted;
            return true;
        } catch (...) {
            _timeout->_error = std::current_exception();
            return false;
        }
    }

    /**
     * @brief Cancels the pending timer and returns the node to its runner.
     * @details Share one copy of the wheel removal and reattachment path
     * across promise types to keep their cancellation handlers small.
     * @warning Reattachment can destroy this router before detach() returns.
     */
    ACE_NOINLINE void cancel() override {
        if (auto* timer = std::exchange(_injected_node, nullptr)) {
            services::clock::detach(timer);
        }
    }

    ~timeout_router() override = default;

    services::timer_node* _injected_node = nullptr; ///< Timer node registered in the clock wheel.
    timeout* const _timeout;                        ///< Owning timeout future.
};


ACE_FUTURE_TIMEOUT_MEMBER(bool)
/**
 * @brief Defer even a zero wait until the runner processes its queue node.
 * @param coroutine Caller coroutine promise accessor.
 * @return Always @c true — the coroutine always suspends.
 */
await_suspend(auto coroutine) {
    // An eager or manually started child may reach this wait before its
    // parent's first readiness check. The router keeps that check from
    // consuming the yield synchronously.
    coroutine.promise()._runner_router = timeout_router{this};
    return true;
}

#undef ACE_FUTURE_TIMEOUT_MEMBER
#undef ACE_FUTURE_TIMEOUT_SPACE
#endif // ACE_FUTURE_TIMEOUT_H
