/**
 * @file runner.h
 * @brief Per-thread task runner — the core execution unit of the ACE runtime.
 *
 * @details Each @c runner owns a single-thread local task queue (@c _pool), an
 * MPSC inter-thread insertion queue (@c _insert_pool), and a service
 * pool (@c _service_pool).  The dispatcher assigns tasks to runners via
 * @c attach() / @c attach_front().
 *
 * ### Execution loop
 *
 * @c run() processes up to 128 successful pulls per call. Each group of 16
 * gives services a poll and the other task source a turn if work is waiting.
 * During a timer burst, repeat visits to a busy insertion queue can share
 * their group with local continuations so expired waits can catch up.
 *
 * ### Task lifecycle inside a runner
 *
 * 1. @c attach()/@c attach_front() — sets @c _runner on the promise
 *    and enqueues the task.
 * 2. @c yank() — pops a task, calls @c awake(), and decides whether to
 *    re-queue, release, or redirect via router.
 * 3. @c reattach() — returns a task to its owning runner (used by futures
 *    to wake a suspended coroutine).
 *
 * @see ace::core::dispatcher, ace::core::async
 */
#ifndef ACE_RUNNER_H
#define ACE_RUNNER_H

#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <utility>
#include <nukes/dynamic/mpsc_queue.h>

#include "ace/core/tools/macro.h"
#include "ace/core/async.h"


namespace ace::core {

    namespace detail {
        /// @brief Register the singleton dispatcher's epoch waits without a counter pointer in every runner.
        inline std::atomic_uint activity_waiters {};

        /// @brief A service can request a wake time for its runner's next idle wait.
        inline thread_local auto poll_until = std::chrono::steady_clock::time_point::max();

        /// @brief Bound the work between service polls and opportunities to change task source.
        inline constexpr int service_interval = 16;

        /**
         * @brief Keep the platform's blocking-wait machinery out of uncontended handoffs.
         * @param epoch Sequence already advanced by the publisher.
         * @param all Wake every observer for activity changes, or one worker for new work.
         */
        ACE_COLD ACE_NOINLINE inline void notify_epoch(std::atomic<std::uint64_t>& epoch, bool all) noexcept {
            if (all) epoch.notify_all();
            else epoch.notify_one();
        }

        /**
         * @brief Wait for an epoch transition, avoiding a blocking wait on short handoffs.
         * @param epoch Sequence incremented before the publisher checks the waiter count.
         * @param observed Sequence sampled before checking the work predicate.
         * @param waiters Number of threads that may block on this epoch.
         * @param spins Maximum number of active checks before registration.
         * @details Registration and the final check are sequentially consistent
         * with the publisher's increment and count check. Either the waiter sees
         * the change or the publisher sees the waiter and issues a notification.
         */
        inline void wait_for_epoch(const std::atomic<std::uint64_t>& epoch,
                                   std::uint64_t observed, std::atomic_uint& waiters, unsigned spins) noexcept {
            for (unsigned retry = 0; retry < spins; ++retry) {
                if (epoch.load(std::memory_order_acquire) != observed) return;
#if defined(__i386__) || defined(__x86_64__)
                __builtin_ia32_pause();
#endif
            }
            waiters.fetch_add(1, std::memory_order_seq_cst);
            if (epoch.load(std::memory_order_seq_cst) == observed)
                epoch.wait(observed, std::memory_order_acquire);
            waiters.fetch_sub(1, std::memory_order_seq_cst);
        }
    }

    /**
     * @brief Per-thread coroutine execution manager.
     *
     * @details Owns three task queues:
     *  - @c _pool — single-thread queue for local tasks (fast path).
     *  - @c _insert_pool — MPSC queue for cross-thread inserts. Its task
     *    storage has a separate gate so publishers never lock the whole runner.
     *  - @c _service_pool — queue for low-priority polling tasks (service routines).
     *
     * Publishes the number of runnable or currently executing nodes through
     * @c load(). Suspended nodes owned by an external router are not counted.
     */
    struct runner {

        /// @brief Queue type for cross-thread task insertion.
        typedef nukes::dynamic::mpsc_queue<task> insert_pool_t;

        /// @brief Node type of the local task pool.
        typedef runner_pool_t::node_t *pool_node_ptr;
        /// @brief Node type of the cross-thread insertion pool.
        typedef insert_pool_t::node_t *insert_node_ptr;

        /**
         * @brief Source pool selection for the next @c fetch_task_node().
         */
        enum class pull_source : uint8_t {
            e_local_pool,        ///< Pull from the local pool.
            e_interthread_pool,  ///< Pull from the inter-thread insertion pool.
        };

        ACE_CACHE_LINE(0)

        mutable runner_pool_t           _pool               {}; ///< Pool of the assigned tasks
        runner_pool_t                   _service_pool       {}; ///< Pool of low-priority polling tasks (service routines).

        ACE_CACHE_LINE(1)

        mutable insert_pool_t           _insert_pool        {}; ///< Pool for the interthread insertion

