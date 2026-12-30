/**
* @file dispatcher.h
 * @brief Multi-threaded task dispatcher that distributes coroutines across runners.
 *
 * @details The @c dispatcher is the multi-thread layer of the ACE runtime.  It
 * owns a vector of @c runner objects — one per OS thread — and drives them
 * through a coordinated polling loop.
 *
 * ### Thread model
 *
 * - The <b>main thread</b> runs @c runner[0] directly from @c dispatcher::run().
 * - Persistent <b>worker threads</b> drive runners 1..N-1 and sleep on atomic
 *   epochs while no run is active or their runner has no runnable work.
 * - @c run() drives runner 0 and waits for zero load and the end of admitted
 *   worker rounds. Later submissions wait for the next call.
 *
 * ### Task assignment
 *
 * Automatic assignment uses power-of-two choices: a rotating anchor and one
 * pseudo-random peer are sampled, and the lower published runnable load wins.
 * Selection and load updates are O(1) and contain no shared random generator.
 *
 * @see ace::core::runner, ace::core::dispatcher, ace::cfg::param
 */

#ifndef ACE_CORE_DISPATCHER_H
#define ACE_CORE_DISPATCHER_H

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <utility>
#include <functional>
#include <thread>
#include <poll.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "ace/core/tools/testing_toolkit.h"
#include "ace/core/tools/macro.h"
#include "ace/core/runner.h"
#include "ace/core/signal.h"
#include "ace/core/config.h"

namespace ace {

    /**
     * @brief Reconfigure the number of runners.
     * @return @c true on success; @c false for zero runners, active work, an
     *         active @c run(), or allocation/thread shutdown failure.
     */
    inline bool reload() noexcept;

    /**
     * @brief Schedule a task for execution.
     * @param new_task Task to schedule.
     * @param rnr      Target runner; @c nullptr for automatic selection.
     */
    inline void schedule(task &&new_task, core::runner* rnr = nullptr);

    /// @brief Execute until the published runnable load reaches quiescence.
    /// @throws std::logic_error during dispatcher teardown or a concurrent @c run().
    /// @throws std::system_error when persistent worker construction fails.
    inline void run();

    /// @brief Check whether all runners are empty (no pending tasks).
    inline bool empty();

    /// @brief Drain the signal pipe, discarding all pending signals.
    inline void reset_signal();

    /// @brief Send an interruption signal to all service routines.
    inline void interrupt();

    /// @brief Send a termination signal to all service routines.
    inline void terminate();

}

namespace ace::core {

    /** @brief Debug-only worker-start injection; access requires an idle dispatcher. */
    struct dispatcher_testing
        : tools::testing_mixin<dispatcher_testing> {
        /**
         * @brief Installs a callback immediately before each worker construction.
         * @param hook Callback receiving the runner index; nullptr disables injection.
         * @warning Test-only; requires external synchronization and no active run.
         * Exceptions simulate thread-construction failure and propagate from run().
         */
        static void set_worker_start_for_testing(void (*hook)(std::size_t)) noexcept {
            _worker_start_hook = hook;
        }

    protected:
        inline static void (*_worker_start_hook)(std::size_t) = nullptr; ///< Cold-start fault injection.
    };

    /**
     * @brief Schedules and drives task execution across multiple runner threads.
     *
     * @details @c dispatcher is the core multi-thread scheduler.  It creates one
     * @c runner per configured thread, launches worker @c jthreads for runners
     * 1..N-1, and runs runner 0 on the calling thread inside @c run().
     *
     * The @c run() call waits for workers to finish their last pulls. Tasks are
     * distributed by bounded load-aware sampling unless explicitly targeted.
     */
    class dispatcher : public dispatcher_testing::debug_tools {

        /**
         * @brief Construct the initial runner set once, without a vector growth path.
         * @details A rejected zero configuration must still leave a main runner.
         * Keep startup out of the accessor used for every scheduled task.
         */
        ACE_NOINLINE dispatcher()
            : _runners([] {
                // Configure storage before any runner allocates its dummy queue node.
                (void)configure_nukes_node_allocator();
                return std::max<std::size_t>(cfg::g_config._runners_amount, 1);
            }()) {
            bind_runners();
        }

