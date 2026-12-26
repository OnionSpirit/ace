/**
 * @file service.h
 * @brief CRTP base for background polling services.
 *
 * @details A @b service is a lightweight background polling routine that runs as
 * a coroutine inside the dispatcher.  It calls its @c ping() method on every
 * iteration and suspends when it has no work to do.
 *
 * ### Lifecycle
 *
 * 1. The first call to @c touch(runner_pool) spawns the service coroutine into
 *    the dispatcher on the given runner (or dispatcher will select runner).
 * 2. After 16 successful pulls or when ordinary work runs out, the runner
 *    polls a service. If @c ping() returns @c false, the loop retires unless a concurrent
 *    shared touch requested another poll.
 * 3. The next call to @c touch() re-spawns the service if it was detached.
 *
 * ### Spawn modes (@c service_spawn_mode)
 *
 * | Mode | Behaviour |
 * |---|---|
 * | @c e_thread_local | Each OS thread gets its own independent service instance. |
 * | @c e_thread_shared | A single shared service is used across all threads. |
 *
 * ### Example: clock service
 *
 * @c ace::services::clock derives from @c service_traits<clock, e_thread_local> and
 * implements @c bool ping() which calls @c hierarchical_time_wheel::advance().
 *
 * @tparam derived_t      The concrete service type (CRTP).
 * @tparam spawn_mode_v   Spawn mode — thread-local or thread-shared.
 *
 * @see ace::services::clock, ace::core::service_spawn_mode
 */
#ifndef ACE_CORE_SERVICE_H
#define ACE_CORE_SERVICE_H

#include "ace/core/tools/testing_toolkit.h"
#include "ace/core/dispatcher.h"
#include "ace/core/signal.h"
#include "ace/core/async.h"
#include "ace/futures/polling.h"

namespace ace::core {

    /**
     * @brief Determines how many service instances are created.
     */
    enum class service_spawn_mode {
        e_thread_shared, ///< Single service for all threads
        e_thread_local,  ///< Local service instance for each thread
    };

    /**
     * @brief Concept: type has a synchronous @c ping() -> @c bool.
     * @tparam service_t Type to check.
     */
    template <typename service_t>
    concept is_service_routine = requires(service_t v) {
        { v.ping() } -> std::same_as<bool>;
    };

    /**
     * @brief Concept: type has an asynchronous @c ping() -> @c promise<bool>.
     * @tparam service_t Type to check.
     */
    template <typename service_t>
    concept is_service_promise = requires(service_t v) {
        { v.ping() } -> std::same_as<promise<bool>>;
    };

    /**
     * @brief Concept: type satisfies either the routine or the promise ping contract.
     * @tparam service_t Type to check.
     */
    template <typename service_t>
    concept is_service_compatible = is_service_promise<service_t> or is_service_routine<service_t>;

}

namespace ace::core::traits {

    /**
     * @brief Debug-only service-start injection, isolated per service specialization and thread.
     * @tparam derived_t Concrete service type.
     * @tparam spawn_mode_v Service ownership mode.
     */
    template <typename derived_t, service_spawn_mode spawn_mode_v>
    struct service_traits_testing
        : tools::testing_mixin<service_traits_testing<derived_t, spawn_mode_v>> {
        /**
         * @brief Installs a current-thread callback before service scheduling.
         * @param hook Test callback, or nullptr to restore normal scheduling.
         * @warning Test-only. Exceptions simulate allocation failure before publication.
         */
        static void set_respawn_for_testing(void (*hook)()) noexcept {
            _respawn_hook = hook;
        }

    protected:
        inline static thread_local void (*_respawn_hook)() = nullptr; ///< Service-start fault injection.
    };

    /**
     * @brief CRTP base class for background polling services.
     *
     * @details Manages the service lifecycle: construction of the derived
     * instance, respawning when the service marked itself detached, and the
     * polling coroutine (@c service()) that calls @c ping() and reacts to
     * dispatcher signals.
     *
     * @tparam derived_t      Concrete service type (CRTP).
     * @tparam spawn_mode_v   Spawn mode — thread-local or thread-shared.
     */
    template <typename derived_t, service_spawn_mode spawn_mode_v>
    class service_traits : public service_traits_testing<derived_t, spawn_mode_v>::debug_tools {