        /**
         * @brief Keep wake registrations and the owner's polling state with the runner.
         * @details Occupies the former padding marker's position so member
         * decomposition keeps the task pools and load in their original order.
         */
        struct wait_state {
            mutable std::atomic_uint workers {}; ///< Threads registered for a blocking wake epoch wait.
            bool shared_epoch {}; ///< Only dispatcher epochs have a known waiter count.
            std::uint8_t spins { 80 }; ///< Active checks before parking, disabled on oversubscribed dispatchers.
            std::atomic_bool in_round {}; ///< Claim worker admission before checking the gate and until all pulls end.
            bool timer_burst : 1 {}; ///< Owner saw a batch of expirations in this round.
            bool external_backlog : 1 {}; ///< The last external turn left work in both queues.
            bool io_progress : 1 {}; ///< The owner drained kernel completions during this round.
            int timer = -1; ///< Owner-only monotonic timer, allocated lazily for deadline sleeps.
            static constexpr int idle = -1; ///< No interruptible wait registered.
            static constexpr int waiting = -2; ///< Expected futex word before a coarse wait.
            static constexpr int notified = -3; ///< Publication arrived before or during a coarse wait.
            std::atomic_int alarm {idle}; ///< Wait state or the borrowed timer descriptor for a precise sleep.
            static_assert(sizeof(alarm) == 4 and alignof(std::atomic_int) >= 4 and std::atomic_int::is_always_lock_free);

            /// @brief Keep the timer with this runner object across queue moves and close it after all publishers stop.
            ~wait_state() { if (timer >= 0) ::close(timer); }
        } _waiting {};

        std::atomic<std::size_t>         _runnable_load  {};                             ///< Runnable and currently executing nodes.
        std::atomic<std::uint64_t>       _wake_epoch     {};                             ///< Changes whenever work is published to this runner.
        std::atomic<std::uint64_t>*      _activity_epoch {};                             ///< Dispatcher transition notification; null for standalone runners.
        std::atomic<std::size_t> _external_registrations {}; ///< External operations holding this runner until publication.
        std::size_t _retained_operations {}; ///< Owner-only registrations awaiting router retirement on dequeue.
        pull_source                      _pull_source    { pull_source::e_local_pool };  ///< Pool selected for the next fetch.

        static thread_local omni_runner current_runner_ptr; ///< Runner active on the current thread (set inside @c run()).

        /// @brief Start with empty task queues before the dispatcher binds its activity epoch.
        runner() = default;

        /**
         * @brief Destroy queued tasks and their coroutine frames.
         * @warning Synchronize destruction with producers and complete or cancel
         * external registrations before the runner is destroyed.
         */
        ~runner() { discard_queued_tasks(); }

        /**
         * @brief Move constructor — transfers all pools and task count.
         * @param t Source runner to move from.
         * @warning Synchronize moves with all producers. Neither runner may be
         * executing or have tasks parked in external routers or services.
         * Moving a runner with outstanding operation registrations terminates.
         */
        runner(runner &&t) noexcept;

        /**
         * @brief Move assignment — transfers all pools and task count.
         * @param t Source runner to move from.
         * @warning Synchronize moves with all producers. Neither runner may be
         * executing or have tasks parked in external routers or services.
         * Moving a runner with outstanding operation registrations terminates.
         * @return Reference to this runner.
         */
        runner &operator=(runner &&t) noexcept;

        /**
         * @brief Defines current active runner on the current thread
         * @warning Returns nullptr if @c runner::run() is not in action
         * @return This thread runner ptr
         */
        static omni_runner get() { return current_runner_ptr; }

        /**
         * @brief Retain an operation's router until its node returns to the owner.
         * @param node Currently executing task. Only its running thread may register it.
         * @details The operation takes exclusive ownership of the node and must
         * publish it exactly once through @c resume_operation(). The installed
         * router remains available for cancellation until the owner dequeues
         * the node. External publishers must never inspect or retire the router.
         * The node must keep its original runner until retirement.
         */
        static void retain_operation(omni_node node) noexcept {
            ++node->_data._coroutine.promise()._runner.as<runner>()->_retained_operations;
            node->_data._coroutine.promise()._flags.retained_operation = true;
        }

        /**
         * @brief Return a retained operation to its owner without retiring its router.
         * @param node Unique node obtained by completing or canceling the operation.
         * @details May run on a foreign thread. The caller must synchronize
         * extraction of the node with concurrent completion and cancellation.
         * Consumes the node by value; the caller must clear any stored copy.
         * @throws std::runtime_error if the node or destination queue is invalid.
         * @throws std::logic_error if the node has no owning runner.
         */
        static void resume_operation(omni_node node) {
            reattach_impl(node, current_runner_ptr, true);
        }

        /**
         * @brief Pin this runner while an external operation owns a suspended node.
         * @details Call before publishing the registration externally. Its owner
         * must call @c release_external_operation() after returning the node.
         */
        void register_external_operation() noexcept {
            _external_registrations.fetch_add(1, std::memory_order_relaxed);
        }

        /**
         * @brief Release an external registration after publishing its node.
         * @details May run on a foreign thread. Its release synchronizes with
         * the idle dispatcher's acquire check before moving or destroying runners.
         */
        void release_external_operation() noexcept {
            _external_registrations.fetch_sub(1, std::memory_order_release);
        }

        /**
         * @brief Returns task node into source @c runner
         * @param node Task node to be reattached into @c runner
         * @param local_runner_ptr Runner that requests reattach operation
         */
        static void reattach(omni_node& node, const omni_runner local_runner_ptr = current_runner_ptr);

        /**
         * @brief Returns task node into source @c runner
         * @param node Task node to be reattached into @c runner
         * @param local_runner_ptr Runner that requests reattach operation
         */
        static void reattach(omni_node&& node, const omni_runner local_runner_ptr = current_runner_ptr);

        /**
         * @brief Returns task node into source @c runner
         * @param node Task node to be reattached into a front of the @c runner pool
         * @param local_runner_ptr Runner that requests reattach operation
         */
        static void reattach_front(omni_node& node, const omni_runner local_runner_ptr = current_runner_ptr);