        /// @brief Retire all queued owners while every destination queue is still live.
        ~dispatcher() {
            // Destructors may schedule work but must not restart the worker pool.
            _run_active.store(true, std::memory_order_release);
            stop_workers();
            // Releasing a frame can wake waiters or publish cleanup on a runner
            // already visited. Never run user continuations during static teardown.
            bool pending;
            do {
                for (auto& owner : _runners) owner.discard_queued_tasks();
                pending = std::any_of(_runners.begin(), _runners.end(),
                    [](const runner& owner) { return not owner.empty(); });
            } while (pending);
        }

        /**
         * @brief Keep the rotating anchor and random sequence local to each submitter
         * so picking a destination requires no shared generator or lock.
         */
        struct selector_state {
            std::uint64_t _random { 0x9e3779b97f4a7c15ULL }; ///< Per-thread pseudo-random state.
            std::size_t   _cursor {};                            ///< Round-robin tie-breaking anchor.
            std::size_t   _runners {};                           ///< Runner count used to initialize the cursor.
        };

        /**
         * @brief Seed the per-thread selector only on startup or a runner count change.
         * @param state Selector local to the submitting thread.
         * @param runners Configured runner count, at least two for automatic sampling.
         */
        ACE_COLD ACE_NOINLINE static void init_selector(selector_state& state, std::size_t runners) noexcept {
            state._runners = runners;
            state._random ^= static_cast<std::uint64_t>(
                std::hash<std::thread::id> {}(std::this_thread::get_id()));
            if (state._random == 0)
                state._random = 0x9e3779b97f4a7c15ULL;
            state._cursor = static_cast<std::size_t>(state._random % runners);
        }

        static thread_local selector_state _selector_state; ///< Contention-free automatic-selection state.

        ACE_CACHE_LINE(0)

        std::vector<runner>        _runners             { };  ///< Per-thread runners (index == thread id).
        std::vector<std::jthread>  _workers             { };  ///< Persistent workers for runners 1..N-1.
        std::atomic_bool           _execution_enabled   { false }; ///< Admit workers only after successful startup.

        ACE_CACHE_LINE(1)

        /// @brief Keep frequent activity updates from invalidating the worker gate and runner table on handoffs.
        alignas(ACE_CACHE_LINE_SIZE) std::atomic<std::uint64_t> _activity_epoch {};
        std::atomic_bool _run_active { false }; ///< Exclude reentry during run and final shutdown.

        ACE_CACHE_LINE(2)

        sig_pipe_t _sig_pipe{};  ///< Signal pipe shared with all service routines.

        /**
         * @brief Shorten the requested sleep to the nearest service deadline.
         * @param rounds Consecutive polling rounds, updated in place.
         * @param local Current runner with at least one queued polling service.
         * @details A lone clock can be interrupted by new work. A private futex
         * avoids programming the kernel timer for intermediate waits. Reserve
         * the precise timer for the final approach to the deadline. Other polling
         * services back off only across rounds without I/O completions.
         * A failed kernel timer falls back to the same bounded sleep. Actual
         * wakeup time also depends on operating system scheduling.
         */
        static void polling_backoff(std::uint32_t& rounds, runner& local) noexcept;

        /**
         * @brief Give a counted insertion a bounded chance to reach the queue before yielding.
         * @param local Runner owned by this thread.
         * @param rounds Consecutive misses or service polls since the last task.
         * @details A publisher reserves load before linking its node. Yielding on
         * the first empty read can deschedule the receiver during a short handoff.
         * Oversubscribed pools yield immediately to leave CPU time for the producer.
         */
        static ACE_NOINLINE void run_round(runner& local, std::uint32_t& rounds) noexcept {
            // A hint belongs to the service round that produced it, even
            // after shutdown or when another runner takes over this thread.
            detail::poll_until = std::chrono::steady_clock::time_point::max();
            const bool progressed = local.run();
            if (local.is_polling()) polling_backoff(rounds, local);
            else if (progressed) rounds = 0;
            else if (local._waiting.spins == 0 or rounds >= 7) std::this_thread::yield();
            else ++rounds;
        }

        /**
         * @brief Worker thread entry — runs @c run_round() until stop is requested.
         * @param stoken    Stop token for thread shutdown.
         * @param worker_id Zero-based index of the worker's runner.
         */
        void worker_tf(const std::stop_token &stoken, std::size_t worker_id) noexcept;