        /**
         * @brief Compile-time check of the derived type contract.
         */
        static void crtp_asserter() {
            static_assert(is_service_compatible<derived_t>,
                "Derived type doesn't have 'ping()' function, "
                "or it's return type is not 'ace::promise<bool>'");
            static_assert(std::derived_from<derived_t, service_traits>,
                "Derived type is not actually derived from 'service_traits<DerivedT>'");
        };

        friend derived_t;
        static constexpr bool shared = spawn_mode_v == service_spawn_mode::e_thread_shared;
        /// @brief Coordinate publication and remember touches racing the final poll.
        enum class phase { detached, starting, queued, polling };
        inline static thread_local phase _local_phase = phase::detached; ///< Owner-thread lifecycle without atomic traffic.
        inline static std::atomic<phase> _phase {phase::detached}; ///< Serialize shared starts and publish coalesced work.

        service_traits() { crtp_asserter(); }

        /**
         * @brief Publish one polling task or propagate the scheduling error.
         * @details Keep startup separate from repeated touches of an already active service.
         * @param rnr Target runner, or nullptr for dispatcher selection.
         */
        ACE_COLD ACE_NOINLINE void respawn(runner* rnr) {
            if constexpr (is_debug) {
                if (this->_respawn_hook) this->_respawn_hook();
            }
            schedule(service(dispatcher::get_sig_pipe(), std::this_thread::get_id()), rnr);
        }

        /**
         * @brief Coalesce concurrent starts and remember a touch during the last ping.
         * @param rnr Runner used only by the caller that wins the start.
         * @throws Propagates scheduling failure after allowing other callers to retry.
         */
        void touch_shared(runner* rnr) {
            auto current = _phase.load(std::memory_order_acquire);
            for (;;) {
                if (current == phase::queued) {
                    // Publish work even on coalesced touches. A load alone
                    // cannot synchronize the request with the next poll.
                    if (_phase.compare_exchange_weak(current, phase::queued,
                                                     std::memory_order_acq_rel)) return;
                    continue;
                }
                if (current == phase::starting) {
                    _phase.wait(current, std::memory_order_acquire);
                    current = _phase.load(std::memory_order_acquire);
                } else if (current == phase::polling) {
                    if (_phase.compare_exchange_weak(current, phase::queued,
                                                     std::memory_order_acq_rel)) return;
                } else if (_phase.compare_exchange_weak(current, phase::starting,
                                                        std::memory_order_acq_rel)) {
                    try {
                        respawn(rnr);
                    } catch (...) {
                        _phase.store(phase::detached, std::memory_order_release);
                        _phase.notify_all();
                        throw;
                    }
                    _phase.store(phase::queued, std::memory_order_release);
                    _phase.notify_all();
                    return;
                }
            }
        }

        /**
         * @brief Poll until idle or shutdown, preserving touches that race the last ping.
         * @details Polls @c ping() (synchronously or asynchronously depending on
         * the derived type), handles dispatcher signals from the signal pipe, and
         * suspends after each iteration until the next resume.
         * @param sig_pipe Dispatcher signal pipe to react to.
         * @param owner Thread that registered the local service. Shared services can migrate.
         */
        static task service(sig_pipe_t& sig_pipe, std::thread::id owner) {
            if constexpr (not shared) {
                // A pre-run caller can exit before run(). Never dereference a
                // service instance belonging to a different or expired thread.
                if (owner != std::this_thread::get_id()) co_return;
            }
            auto& instance = inspect_impl();
            std::unique_ptr<signal_handler> sig { nullptr };
            co_await futures::polling(true);
            if constexpr (shared) _phase.wait(phase::starting, std::memory_order_acquire);
            try {
                for (;;) {
                    if constexpr (shared)
                        _phase.exchange(phase::polling, std::memory_order_acq_rel);
                    else
                        _local_phase = phase::polling;
                    bool poll_again;
                    if constexpr (is_service_promise<derived_t>)
                        poll_again = co_await instance.ping();
                    else
                        poll_again = instance.ping();
                    if (sig_pipe.pop(sig)) [[unlikely]] {
                        const auto action_result = co_await sig->action();
                        sig_pipe.push(std::move(sig));
                        switch (action_result) {
                            case e_break:
                                co_await std::suspend_always{};
                                break;
                            case e_shutdown:
                                if constexpr (shared) _phase.store(phase::detached, std::memory_order_release);
                                else _local_phase = phase::detached;
                                co_return;
                            case e_idle: break;
                            default:;
                        }
                        sig.reset();
                    }
                    if constexpr (shared) {
                        // A touch racing this poll requests another iteration. Once
                        // detached, this generation must never read the new state.
                        auto expected = phase::polling;
                        if (not poll_again) {
                            if (_phase.compare_exchange_strong(expected, phase::detached,
                                                                std::memory_order_acq_rel)) co_return;
                        } else {
                            _phase.exchange(phase::queued, std::memory_order_acq_rel);
                        }
                    } else {
                        if (not poll_again and _local_phase == phase::polling) {
                            _local_phase = phase::detached;
                            co_return;
                        }
                        _local_phase = phase::queued;
                    }
                    co_await suspend();
                }
            } catch (...) {
                // No successor can start until this failing generation releases its claim.
                if constexpr (shared) _phase.store(phase::detached, std::memory_order_release);
                else _local_phase = phase::detached;
                throw;
            }
        }