        /**
         * @brief Returns task node into source @c runner
         * @param node Task node to be reattached into a front of the @c runner pool
         * @param local_runner_ptr Runner that requests reattach operation
         */
        static void reattach_front(omni_node&& node, const omni_runner local_runner_ptr = current_runner_ptr);

        /**
         * @brief Returns the published scheduling load.
         * @details Counts nodes that are queued or currently executing. Nodes
         * suspended in an external router are excluded until reattachment.
         * @return Current runnable load.
         */
        [[nodiscard]] std::size_t load() const noexcept {
            return _runnable_load.load(std::memory_order_relaxed);
        }

        /**
         * @brief Checks quiescence with acquire semantics.
         * @details Observing zero synchronizes with the final runnable release,
         * making task writes visible before @c run() returns or reload proceeds.
         */
        [[nodiscard]] bool quiescent() const noexcept {
            return _runnable_load.load(std::memory_order_acquire) == 0;
        }

        /**
         * @brief Connects this runner to the dispatcher's activity epoch.
         * @param activity_epoch Epoch notified on idle-to-active and active-to-idle transitions.
         * @warning The pointed-to atomic must outlive this runner.
         */
        void bind_activity_epoch(std::atomic<std::uint64_t>* activity_epoch) noexcept {
            _activity_epoch = activity_epoch;
            _waiting.shared_epoch = false;
        }

        /// @brief Capture the wake sequence before checking work to detect concurrent publication.
        [[nodiscard]] std::uint64_t wake_epoch() const noexcept {
            return _wake_epoch.load(std::memory_order_acquire);
        }

        /**
         * @brief Park an idle runner only if publication has not advanced its wake sequence.
         * @param observed Sequence value previously returned by @c wake_epoch().
         */
        void wait_for_work(const std::uint64_t observed) const noexcept {
            detail::wait_for_epoch(_wake_epoch, observed, _waiting.workers, _waiting.spins);
        }

        /// @brief Advance the epoch so an idle worker cannot sleep through a new batch.
        void notify_worker() noexcept {
            _wake_epoch.fetch_add(1, std::memory_order_seq_cst);
            if (_waiting.workers.load(std::memory_order_seq_cst) != 0)
                detail::notify_epoch(_wake_epoch, false);
        }

        /**
         * @brief Consume one runnable task so another queue can be serviced between pulls.
         * @return @b true if task was processed, @b false otherwise
         */
        bool yank() noexcept { return pull() or yank_service(); }

        /**
         * @brief Poll one service task to make progress on outstanding operations.
         * @return @b true if task was processed, @b false otherwise
         */
        bool yank_service() noexcept;

        /**
         * @brief Identify service-only rounds so the dispatcher can apply polling backoff.
         * @return @c true when both ordinary task sources are empty and a service remains.
         * @details A large external batch may span several rounds. Sleeping between
         * them can delay timer registration even though work is already queued.
         */
        bool is_polling() const noexcept {
            return _pool.empty() and not _service_pool.empty() and _insert_pool.empty();
        };

        /**
         * @brief Pump up to 128 successful @c yank() calls in one round.
         * @details Additional service polls are outside this budget. A round
         * may end earlier when the selected task source runs out of work or
         * the only remaining service has supplied a wake deadline.
         * With both queues continuously busy, the first turns get 16 pulls each.
         * After a timer burst, subsequent groups allow six external pulls and
         * ten local pulls until the round ends or the runner observes an empty
         * input. Due continuations can catch up without delaying service polls.
         * The hint affects the local FIFO as a whole.
         * @return @c true if the runner made progress, @c false otherwise.
         */
        bool run() noexcept;

        /**
         * @brief Attach a spawnable task or automaton to the runner.
         * @details Valued coroutines use a carrier that forwards their suspension.
         * Initial publication preserves a router installed before attachment.
         * @tparam async_return_t Result type of the incoming coroutine.
         * @tparam promise_rule_t Spawnable promise policy of the coroutine.
         * @param new_task Task to transfer to the runner.
         * @throws std::invalid_argument if the task is empty or complete.
         * @throws std::bad_alloc if task storage cannot be allocated.
         * @throws std::runtime_error if insertion into the destination queue fails.
         */
        template <typename async_return_t, template <typename> typename promise_rule_t>
        requires is_spawnable_rule<promise_rule_t>
        void attach(async<async_return_t, promise_rule_t> &&new_task);

        /**
         * @brief Give a newly attached task priority on its own runner.
         * @details Local calls push to the front. External calls preserve FIFO
         * order in the insertion queue. As with @c attach(), a preinstalled
         * router must survive until the first dispatch.
         * @tparam async_return_t Result type of the incoming coroutine.
         * @tparam promise_rule_t Spawnable promise policy of the coroutine.
         * @param new_task Task to transfer to the runner.
         * @throws std::invalid_argument if the task is empty or complete.
         * @throws std::bad_alloc if task storage cannot be allocated.
         * @throws std::runtime_error if insertion into the destination queue fails.
         */
        template <typename async_return_t, template <typename> typename promise_rule_t>
        requires is_spawnable_rule<promise_rule_t>
        void attach_front(async<async_return_t, promise_rule_t> &&new_task);

        /**
         * @brief Inspect all three queues before moving or discarding a quiescent runner.
         * @return @b true if empty, @b false otherwise
         */
        [[nodiscard]] bool empty() const noexcept {
            return _pool.empty() and _service_pool.empty() and _insert_pool.empty();
        };