        /**
         * @brief Bind new runners to the dispatcher and configure their idle waits.
         * @details Only a pool with multiple runners needs an activity epoch
         * to detect migration across an idle scan. A single runner still owns
         * its wake sequence and interrupts timer waits on external publication.
         * Disable active waiting when runners outnumber CPUs allowed
         * by the calling thread's affinity. If the affinity query fails, keep
         * the default budget. Later affinity changes do not reconfigure workers.
         */
        void bind_runners() noexcept;

        /**
         * @brief Let workers process queued work after startup or a failed idle check.
         * @details Open the gate before sampling the loads. In the sequentially
         * consistent order, a zero-to-one transition either precedes that scan
         * or wakes the worker itself after the gate opens.
         */
        void open_rounds() noexcept {
            _execution_enabled.store(true, std::memory_order_seq_cst);
            for (std::size_t runner_id = 1; runner_id < _runners.size(); ++runner_id) {
                auto& local = _runners[runner_id];
                if (local._runnable_load.load(std::memory_order_seq_cst) != 0)
                    local.notify_worker();
            }
        }

        /**
         * @brief Stop further pulls before accepting an idle snapshot.
         * @param observed Activity epoch sampled before the first load scan.
         * @return True if the dispatcher may return. Otherwise reopen it to
         * service work published or migrated during the attempted close.
         * @details Zero load can precede the end of a worker's pull loop. The
         * gate store and the admission check pair with the worker's store and
         * gate check. Either we observe its admission or it observes the closed
         * gate. Never wait for user work while other workers cannot enter.
         */
        bool close_rounds(std::uint64_t observed) noexcept {
            _execution_enabled.store(false, std::memory_order_seq_cst);
            for (const auto& owner : _runners) {
                while (owner._waiting.in_round.load(std::memory_order_seq_cst)) {
                    if (not owner.quiescent() or _activity_epoch.load(std::memory_order_acquire) != observed)
                        return false;
                    std::this_thread::yield();
                }
                if (not owner.quiescent()) return false;
            }
            return _activity_epoch.load(std::memory_order_acquire) == observed;
        }

        /// @brief Creates persistent workers with rollback on thread-construction failure.
        void ensure_workers();

        /**
         * @brief Wake every constructed worker after requesting stop and before joining it.
         * @details Startup rollback can leave only a prefix of the worker set.
         * Worker zero serves runner one. Runner zero belongs to the caller.
         */
        void stop_workers() noexcept;

        /**
         * @brief Samples two runners and selects the lower published load.
         * @return Selected runner index.
         */
        [[nodiscard]] std::size_t select_runner() noexcept;

        /**
         * @brief Initialize the node allocator before creating the shared dispatcher queues.
         * @return Reference to the unique dispatcher instance.
         */
        static dispatcher &get_instance() {
            static dispatcher instance;
            return instance;
        }

    public:

        /**
         * @brief Expose the common signal pipe so all services observe the same stop requests.
         * @return Reference to the shared signal pipe.
         */
        static sig_pipe_t &get_sig_pipe() {
            return get_instance()._sig_pipe;
        }

        /**
         * @brief Select the current runner or the calling thread's pre-run target.
         * @return Active runner, or runner zero for work scheduled before run().
         * @warning Pre-run thread-local services require run() on the same thread.
         */
        static runner* local_service_runner() {
            if (auto* active = runner::get().as<runner>()) return active;
            return &get_instance()._runners.front();
        }

        friend inline bool ace::reload() noexcept;

        friend inline void ace::schedule(task &&new_task, core::runner*);

        friend inline void ace::run();

        friend inline bool ace::empty();

        friend inline void ace::reset_signal();

        friend inline void ace::interrupt();

        friend inline void ace::terminate();

        /// @brief Copying a dispatcher is forbidden (singleton).
        dispatcher(const dispatcher &) = delete;

        /// @brief Moving a dispatcher is forbidden (singleton).
        dispatcher(dispatcher &&) = delete;

        /// @brief Copy assignment is forbidden (singleton).
        dispatcher &operator=(const dispatcher &) = delete;

        /// @brief Move assignment is forbidden (singleton).
        dispatcher &operator=(dispatcher &&) = delete;
    };

} // end namespace ace::core

inline thread_local ace::core::dispatcher::selector_state
    ace::core::dispatcher::_selector_state {};