        /**
         * @brief Returns the single service instance selected by the spawn mode.
         * @return Process-wide instance for shared services or the calling
         * thread's instance for thread-local services.
         */
        static derived_t& inspect_impl() {
            if constexpr (spawn_mode_v == service_spawn_mode::e_thread_shared) {
                static derived_t instance {};
                return instance;
            } else if constexpr (spawn_mode_v == service_spawn_mode::e_thread_local) {
                thread_local derived_t instance {};
                return instance;
            }
        }

        /**
         * @brief Returns the service instance, respawning it if it was detached.
         * @param rnr Runner to spawn the service on.
         * @return Reference to the (possibly respawned) service instance.
         */
        static derived_t& touch_impl(omni_runner rnr = nullptr) {
            auto& instance = inspect_impl();
            if constexpr (shared) {
                instance.touch_shared(rnr.as<runner>());
            } else if (_local_phase == phase::detached) {
                auto* target = rnr.as<runner>();
                if (not target) target = dispatcher::local_service_runner();
                instance.respawn(target);
                _local_phase = phase::queued;
            } else if (_local_phase == phase::polling) {
                _local_phase = phase::queued;
            }
            return instance;
        }

    public:

        /**
         * @brief Start or reuse the thread-shared polling service.
         * @param rnr Target runner for a new task.
         * @return The same instance as inspect().
         * @throws Propagates startup errors. A later call can retry.
         * @note Shared starts are serialized. Callers synchronize their own payload.
         */
        static derived_t& touch(const omni_runner rnr = nullptr)
        requires (spawn_mode_v == service_spawn_mode::e_thread_shared) { return touch_impl(rnr); }

        /**
         * @brief Start or reuse the thread-local polling service.
         * @param rnr Target runner for a new task.
         * @return The same instance as inspect().
         * @throws Propagates startup errors. A later call can retry.
         * @warning Pass the calling thread's runner. A null runner selects the
         * current runner or, before run(), runner zero. The same thread must
         * drive run() until this service detaches.
         */
        static derived_t& touch(const omni_runner rnr)
        requires (spawn_mode_v == service_spawn_mode::e_thread_local) { return touch_impl(rnr); }

        /**
         * @brief Gets the same service instance as @c touch() without respawning it.
         * @return Process-wide instance for shared mode or the calling thread's
         * thread-local instance for unique mode.
         */
        static derived_t& inspect() {
            return inspect_impl();
        }

    };

    /**
     * @brief Concept: type is a service — compatible and derived from @c service_traits.
     * @tparam service_t Type to check.
     */
    template <typename service_t>
    concept is_service = is_service_compatible<service_t>
        and (std::derived_from<service_t, service_traits<service_t, service_spawn_mode::e_thread_local>>
            or std::derived_from<service_t, service_traits<service_t, service_spawn_mode::e_thread_shared>>);
}

#endif // ACE_CORE_SERVICE_H