        /**
         * @brief Fetches one task node from the selected pool.
         * @details Alternates between the local pool and the insertion pool
         * when the current one is empty.
         * @return The fetched node, or a null node when both pools are empty.
         */
        omni_node fetch_task_node();

        /**
         * @brief Send an observer node through this runner without moving its owner.
         * @param node Observer owned by the originating runner.
         * @details The destination acknowledges the visit without executing the
         * observer. Its control block can still be cancelled on the origin.
         */
        void visit(omni_node node) noexcept {
            acquire_runnable();
            node->_data.release_router();
            if (not push_insert_node(node)) std::terminate();
        }

        /**
         * @brief Transfer a node with a self-contained migration router.
         * @param node Executing node. Neither caller nor sender may use it after publication.
         * @param target Destination runner that must outlive the transferred node.
         * @details Detach the router before publication and release its arena
         * allocation on the source thread before dropping the source runnable
         * reference. The destination can resume or destroy the frame immediately.
         * @warning Only for migration routers whose destruction is independent
         * of the task, its frame and its awaiters. Retained operations and
         * user routers with observable retirement must use the regular paths.
         * @throws std::runtime_error if destination publication fails.
         */
        static ACE_INLINE void migrate(omni_node& node, runner* target) {
            node->_data._coroutine.promise()._runner = target;
            auto retiring = node->_data._coroutine.promise()._runner_router.reset();
            target->acquire_runnable();
            target->publish_counted(node, current_runner_ptr);
        }

    private:

        /**
         * @brief Try ordinary work separately so a round can stop after its first idle clock poll.
         * @return True when a local or incoming task was processed.
         */
        bool pull() noexcept;

        /**
         * @brief Bind and publish a new task without treating its first dispatch as a wakeup.
         * @details Both priorities validate the task once, preserve its router
         * and release the captured node if carrier construction or publication fails.
         * @tparam Front Give the task priority when called by this runner.
         * @tparam async_return_t Result type used to select the carrier path.
         * @tparam promise_rule_t Spawnable promise policy of the coroutine.
         * @param new_task Task to transfer to the runner.
         * @throws std::invalid_argument if the task is empty or complete.
         * @throws std::bad_alloc if node or carrier allocation fails.
         * @throws std::runtime_error if publication fails.
         */
        template <bool Front, typename async_return_t, template <typename> typename promise_rule_t>
        requires is_spawnable_rule<promise_rule_t>
        void enqueue(async<async_return_t, promise_rule_t> &&new_task);

        friend class dispatcher; // Drain queues before the runner vector starts destruction.

        /// @brief Return queued tasks to their original pools before shutdown destroys the runners.
        void discard_queued_tasks() noexcept;

        /// @brief Invalidate a dispatcher idle snapshot when a runner becomes busy or idle.
        void signal_activity() noexcept {
            auto* const epoch = _activity_epoch;
            if (not epoch) return;
            epoch->fetch_add(1, std::memory_order_seq_cst);
            if (not _waiting.shared_epoch or detail::activity_waiters.load(std::memory_order_seq_cst) != 0)
                detail::notify_epoch(*epoch, true);
        }

        /**
         * @brief Count the node before publication so a waiting runner can detect incoming work.
         * @details Idle workers wait for the epoch. A polling clock already counts
         * toward load and is notified only after the external queue owns the node.
         */
        void acquire_runnable() noexcept {
            const auto previous = _runnable_load.fetch_add(1, std::memory_order_seq_cst);
            if (previous == 0) {
                notify_worker();
                signal_activity();
            }
        }