inline void ace::core::dispatcher::polling_backoff(std::uint32_t& rounds, runner& local) noexcept {
    using clock = std::chrono::steady_clock;
    const auto until = std::exchange(detail::poll_until, clock::time_point::max());
    // Count services on the owner thread. A producer can increase load()
    // between is_polling() and this point without changing the service queue.
    const bool lone_clock = until != clock::time_point::max()
        and local._service_pool.inspect_head()->_next == nullptr;
    // A continuation can finish one read and submit the next in the same
    // round. Empty task queues at that point do not imply an idle device.
    if (local._waiting.io_progress and not lone_clock) {
        rounds = 0;
        return;
    }
    if (not lone_clock and rounds < 16) {
        ++rounds;
        std::this_thread::yield();
        return;
    }
    // A lone clock has an explicit deadline and can be interrupted by work.
    // It can sleep straight to that deadline within the normal 1024 us cap.
    const auto shift = lone_clock ? 10u : std::min<std::uint32_t>(rounds - 16, 10);
    const auto delay = std::chrono::microseconds { std::uint32_t {1} << shift };
    if (rounds < 26)
        ++rounds;
    if (until == clock::time_point::max()) {
        std::this_thread::sleep_for(delay);
        return;
    }

    const auto remaining = until - clock::now();
    const auto left = std::min<clock::duration>(delay, remaining);
    if (left <= clock::duration::zero()) return;

    using state = runner::wait_state;
    auto& wait = local._waiting;
    // Leave half a backoff interval for the precise wait. Futex timeouts inherit
    // thread slack, which user code may change between polls. Query the full
    // kernel value and keep the descriptor path for errors or larger slack.
    // Registration precedes the load check, just as on the descriptor path.
    if (lone_clock and remaining >= delay + delay / 2
        and static_cast<unsigned long>(::syscall(SYS_prctl, PR_GET_TIMERSLACK, 0, 0, 0, 0))
            <= static_cast<unsigned long>(delay.count() * 500)) {
        const timespec limit{0, static_cast<long>(delay.count() * 1000)};
        wait.alarm.store(state::waiting, std::memory_order_seq_cst);
        const bool idle = local._runnable_load.load(std::memory_order_seq_cst) == 1;
        const auto result = idle ? ::syscall(SYS_futex, &wait.alarm, FUTEX_WAIT_PRIVATE,
                                             state::waiting, &limit, nullptr, 0) : 0;
        wait.alarm.store(state::idle, std::memory_order_seq_cst);
        if (result == 0 or errno == EAGAIN or errno == EINTR or errno == ETIMEDOUT) return;
        // A platform that rejects private waits can still use the descriptor.
    }
    // A monotonic timerfd avoids coalescing short sleeps with unrelated
    // timers. Never change the caller's thread-wide timer slack.
    if (wait.timer < 0)
        wait.timer = ::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(left).count();
    const itimerspec request{{}, {0, static_cast<long>(ns)}};
    if (wait.timer >= 0 and ::timerfd_settime(wait.timer, 0, &request, nullptr) == 0) {
        // Rearming clears prior expirations. Bound the poll itself as well,
        // so an interrupted or externally disturbed wait cannot stall a runner.
        pollfd event{wait.timer, POLLIN, 0};
        if (lone_clock) wait.alarm.store(wait.timer, std::memory_order_seq_cst);
        // Pair with acquire_runnable(), including the gap between counting
        // an external task and publishing its node to the insertion queue.
        const bool idle = not lone_clock or local._runnable_load.load(std::memory_order_seq_cst) == 1;
        const int result = idle ? ::ppoll(&event, 1, &request.it_value, nullptr) : 0;
        if (lone_clock) wait.alarm.store(state::idle, std::memory_order_seq_cst);
        if (result == 0 or (result > 0 and (event.revents & POLLIN) != 0)
            or (result < 0 and errno == EINTR)) return;
    }
    std::this_thread::sleep_for(std::min<clock::duration>(left, until - clock::now()));
}

inline void ace::core::dispatcher::bind_runners() noexcept {
    // Sample affinity only when creating the runner set. Spinning on a busy
    // CPU can delay the very producer that should wake this runner.
    cpu_set_t cpus;
    const bool oversubscribed = sched_getaffinity(0, sizeof(cpus), &cpus) == 0
        and _runners.size() > static_cast<std::size_t>(CPU_COUNT(&cpus));
    for (auto& runner : _runners) {
        if (oversubscribed) runner._waiting.spins = 0;
        if (_runners.size() > 1) {
            runner.bind_activity_epoch(&_activity_epoch);
            runner._waiting.shared_epoch = true;
        }
    }
}