        /**
         * @brief Interrupt a timed sleep only after the runner can consume the new task.
         * @param alarm Registered coarse wait or descriptor kept open until publishers stop.
         * @details A zero delay would disarm timerfd. A stale notice can only
         * prompt another poll, since the wheel checks every deadline. If the
         * syscall fails, the bounded poll still returns on its own.
         */
        ACE_COLD ACE_NOINLINE void wake_timer(int alarm) noexcept {
            if (alarm < 0) {
                // Retain a wake before FUTEX_WAIT. Always wake as well: another
                // publisher may have changed the word but not yet made its syscall.
                int waiting = wait_state::waiting;
                _waiting.alarm.compare_exchange_strong(waiting, wait_state::notified);
                (void)::syscall(SYS_futex, &_waiting.alarm, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
                return;
            }
            const itimerspec now{{}, {0, 1}};
            (void)::timerfd_settime(alarm, 0, &now, nullptr);
        }

        /**
         * @brief Roll back a counted publication rejected by the insertion queue.
         * @throws std::runtime_error The caller retains the unpublished task.
         */
        [[noreturn]] ACE_COLD ACE_NOINLINE void publication_failed() {
            release_runnable();
            throw std::runtime_error { "failed to publish a reattached task" };
        }

        /**
         * @brief Publish a runnable node already counted by this runner.
         * @tparam Front Prioritize local continuations without reordering external submissions.
         * @param node Node owned by the caller until successful publication.
         * @param local Runner executing the handoff, or null outside a runner.
         * @throws std::runtime_error If insertion fails, after rolling back the count.
         * @warning The receiver may destroy the node immediately after publication.
         */
        template <bool Front = false>
        void publish_counted(omni_node node, omni_runner local) {
            if (local.as<runner>() == this) {
                if constexpr (Front) {
                    node->_data.prefetch();
                    _pool.push_node_front(node);
                    _pull_source = pull_source::e_local_pool;
                } else {
                    _pool.push_node(node);
                }
            } else if (not push_insert_node(node)) {
                publication_failed();
            }
        }

        /// @brief Removes one node after it leaves the runnable state.
        void release_runnable() noexcept;

        /// @brief Reserve a task node that stays valid across runner and waiter queue transfers.
        [[nodiscard]] insert_node_ptr capture_insert_node() noexcept;

        /// @brief Take the next published node without blocking concurrent storage reclamation.
        [[nodiscard]] insert_node_ptr pop_insert_node() noexcept;

        /**
         * @brief Publish a counted node before waking a runner parked on its clock.
         * @param node Task transferred to the destination on successful insertion.
         * @return Whether the queue took ownership.
         * @details The sequentially consistent alarm read follows the load
         * increment. Either the waiter sees that increment or the publisher
         * sees the registered descriptor. Save it before handing off the node.
         */
        [[nodiscard]] bool push_insert_node(insert_node_ptr node) noexcept;

        /// @brief Destroy the payload before returning its slot to the allocating pool.
        void release_insert_node(insert_node_ptr node) noexcept;

        /**
         * @brief Carrier wrapper for valued tasks: resumes the inner coroutine
         * until it finishes or is canceled.
         * @param inner Valued task to carry.
         */
        template <typename async_return_t>
        static task carrier(async<async_return_t> inner) {
            while (not inner._coroutine.done() and inner._coroutine.promise().status() not_eq e_canceled)
                co_await carrier_suspend{inner};
            co_return;
        }

        /**
         * @brief Carrier wrapper for automaton tasks.
         * @param inner Automaton task to carry.
         */
        template <typename async_return_t>
        static task carrier(async<async_return_t, automaton_rule> inner) {
            while (not inner._coroutine.done() and inner._coroutine.promise().status() not_eq e_canceled)
                co_await automaton_suspend{inner};
            co_return;
        }

        /**
         * @brief Awaitable used by @c carrier for ordinary valued tasks.
         * @details Steals the inner coroutine's router and roaming state
         * onto the carrier promise before suspending.
         * @tparam async_return_t Return type of the carried task.
         */
        template <typename async_return_t>
        struct carrier_suspend final : traits::future_traits<carrier_suspend<async_return_t>> {
            async<async_return_t>& _inner; ///< Carried task.
            IMPORT_FUTURE_ENV(carrier_suspend)

            /**
             * @brief Constructs the suspend point.
             * @param inner Carried task.
             */
            explicit carrier_suspend(async<async_return_t>& inner) : _inner(inner) {}

            /**
             * @brief @c true when the inner task is done, canceled or immediately resumable.
             */
            bool await_ready() override {
                if (_inner._coroutine.done()) return true;
                if (_inner._coroutine.promise().status() == e_canceled) return true;
                return _inner.await_ready();
            }

            /**
             * @brief Forward the inner task's router and roaming policy to its carrier.
             * @param coroutine Carrier's promise accessor.
             * @return Always @c true — the carrier always suspends.
             */
            bool await_suspend(auto coroutine) {
                _inner._coroutine.promise()._carrier = coroutine;
                return _inner.await_suspend(coroutine);
            }

            /// @brief Stop forwarding cancellation before the carrier frame can retire.
            ~carrier_suspend() override { _inner._coroutine.promise()._carrier = nullptr; }

            /// @brief No value produced.
            void await_resume() { }
        };

        /**
         * @brief Awaitable used by @c carrier for automaton tasks.
         * @details Mirrors @c carrier_suspend but also re-attaches the
         * yield waiter when the automaton finishes or yields.
         * @tparam async_return_t Return type of the carried automaton.
         */
        template <typename async_return_t>
        struct automaton_suspend final : traits::future_traits<automaton_suspend<async_return_t>> {
            async<async_return_t, automaton_rule>& _inner; ///< Carried automaton.
            IMPORT_FUTURE_ENV(automaton_suspend)

            /**
             * @brief Constructs the suspend point.
             * @param inner Carried automaton.
             */
            explicit automaton_suspend(async<async_return_t, automaton_rule>& inner) : _inner(inner) {}

            bool await_ready() override {
                if (_inner._coroutine.done()) {
                    try_reattach_waiter();
                    return true;
                }
                if (_inner._coroutine.promise().status() == e_canceled) {
                    try_reattach_waiter();
                    return true;
                }
                if (_inner._coroutine.promise().status() == e_executed_with_value) {
                    try_reattach_waiter();
                    return false;
                }
                const bool inner_ready = _inner.await_ready();
                if (_inner._coroutine.done()) {
                    try_reattach_waiter();
                    return true;
                }
                if (_inner._coroutine.promise().status() == e_executed_with_value)
                    try_reattach_waiter();
                return inner_ready;
            }

        private:
            /**
             * @brief Re-attaches the pending yield waiter, if any.
             */
            void try_reattach_waiter() {
                if (_inner._coroutine.promise()._yield_waiter) {
                    runner::reattach(_inner._coroutine.promise()._yield_waiter);
                    _inner._coroutine.promise()._yield_waiter.reset();
                }
            }
        public:

            /**
             * @brief Forward the automaton's router and roaming policy to its carrier.
             * @param coroutine Carrier's promise accessor.
             * @return Always @c true — the carrier always suspends.
             */
            bool await_suspend(auto coroutine) {
                _inner._coroutine.promise()._carrier = coroutine;
                return _inner.await_suspend(coroutine);
            }

            /// @brief Stop forwarding cancellation before the carrier frame can retire.
            ~automaton_suspend() override { _inner._coroutine.promise()._carrier = nullptr; }

            /// @brief No value produced.
            void await_resume() { }
        };

        /**
         * @brief Returns task node into source @c runner
         * @param node Task node to be reattached into @c runner
         * @param local_runner_ptr Runner that requests reattach operation
         * @param keep_router Preserve a new task's router or retire a retained operation on owner dequeue.
         */
        static void reattach_impl(omni_node& node, const omni_runner local_runner_ptr, bool keep_router = false);

        /**
         * @brief Release the completed wait's router before prioritizing the continuation.
         * @param node Suspended task whose ownership transfers on successful publication.
         * @param local_runner_ptr Calling runner, or null on an external thread.
         * @throws std::runtime_error if the task is idle or publication fails.
         * @throws std::logic_error if the task has no owning runner.
         */
        static void reattach_front_impl(omni_node& node, const omni_runner local_runner_ptr);

    };