inline void ace::core::dispatcher::stop_workers() noexcept {
    _execution_enabled.store(false, std::memory_order_release);
    for (std::size_t i = 0; i < _workers.size(); ++i) {
        _workers[i].request_stop();
        _runners[i + 1].notify_worker();
    }
    _workers.clear();
}

inline void ace::core::dispatcher::ensure_workers() {
    const std::size_t required = _runners.size() - 1;
    if (_workers.size() == required)
        return;

    stop_workers();
    try {
        _workers.reserve(required);
        for (std::size_t runner_id = 1; runner_id < _runners.size(); ++runner_id) {
            [runner_id]<typename toolkit_t = dispatcher_testing::debug_tools> {
                if constexpr (is_debug) {
                    if (toolkit_t::_worker_start_hook)
                        toolkit_t::_worker_start_hook(runner_id);
                }
            }();
            _workers.emplace_back([this, runner_id](const std::stop_token& stop) {
                worker_tf(stop, runner_id);
            });
        }
    } catch (...) {
        stop_workers();
        throw;
    }
}

inline void ace::core::dispatcher::worker_tf(
    const std::stop_token& stoken,
    const std::size_t worker_id) noexcept
{
    runner& local_runner = _runners[worker_id];
    std::uint32_t polling_rounds = 0;

    while (not stoken.stop_requested()) {
        const std::uint64_t observed = local_runner.wake_epoch();
        if (not _execution_enabled.load(std::memory_order_seq_cst) or local_runner.load() == 0) {
            if (not stoken.stop_requested())
                local_runner.wait_for_work(observed);
            polling_rounds = 0;
            continue;
        }

        // Claim the whole busy period, then recheck the gate before touching
        // a queue. The earlier check could have raced with close_rounds().
        auto& in_round = local_runner._waiting.in_round;
        in_round.store(true, std::memory_order_seq_cst);
        while (_execution_enabled.load(std::memory_order_seq_cst) and local_runner.load() != 0)
            run_round(local_runner, polling_rounds);
        in_round.store(false, std::memory_order_release);
    }
}

ACE_INLINE std::size_t ace::core::dispatcher::select_runner() noexcept {
    const std::size_t runners = _runners.size();
    selector_state& state = _selector_state;
    if (state._runners != runners) [[unlikely]]
        init_selector(state, runners);

    const std::size_t first = state._cursor;
    if (++state._cursor == runners)
        state._cursor = 0;

    state._random ^= state._random << 13;
    state._random ^= state._random >> 7;
    state._random ^= state._random << 17;
    // Map a 64-bit sample into [0, runners - 1) without a variable division.
    // Adding one keeps the peer distinct from the rotating first choice.
#if defined(__SIZEOF_INT128__)
    const auto product = static_cast<__uint128_t>(state._random) * (runners - 1);
    const std::size_t offset = 1 + static_cast<std::size_t>(product >> 64);
#else
    const std::size_t offset = 1 + static_cast<std::size_t>(state._random % (runners - 1));
#endif
    std::size_t second = first + offset;
    if (second >= runners)
        second -= runners;

    const std::size_t first_load = _runners[first].load();
    const std::size_t second_load = _runners[second].load();
    return first_load <= second_load ? first : second;
}

namespace ace {

    /**
     * @brief Check whether all runners are empty (no pending tasks).
     * @return @c true if empty, @c false otherwise.
     */
    [[nodiscard]] inline bool empty() {
        const auto& self = core::dispatcher::get_instance();
        for (const auto& runner : self._runners) {
            if (not runner.quiescent())
                return false;
        }
        return true;
    };

    /**
     * @brief Reload the balancer configuration.
     * @details Changing runner count requires idle queues and no retained
     * or external operations. Serialize configuration changes with external scheduling.
     * @return @c true on success, @c false if the requested configuration cannot be applied.
     */
    inline bool reload() noexcept {
        try {
            auto& self = core::dispatcher::get_instance();
            const std::size_t candidate = cfg::g_config._runners_amount;
            if (candidate == 0)
                return false;
            if (candidate == self._runners.size())
                return true;
            if (self._run_active.load(std::memory_order_acquire)) return false;

            // Check pins before runnable work. A waking external operation publishes
            // its node before dropping the pin on the original runner.
            for (const auto& runner : self._runners) {
                if (runner._retained_operations != 0) return false;
                if (runner._external_registrations.load(std::memory_order_acquire) != 0) return false;
            }
            if (not empty()) return false;
            std::vector<core::runner> new_runners(candidate);
            self.stop_workers();
            self._runners.swap(new_runners);
            self.bind_runners();
            return true;
        } catch (...) {
            return false;
        }
    }

    /**
     * @brief Schedule a task for execution.
     * @details Automatic selection samples two runners in O(1); an explicit
     * target bypasses balancing and disables roaming.
     * @throws std::invalid_argument if the task is empty or complete.
     * @throws std::bad_alloc when task-node publication cannot allocate storage.
     */
    inline void schedule(task &&new_task, core::runner *rnr) {
        if (not new_task.is_exist()) throw std::invalid_argument("cannot schedule an idle task");
        auto& self = core::dispatcher::get_instance();
        if (not rnr) {
            if (self._runners.size() == 1) {
                self._runners[0].attach(std::forward<task>(new_task));
                return;
            }
            self._runners[self.select_runner()].attach(std::move(new_task));
        } else {
            new_task._coroutine.promise()._flags.roaming = false;
            rnr->attach(std::forward<task>(new_task));
        }
    }

    /**
     * @brief Execute all scheduled tasks — blocks until the queue is empty.
     * @details Launches worker threads for runners 1..N-1, runs runner 0
     * on the calling thread, and polls until all runners report no tasks in a
     * stable activity snapshot. With a single runner its acquire load alone
     * defines that snapshot, since no other runner can transfer a task to it.
     * Wait for previous worker pulls to end so a
     * submission after return cannot run before the next call. Workers start
     * executing only after all threads have been constructed. A startup
     * exception leaves scheduled tasks untouched, so the caller can retry run().
     * @throws std::logic_error if already running or shutting down.
     * @throws std::system_error on worker construction failure.
     * @throws std::bad_alloc on worker storage allocation failure.
     */
    inline void run() {
        auto& self = core::dispatcher::get_instance();
        bool expected = false;
        if (not self._run_active.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel))
            throw std::logic_error { "ace::run() is already active" };

        std::uint32_t polling_rounds = 0;
        if (self._runners.size() == 1) {
            auto& main_runner = self._runners.front();
            while (not main_runner.quiescent())
                core::dispatcher::run_round(main_runner, polling_rounds);
            self._run_active.store(false, std::memory_order_release);
            return;
        }

        try {
            self.ensure_workers();
        } catch (...) {
            self._run_active.store(false, std::memory_order_release);
            throw;
        }

        self.open_rounds();

        while (true) {
            auto& main_runner = self._runners[0];
            if (not main_runner.quiescent()) {
                core::dispatcher::run_round(main_runner, polling_rounds);
                continue;
            }

            const auto observed = self._activity_epoch.load(std::memory_order_acquire);
            if (empty()) {
                // A runnable node may migrate from a runner not yet visited by
                // empty() to one already visited. Accept the O(N) snapshot only
                // if no 0->1 or 1->0 transition occurred during the scan.
                if (self._activity_epoch.load(std::memory_order_acquire) != observed)
                    continue;
                if (self.close_rounds(observed)) break;
                self.open_rounds();
                continue;
            }
            if (main_runner.quiescent())
                core::detail::wait_for_epoch(self._activity_epoch, observed,
                                             core::detail::activity_waiters, main_runner._waiting.spins);
        }

        self._run_active.store(false, std::memory_order_release);
    }

    /**
     * @brief Drain the signal pipe, discarding all pending signals.
     */
    inline void reset_signal() {
        std::unique_ptr<core::signal_handler> sgl;
        while (core::dispatcher::get_sig_pipe().pop(sgl))
            sgl.reset();
    }

    /**
     * @brief Send an interruption signal to all service routines.
     */
    inline void interrupt() {
        core::dispatcher::get_sig_pipe().push(ace::core::make_signal(ace::core::interruption_signal{}));
    }

    /**
     * @brief Send a termination signal to all service routines.
     */
    inline void terminate() {
        core::dispatcher::get_sig_pipe().push(ace::core::make_signal(ace::core::termination_signal{}));
    }

} // end namespace ace

#endif // ACE_CORE_DISPATCHER_H