    // Both supported toolchains provide offsetof for this non-standard-layout
    // type. Preserve the runner/pool address invariant used by omni_runner.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
    static_assert(offsetof(runner, _pool) == 0, "runner pool must start at the runner address");
#pragma GCC diagnostic pop

    inline runner::runner(runner &&t) noexcept {
        *this = std::move(t);
    };

    inline runner& runner::operator=(runner &&t) noexcept {
        if (this == &t) return *this;
        // A registered waiter retains the runner's address outside these queues.
        if (_retained_operations != 0 or t._retained_operations != 0 or
            _external_registrations.load(std::memory_order_acquire) != 0 or
            t._external_registrations.load(std::memory_order_acquire) != 0)
            std::terminate();
        discard_queued_tasks();
        this->_pool = std::move(t._pool);
        this->_service_pool = std::move(t._service_pool);
        // Keep a valid empty MPSC dummy in the moved-from runner. Moving its
        // insertion queue without a replacement leaves publication unusable.
        std::swap(_insert_pool, t._insert_pool);
        this->_pull_source = t._pull_source;
        this->_runnable_load.store(
            t._runnable_load.exchange(0, std::memory_order_relaxed),
            std::memory_order_relaxed);
        this->_wake_epoch.store(
            t._wake_epoch.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
        this->_activity_epoch = t._activity_epoch;
        t._activity_epoch = nullptr;
        this->_waiting.spins = t._waiting.spins;
        this->_waiting.shared_epoch = std::exchange(t._waiting.shared_epoch, false);
        // Queued tasks retain their promise identity across queue movement.
        for (auto* node = const_cast<runner_pool_t::node_t*>(_pool.inspect_head()); node; node = node->_next)
            node->_data._coroutine.promise()._runner = this;
        for (auto* node = const_cast<runner_pool_t::node_t*>(_service_pool.inspect_head()); node; node = node->_next)
            node->_data._coroutine.promise()._runner = this;
        for (auto* node = const_cast<insert_pool_t::node_t*>(_insert_pool.inspect_head()); node; node = node->next()) {
            if (node->_data._coroutine) node->_data._coroutine.promise()._runner = this;
        }
        return *this;
    };

    inline void runner::discard_queued_tasks() noexcept {
        bool retired;
        do {
            retired = false;
            while (auto* node = _pool.pop_node()) {
                release_insert_node(omni_node(node));
                retired = true;
            }
            while (auto* node = _service_pool.pop_node()) {
                release_insert_node(omni_node(node));
                retired = true;
            }
            while (auto* node = _insert_pool.pop_node()) {
                release_insert_node(node);
                retired = true;
            }
        } while (retired);
    }


    inline void runner::release_runnable() noexcept {
        const std::size_t previous = _runnable_load.fetch_sub(1, std::memory_order_seq_cst);
        if (previous == 1) signal_activity();
    }


    inline runner::insert_node_ptr runner::capture_insert_node() noexcept {
        insert_node_ptr node = nullptr;
        const bool captured = _insert_pool._mempool.capture(node);
        return captured ? node : nullptr;
    }


    inline runner::insert_node_ptr runner::pop_insert_node() noexcept {
        return _insert_pool.pop_node();
    }


    inline bool runner::push_insert_node(insert_node_ptr node) noexcept {
        const int alarm = _waiting.alarm.load(std::memory_order_seq_cst);
        const bool published = _insert_pool.push_node(node);
        if (alarm != wait_state::idle and published) [[unlikely]] wake_timer(alarm);
        return published;
    }


    inline void runner::release_insert_node(insert_node_ptr node) noexcept {
        _insert_pool.release_node(node);
    }


    inline void runner::reattach_impl(omni_node& node, const omni_runner local_runner_ptr, bool keep_router) {
        using namespace nukes::detail::nodes;
        if (not node or not node->_data.is_exist()) [[unlikely]]
            throw std::runtime_error { "trying to 'reattach' idle context" };
        omni_runner target_runner_ptr = node->_data._coroutine.promise()._runner;
        if (not target_runner_ptr) [[unlikely]]
            throw std::logic_error {
                "'reattach' operation can't be applied to 'ace::core::async<...>'s "
                "which are not running at the 'ace::core::runner'"
            };
        auto* target = target_runner_ptr.as<runner>();
        target->acquire_runnable();
        if (not keep_router) node->_data.release_router();
        target->publish_counted(node, local_runner_ptr);
    }


    inline void runner::reattach_front_impl(omni_node& node, const omni_runner local_runner_ptr) {
        using namespace nukes::detail::nodes;
        if (not node or not node->_data.is_exist()) [[unlikely]]
            throw std::runtime_error { "trying to 'reattach_front' idle context" };
        omni_runner target_runner_ptr = node->_data._coroutine.promise()._runner;
        if (not target_runner_ptr) [[unlikely]]
            throw std::logic_error {
                "'reattach_front' operation can't be applied to 'ace::core::async<...>'s "
                "which are not running at the 'ace::core::runner'"
            };
        auto* target = target_runner_ptr.as<runner>();
        target->acquire_runnable();
        node->_data.release_router();
        target->publish_counted<true>(node, local_runner_ptr);
    }


    inline void runner::reattach(omni_node& node, const omni_runner local_runner_ptr) {
        reattach_impl(node, local_runner_ptr);
        node.reset();
    }

    inline void runner::reattach(omni_node&& node, const omni_runner local_runner_ptr) {
        reattach_impl(node, local_runner_ptr);
    }

    inline void runner::reattach_front(omni_node& node, const omni_runner local_runner_ptr) {
        reattach_front_impl(node, local_runner_ptr);
        node.reset();
    }

    inline void runner::reattach_front(omni_node&& node, const omni_runner local_runner_ptr) {
        reattach_front_impl(node, local_runner_ptr);
    }


    template<typename async_t, typename returnT, template <typename> typename promise_rule_t>
    bool traits::promise_router<async_t, returnT, promise_rule_t>::cancel_yield() noexcept {
        if constexpr (is_automaton_rule<promise_rule_t>) {
            if (not _address) return false;
            auto handle = coroutine_t::from_address(_address);
            auto waiter = handle.promise()._yield_waiter;
            // Reattachment releases the waiter's ping/join router. Detach the
            // registration first so it cannot retain or publish the same node.
            handle.promise()._yield_waiter.reset();
            if (waiter) runner::reattach(waiter);
        }
        return true;
    }


    template<typename returnT, template <typename> typename promise_rule_t>
    requires is_rule<promise_rule_t>
    void async<returnT, promise_rule_t>::release_waiters() {
        if constexpr (is_spawnable_rule<promise_rule_t>) {
            if (_coroutine.promise()._waiters) {
                omni_node waiter = _coroutine.promise()._waiters->pop_node();
                while (waiter.operator bool() and waiter->_data.is_exist()) {
                    waiter->_data.release_future();
                    runner::reattach(waiter);
                    waiter = _coroutine.promise()._waiters->pop_node();
                }
            }
        }
    }


    template <bool Front, typename async_return_t, template <typename> typename promise_rule_t>
        requires is_spawnable_rule<promise_rule_t>
    void runner::enqueue(async<async_return_t, promise_rule_t> &&new_task) {
        if (not new_task.is_exist()) throw std::invalid_argument("cannot attach an idle task");
        new_task._coroutine.promise()._runner = this;
        if (insert_node_ptr new_node = capture_insert_node()) {
            try {
                if constexpr (std::is_void_v<async_return_t>) {
                    // A freshly captured node contains an empty task. Transfer
                    // its only owning field without retiring an empty destination.
                    std::swap(new_node->_data._coroutine, new_task._coroutine);
                } else {
                    new_node->_data = carrier(std::move(new_task));
                    new_node->_data._coroutine.promise()._runner = this;
                }
                // The task was validated on entry and its destination is known.
                // A manually started task may already own a router.
                acquire_runnable();
                publish_counted<Front>(omni_node(new_node), current_runner_ptr);
            } catch (...) {
                release_insert_node(new_node);
                throw;
            }
            return;
        }
        throw std::bad_alloc {};
    }

    template <typename async_return_t, template <typename> typename promise_rule_t>
        requires is_spawnable_rule<promise_rule_t>
    void runner::attach(async<async_return_t, promise_rule_t> &&new_task) {
        enqueue<false>(std::move(new_task));
    }

    template <typename async_return_t, template <typename> typename promise_rule_t>
        requires is_spawnable_rule<promise_rule_t>
    void runner::attach_front(async<async_return_t, promise_rule_t> &&new_task) {
        enqueue<true>(std::move(new_task));
    }


    inline bool runner::pull() noexcept {
        using namespace nukes::detail::nodes;

        promise_lifecycle touch_result = e_executed;
        omni_node task_unit = fetch_task_node();

        if (not task_unit) [[unlikely]] return false;

        // NOTE: Prefetching next task frame
        if (const auto head = _pool.inspect_head()) [[likely]]
            head->_data.prefetch();

        auto& promise = task_unit->_data._coroutine.promise();
        if (promise._flags.visit_only and promise._runner.as<runner>() != this) [[unlikely]] {
            // Cancellation may be running on the origin. Do not inspect status
            // or release its router here. Only the queue node changes hands.
            reattach_impl(task_unit, current_runner_ptr, true);
            release_runnable();
            return true;
        }
        if (promise._flags.retained_operation) {
            promise._flags.retained_operation = false;
            --_retained_operations;
            task_unit->_data.release_router();
        }
        // NOTE: Proceeding async
        task_unit->_data.awake(&touch_result);

        // NOTE: Checking if async can be resumed
        const bool is_resumable {
            task_unit->_data
            and touch_result not_eq e_failed
            and touch_result not_eq e_finished
            and touch_result not_eq e_canceled
        };

        // NOTE: If task is idle, releasing its node.
        if (not is_resumable) {
            release_insert_node(task_unit);
            release_runnable();
            return true;
        }

        // NOTE: Forwarding the async via passed router if needed
        if (task_unit->_data._coroutine.promise()._runner_router) [[likely]] {
            const bool ownership_transferred =
                task_unit->_data._coroutine.promise()._runner_router->redirect(task_unit);
            if (not ownership_transferred) {
                task_unit->_data.release_router();
                reattach(task_unit, current_runner_ptr);
            }
            // Keep the source counted until the destination owns the task.
            release_runnable();
            return true;
        }

        // A composed observer can yield directly back to its home runner,
        // including when the arena cannot allocate a migration router.
        if (task_unit->_data._coroutine.promise()._runner.as<runner>() != this) [[unlikely]] {
            reattach(task_unit, current_runner_ptr);
            release_runnable();
            return true;
        }

        // NOTE: If task is a service unit then placing it to the service pool
        if (task_unit->_data._coroutine.promise()._flags.polling) {
            _service_pool.push_node(task_unit);
            return true;
        }

        // NOTE: Returning task back to the local pool on this step
        _pool.push_node(task_unit);
        return true;
    }


    inline bool runner::yank_service() noexcept {

        promise_lifecycle touch_result = e_executed;
        omni_node service_unit = _service_pool.pop_node();

        // NOTE: If node is empty breaking
        if (not service_unit) [[unlikely]] return false;

        // NOTE: Proceeding async
        service_unit->_data.awake(&touch_result);

        // NOTE: Checking if async can be resumed
        const bool is_resumable {
            service_unit->_data
            and touch_result not_eq e_failed
            and touch_result not_eq e_finished
            and touch_result not_eq e_canceled
        };

        // NOTE: If task is idle, releasing its node.
        if (not is_resumable) {
            release_insert_node(service_unit);
            release_runnable();
            return true;
        }

        // NOTE: Forwarding the async via passed router if needed
        if (service_unit->_data._coroutine.promise()._runner_router) [[likely]] {
            const bool ownership_transferred =
                service_unit->_data._coroutine.promise()._runner_router->redirect(service_unit);
            if (not ownership_transferred) {
                service_unit->_data.release_router();
                reattach(service_unit, current_runner_ptr);
            }
            // Polling tasks follow the same publication protocol as regular tasks.
            release_runnable();
            return true;
        }

        // A composed observer can yield directly back to its home runner,
        // including when the arena cannot allocate a migration router.
        if (service_unit->_data._coroutine.promise()._runner.as<runner>() != this) [[unlikely]] {
            reattach(service_unit, current_runner_ptr);
            release_runnable();
            return true;
        }

        // NOTE: Returning task back to the local pool on this step
        _service_pool.push_node(service_unit);
        return true;
    }


    inline bool runner::run() noexcept {
        constexpr int interval = detail::service_interval;
        constexpr int external_turn = 6;
        _waiting.timer_burst = false;
        _waiting.external_backlog = false;
        _waiting.io_progress = false;
        int i = 0;
        current_runner_ptr = this;
        for (constexpr int yank_limit = 128; i < yank_limit; ++i) {
            if (not pull()) {
                if (not yank_service()) break;
                if (detail::poll_until != std::chrono::steady_clock::time_point::max() and load() == 1) {
                    ++i; // Count the poll so the return path does not immediately repeat it.
                    break;
                }
            }
            if (i % interval == interval - 1) {
                // Repeatedly resuming a lone clock here would spend the rest
                // of the round sampling the same interval before backing off.
                if (yank_service() and detail::poll_until != std::chrono::steady_clock::time_point::max()
                    and load() == 1) break;
                if (_pull_source == pull_source::e_local_pool) {
                    const bool incoming = not _insert_pool.empty();
                    if (incoming) _pull_source = pull_source::e_interthread_pool;
                    // The last local continuation can finish exactly at a poll.
                    if (not incoming or _pool.empty()) _waiting.external_backlog = false;
                    continue;
                }
            } else if (i % interval != external_turn - 1 or not _waiting.external_backlog
                       or not _waiting.timer_burst or _pull_source != pull_source::e_interthread_pool) {
                continue;
            }
            // Leave a fresh external group intact so a sender and receiver
            // can both run before a suspended local task gets another turn.
            if (not _pool.empty()) {
                _pull_source = pull_source::e_local_pool;
                _waiting.external_backlog = not _insert_pool.empty();
            } else _waiting.external_backlog = false;
        }
        current_runner_ptr = nullptr;
        return i not_eq 0 or yank_service();
    }

    inline omni_node runner::fetch_task_node() {
        using namespace nukes::detail::nodes;
        omni_node task_unit {};
        // NOTE: Trying to fetch from local pool
        if (_pull_source == pull_source::e_local_pool) {
            task_unit = _pool.pop_node();
            // A new external task can immediately publish local work. Wait for
            // the next regular boundary before considering an early return.
            if (not task_unit) {
                _waiting.external_backlog = false;
                _pull_source = pull_source::e_interthread_pool;
            }
        }
        // NOTE: Trying to fetch from interthread pool
        if (_pull_source == pull_source::e_interthread_pool) {
            task_unit = pop_insert_node();
            // A service can refill this queue before the next regular poll.
            // Its first turn must not inherit the previous batch's short turn.
            if (not task_unit) {
                _waiting.external_backlog = false;
                _pull_source = pull_source::e_local_pool;
            }
        }
        return task_unit;
    }
} // end namespace ace::core


inline thread_local ace::omni_runner ace::core::runner::current_runner_ptr {};

template<typename returnT, template <typename> typename promise_rule_t>
requires ace::core::is_rule<promise_rule_t>
auto ace::core::async<returnT, promise_rule_t>::get_current_pool() noexcept
-> runner_pool_t* { return runner::get(); }

//==============================DEFINITIONS==================================

#undef ACE_RUNNER_META
#undef ACE_RUNNER_MEMBER
#endif // ACE_RUNNER_H
