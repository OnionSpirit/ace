/**
 * @file clock.h
 * @brief Hierarchical time wheel and clock service for O(1) amortized timer management.
 *
 * @details The clock module provides:
 *
 *  - <b>@c time_slot</b> — a single slot holding all timers expiring at the
 *    same tick.  Supports batched expiry.
 *  - <b>@c time_wheel</b> — a single level of the hierarchical wheel
 *    (@c slot_count slots per wheel).  Timers of the coarser (upper) wheels
 *    cascade down into finer (lower) ones as the hand wraps around.
 *  - <b>@c hierarchical_time_wheel</b> — the full hierarchical time wheel.
 *    Selects the appropriate level by timer duration (logarithmic wheel
 *    selection).  The default configuration uses 1ms ticks and 256-slot
 *    wheels, supporting timers up to the int64 millisecond range
 *    (~292 million years).
 *  - <b>@c clock</b> — a thread-local service that owns a
 *    @c hierarchical_time_wheel and calls @c advance() on each @c ping() to
 *    expire timers.
 *
 * ### How timeouts work
 *
 * 1. @c co_await timeout(500ms) creates a @c timeout future.
 * 2. @c await_suspend() installs a @c timeout_router.
 * 3. The runner calls @c router.redirect(node) → @c clock::subscribe(node, 500ms).
 * 4. @c hierarchical_time_wheel::subscribe() samples monotonic time, computes
 *    a rounded-up absolute deadline and inserts the timer directly into a wheel.
 * 5. When 500ms elapses, @c clock::ping() → @c hierarchical_time_wheel::advance()
 *    pops the timer and calls @c runner::reattach().
 *
 * @htmlonly <div class="mermaid">graph LR; Timeout["timeout(dur)"]-->Router["timeout_router"]; Router-->Subscribe["clock::subscribe"]; Subscribe-->Wheel["hierarchical_time_wheel"]; Wheel-->Slot["time_slot"]; clock_ping["clock::ping()"]-->Advance["wheel::advance"]; Advance-->Reattach["runner::reattach"];</div> @endhtmlonly
 *
 * @see ace::futures::timeout, ace::core::traits::service_traits
 */
#ifndef ACE_SERVICES_CLOCK_H
#define ACE_SERVICES_CLOCK_H
#include <bit>
#include <chrono>
#include <cstdint>
#include <limits>
#include <stdexcept>

#include "ace/core/tools/testing_toolkit.h"
#include "ace/core/async.h"
#include "ace/core/traits/service.h"
#include "ace/core/tools/queue.h"

namespace ace::services {

    /** @brief Debug-only wheel-construction fault injection, isolated per thread. */
    struct hierarchical_time_wheel_testing
        : core::tools::testing_mixin<hierarchical_time_wheel_testing> {
        /**
         * @brief Installs a current-thread callback before wheel storage allocation.
         * @param hook Receives zero before level storage, then the one-based level
         * index before allocating that level's slots; nullptr disables injection.
         * @warning Test-only. Exceptions simulate constructor allocation failure.
         */
        static void set_initialization_for_testing(void (*hook)(std::size_t)) noexcept {
            _initialization_hook = hook;
        }

    protected:
        inline static thread_local void (*_initialization_hook)(std::size_t) = nullptr; ///< Constructor fault injection.
    };

    /// @brief Timepoint type of the wheel — millisecond-precision steady clock.
    using timepoint_t = decltype(
        std::chrono::time_point_cast<std::chrono::milliseconds, std::chrono::steady_clock, std::chrono::nanoseconds>(
            std::chrono::steady_clock::now()
        )
    );

    /// @brief Duration type of the wheel — milliseconds.
    using duration_t = decltype(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::duration()
        )
    );

    /// @brief Precise monotonic timestamp used to derive millisecond wheel deadlines.
    using precise_timepoint_t = std::chrono::steady_clock::time_point;

    /// @brief Floors a precise timestamp to the wheel's millisecond timeline.
    inline timepoint_t floor_to_tick(const precise_timepoint_t timestamp) {
        return std::chrono::time_point_cast<std::chrono::milliseconds>(timestamp);
    }

    /// @brief Rounds a precise timestamp up so a relative timer cannot expire early.
    inline timepoint_t ceil_to_tick(const precise_timepoint_t timestamp) {
        return std::chrono::ceil<std::chrono::milliseconds>(timestamp);
    }

    /**
     * @brief A stored timer — holds a task and its absolute expiry time.
     *
     * @details @c _expires is an absolute monotonic deadline at millisecond
     * precision. Keeping the deadline (instead of the original
     * relative duration) lets every cascade recompute the exact remaining time,
     * independent of the insertion phase and of wheel stalls.
     */
    struct timer_record {
        timepoint_t _expires {}; ///< Absolute monotonic expiry time.
        omni_node _context {};   ///< Task node to wake on expiry.

        /// @brief Create an unbound timer record for later deadline assignment.
        timer_record() = default;

        /// @brief Keep each timer associated with one queue record.
        timer_record(const timer_record&) = delete;

        /// @brief Prevent duplicating queued timer ownership.
        timer_record& operator=(const timer_record&) = delete;

        /**
         * @brief Carry the task reference and deadline into a replacement timer record.
         * @param other Source record to move from.
         */
        timer_record(timer_record&& other) noexcept {
            _expires = other._expires;
            _context = other._context;
        }

        /**
         * @brief Replace the stored task reference and deadline during record transfer.
         * @param other Source record to move from.
         * @return Reference to this record.
         */
        timer_record& operator=(timer_record&& other) noexcept {
            _expires = other._expires;
            _context = other._context;
            return *this;
        }

        /**
         * @brief Constructs a record bound to a task and a deadline.
         * @param node    Task node to wake.
         * @param expires Absolute expiry time.
         */
        timer_record(const omni_node node, const timepoint_t expires)
            : _expires(expires)
            , _context(node) {}

        /// @brief Thread-local slab pool for timer records.
        static thread_local core::tools::slab_mempool<timer_record> _timer_mempool;
    };

    using timer_node = core::tools::q_node<timer_record>;

    /**
     * @brief Group timers mapped to one wheel position for bounded expiry processing.
     */
    struct time_slot {

        /// @brief Create a slot ready to collect timers for one wheel position.
        time_slot() = default;

        /// @brief Keep a slot's linked timer nodes in one queue.
        time_slot(const time_slot&) = delete;

        /// @brief Prevent duplicating queued timer ownership.
        time_slot& operator=(const time_slot&) = delete;

        /**
         * @brief Expires the passed timer, returning it to the scheduler.
         * @param [in] record Timer record to expire
         * @warning May cause cross-runner roaming in future updates
         */
        static void expire_record(timer_record&& record) {
            core::runner::reattach(record._context);
        }

        /**
         * @brief Expires not more than @p max_count stored timers.
         * @param max_count Max allowed expirations.
         * @return Amount of expired timers.
         */
        int expire_up_to(const int max_count) {

            int expired = 0;

            while (not _timers.empty() and expired < max_count) {
                expire_record(std::forward<timer_record>(_timers.dequeue()));
                ++expired;
            }
            return expired;
        }

        /**
         * @brief Expires all stored timers
         */
        void expire_all() {
            while (not _timers.empty())
                expire_record(std::forward<timer_record>(_timers.dequeue()));
        }

        /**
         * @return Whether the slot holds no timers
         */
        [[nodiscard]] bool empty() const { return _timers.empty(); }

        core::tools::queue<timer_record> _timers { timer_record::_timer_mempool }; ///< Queue of stored timers
    };

    struct hierarchical_time_wheel;

    /**
     * @brief A single level of the hierarchical time wheel.
     *
     * @details Each wheel contains @c _slot_count slots (power of 2, default 256).
     * When the hand wraps around, timers of the upper (coarser) wheel cascade
     * down into this one via @c cascade_slot().  An upper wheel pointer
     * (@c _upper_time_wheel) links the levels together.
     */
    struct time_wheel {

    private:
        friend struct hierarchical_time_wheel;

        /**
         * @brief Converts a constructor tick to a positive, representable millisecond duration.
         * @tparam rep_t Duration representation type.
         * @tparam period_t Duration period type.
         * @param tick_duration Requested tick, truncated to whole milliseconds.
         * @return Tick duration of at least one millisecond.
         * @throws std::invalid_argument if the tick is too small, non-finite or out of range.
         */
        template <typename rep_t, typename period_t>
        static duration_t checked_tick_duration(
            const std::chrono::duration<rep_t, period_t> tick_duration) {
            const auto milliseconds =
                std::chrono::duration<long double, duration_t::period>(tick_duration).count();
            // Convert in floating point first: duration_cast can overflow its
            // integral intermediate before an invalid input can be rejected.
            const auto upper_bound = -static_cast<long double>(duration_t::min().count());
            if (not (milliseconds >= 1.0L) or milliseconds >= upper_bound)
                throw std::invalid_argument("wheel tick must be representable as positive milliseconds");
            return duration_t(static_cast<duration_t::rep>(milliseconds));
        }

        /**
         * @brief Rounds a valid constructor slot count up to a power of two.
         * @param slot_count Requested slot count, at least two.
         * @return Representable power-of-two slot count.
         * @throws std::invalid_argument if the count is too small or rounding would overflow.
         */
        static std::size_t checked_slot_count(const std::size_t slot_count) {
            constexpr auto highest_power = std::size_t {1}
                << (std::numeric_limits<std::size_t>::digits - 1);
            if (slot_count < 2 or slot_count > highest_power)
                throw std::invalid_argument("wheel slot count must round to a representable power of two >= 2");
            return std::bit_ceil(slot_count);
        }

    public:

        ACE_CACHE_LINE(0)

        const std::size_t   _slot_count;         ///< Number of slots (power of two, at least two).
        const duration_t    _tick_duration;      ///< Duration covered by one hand step.
        std::vector<time_slot> _slots;           ///< The slots themselves.
        int*                _release_budget_ptr; ///< Shared release budget for this advance.
        std::size_t         _hand {0};           ///< Current hand position.

        ACE_CACHE_LINE(1)

        time_wheel*              _upper_time_wheel;       ///< Coarser wheel above this one.
        hierarchical_time_wheel* _hierarchical;           ///< Owning hierarchical wheel.

        /// @brief Require tick and slot geometry before any timer can be indexed.
        time_wheel() = delete;

        /**
         * @brief Allocate a wheel level with the requested tick and slot geometry.
         * @tparam rep_t     Duration representation type.
         * @tparam period_t  Duration period type.
         * @param tick_duration    Duration of one hand step, truncated to whole milliseconds (at least 1ms).
         * @param slot_count       Number of slots, at least two (rounded up to a power of two).
         * @param release_budget_ptr Shared budget pointer (points into the owning wheel).
         * @param hierarchical     Owning hierarchical wheel.
         * @param upper_time_wheel Coarser wheel; @c nullptr for the top level.
         * @throws std::invalid_argument if the tick is non-finite, below 1ms or out of range,
         * or if slot_count is below two or cannot round to a representable power of two.
         * @throws std::bad_alloc if slot storage cannot be allocated.
         */
        template <typename rep_t, typename period_t>
        explicit time_wheel(const std::chrono::duration<rep_t, period_t> tick_duration,
                            const std::size_t slot_count,
                            int* release_budget_ptr,
                            hierarchical_time_wheel* hierarchical,
                            time_wheel* upper_time_wheel = nullptr)
            : _slot_count(checked_slot_count(slot_count))
            , _tick_duration(checked_tick_duration(tick_duration))
            , _slots(_slot_count)
            , _release_budget_ptr(release_budget_ptr)
            , _upper_time_wheel(upper_time_wheel)
            , _hierarchical(hierarchical)
            {};

        /**
         * @brief Inserts a new timer into the slot selected by an explicit hand offset.
         * @param [in] node Context to await
         * @param [in] expires Absolute expiry of the timer (release-bound scale)
         * @param [in] hand_offset Slot offset relative to the current hand
         * @throws std::bad_alloc on insertion failure; no timer is counted or owned.
         * @return Inserted node ptr
         */
        timer_node* insert(omni_node node, const timepoint_t expires, const std::size_t hand_offset) {
            const auto slot = (_hand + hand_offset) % _slot_count;
            return _slots.at(slot)._timers.enqueue(std::forward<timer_record>({node, expires}));
        }

        /**
         * @brief Re-inserts an existing timer node into the slot selected by an explicit hand offset.
         * @param [in] node Timer node to re-insert
         * @param [in] hand_offset Slot offset relative to the current hand
         * @return Inserted node ptr
         */
        timer_node* insert(timer_node&& node, const std::size_t hand_offset) {
            const auto slot = (_hand + hand_offset) % _slot_count;
            return _slots.at(slot)._timers.enqueue(std::forward<timer_node>(node));
        }

        /**
         * @brief Expires all slots pointed to by the hand on its way to completing the specified number of steps (ticks).
         * @warning Has two side effects:
         * 1 - Dependent on the current position of the hand;
         * 2 - Constrained by the shared release budget.
         * The budget represents the number of expirations allowed per ping
         * and can prevent the hand from passing.
         * @param [in] ticks — The number of ticks passed. Also, the target number of hand steps.
         * @return The number of completed hand steps.
         */
        std::size_t advance_hand(const std::size_t ticks) {

            std::size_t hand_offset = 0;

            while (hand_offset < ticks and *_release_budget_ptr > 0) {
                const auto slot = (_hand + hand_offset) % _slot_count;
                *_release_budget_ptr -= _slots[slot].expire_up_to(*_release_budget_ptr);

                if (not _slots[slot].empty()) [[unlikely]]
                    break;

                cascade_on_wrap(hand_offset, hand_offset);
                ++hand_offset;
            }
            _hand += hand_offset;
            return hand_offset;
        }

        /**
         * @brief Expires all slots inside the passed @b interval, i.e. the time duration from @b past to @b now
         * @param interval A time interval that is treated as passed
         * @return The number of completed hand steps.
         */
        std::size_t advance(const duration_t& interval) {
            return advance_hand(interval / _tick_duration);
        }

        // NOTE: Pumps time from the upper wheel by ticking its hand if the current wheel finished its round
        // NOTE: release_progress is the amount of base ticks the advance loop has already
        // NOTE: moved in the current advance() call — needed by cascades to compute the
        // NOTE: exact remaining time from the timer's absolute deadline.
        /**
         * @brief Cascades from the upper wheel when this wheel's hand wraps.
         * @param offset          Hand offset to test the wrap condition.
         * @param release_progress Base ticks already advanced in the current call.
         */
        void cascade_on_wrap(const std::size_t offset = 0, const std::size_t release_progress = 0) {
            if ((_hand + offset) % _slot_count == 0 and _upper_time_wheel)
                _upper_time_wheel->cascade_slot(this, release_progress);
        }

        /**
         * @brief Moves all timers of the current upper slot down to a lower wheel.
         * @param lower_wheel     The wheel to cascade into.
         * @param release_progress Base ticks already advanced in the current call.
         */
        void cascade_slot(time_wheel* lower_wheel, const std::size_t release_progress);
    };

    /**
     * @brief Hierarchical multi-level time wheel with O(1) amortized insert and advance.
     *
     * @details Composed of multiple @c time_wheel instances arranged in increasing
     * tick duration.  Timers are placed into the level that best matches their
     * duration (logarithmic wheel selection).  Each call to @c advance() moves
     * the finest wheel's hand by the number of ticks that have passed since the
     * last advance.
     *
     * The default configuration uses 1ms ticks and 256-slot wheels, supporting
     * timers up to the int64 millisecond range (~292 million years).
     */
    struct hierarchical_time_wheel : public hierarchical_time_wheel_testing::debug_tools {

    private:

        ACE_CACHE_LINE(0)

        std::vector<time_wheel> _time_wheels;                 ///< Wheel levels, finest first.
        timepoint_t             _current_ts;                  ///< Last observed time.
        timepoint_t             _release_bound;               ///< Logical wheel cursor, no later than observed time.
        const duration_t        _tick_duration;               ///< Duration of one finest tick.
        const std::size_t       _slot_count;                  ///< Number of slots per wheel.
        int                     _release_budget { };          ///< Remaining expirations for this ping.
        int                     _release_limit  { 1024 };     ///< Max expirations per ping.

        ACE_CACHE_LINE(1)

        std::size_t             _timer_count         { 0 };   ///< Number of timers currently subscribed.
        bool                    _stopped            { false };///< Whether the wheel is empty and idle.


        /**
         * @brief Find the binary scale used to place a duration into wheel levels.
         * @param x Input value.
         * @return The exponent of the largest power of two not exceeding @c x.
         * @throws std::runtime_error when @c x is zero.
         */
        static std::size_t fast_log2(std::size_t x) {

            if (x == 0) [[unlikely]]
                throw std::runtime_error("can't calculate <log> from 0");

            return 63 - std::countl_zero(x);
        }

        // NOTE: Base replaces with the less power of 2
        /**
         * @brief Map a duration scale to levels spaced by a power-of-two slot count.
         * @param x    Input value.
         * @param base Logarithm base (must be a power of two).
         * @return Floor of @c log_base(x).
         */
        static std::size_t fast_log(std::size_t x, std::size_t base = 2) {
            return (fast_log2(x) / fast_log2(base));
        }

        /**
         * @brief Selects wheel level depending on required duration
         * @param [in] duration Required wait time interval
         * @return Wheel level index
         */
        [[nodiscard]] std::optional<std::size_t> select_time_wheel(const duration_t duration) const {

            if (duration.count() == 0) [[unlikely]]
                return std::nullopt;

            if (duration < _tick_duration) [[unlikely]]
                return 0;

            const std::size_t duration_ticks = duration / _tick_duration;
            auto level = fast_log(duration_ticks, _slot_count);
            // NOTE: Clamp to the actual wheel range (the top wheel's round fits int64)
            return std::min(level, _time_wheels.size() - 1);
        }

        /**
         * @brief Position of the wheels below @b wheel_index expressed in time, i.e. how
         * much of the current round of wheel @b wheel_index has already elapsed.
         *
         * @details O(1): every lower wheel's hand position is derived from the finest
         * wheel's hand, so the combined phase equals the finest hand modulo the
         * target wheel's tick.
         * @param [in] wheel_index Target wheel index
         * @return Elapsed part of the target wheel's round
         */
        [[nodiscard]] duration_t lower_wheel_phase(const std::size_t wheel_index) const {
            const auto base_tick = _time_wheels[0]._tick_duration.count();
            const auto ticks_per_tick = _time_wheels[wheel_index]._tick_duration.count() / base_tick;
            return duration_t(static_cast<long>(_time_wheels[0]._hand % ticks_per_tick) * base_tick);
        }

        /**
         * @brief Measure elapsed time not yet consumed by wheel advancement.
         * @return Passed time interval
         */
        [[nodiscard]] duration_t elapsed() const {
            return _current_ts.time_since_epoch() - _release_bound.time_since_epoch();
        }

        /**
         * @brief Record consumed wheel time so later advancement does not expire it twice.
         * @param [in] interval Passed time interval to increase released bound timestamp
         */
        void advance_release_bound(duration_t interval) {
            _release_bound += interval;
        }

        /**
         * @brief Inserts a task according to an already computed absolute deadline.
         * @param node Task node to wake.
         * @param expires Absolute monotonic deadline.
         * @return Inserted timer node used for cancellation.
         */
        timer_node* insert_timer(const omni_node node, const timepoint_t expires) {
            duration_t remaining = expires - _release_bound;
            if (remaining < duration_t::zero()) [[unlikely]]
                remaining = duration_t::zero();

            const auto idx = select_time_wheel(remaining);
            const auto wheel_index = idx ? idx.value() : 0;

            if (wheel_index == 0) {
                const auto hand_offset = static_cast<std::size_t>(
                    (remaining / _time_wheels[0]._tick_duration) % _slot_count);
                return _time_wheels[0].insert(node, expires, hand_offset);
            }

            const auto to_next_wrap =
                _time_wheels[wheel_index]._tick_duration - lower_wheel_phase(wheel_index);
            const auto hand_offset = static_cast<std::size_t>(
                (remaining - to_next_wrap) / _time_wheels[wheel_index]._tick_duration);
            return _time_wheels[wheel_index].insert(node, expires, hand_offset);
        }

        /**
         * @brief Synchronizes an idle wheel before inserting a new deadline.
         * @param timestamp Fresh monotonic timestamp sampled at registration.
         * @details An idle wheel has no timers whose position depends on its
         * cursor, so both cached time and release bound can jump directly to
         * the registration timestamp without advancing every inactive tick.
         */
        void synchronize_if_stopped(const precise_timepoint_t timestamp) {
            if (_stopped) {
                _current_ts = floor_to_tick(timestamp);
                _release_bound = _current_ts;
                _stopped = false;
            }
        }

    public:

        /**
         * @brief Build enough wheel levels to represent the configured timer range.
         * @tparam rep_t     Duration representation type.
         * @tparam period_t  Duration period type.
         * @param tick_duration Duration of one finest tick, truncated to whole milliseconds (at least 1ms).
         * @param slot_count    Number of slots per level, at least two (rounded up to a power of two).
         * @throws std::invalid_argument if the tick is non-finite, below 1ms or out of range,
         * or if slot_count is below two or cannot round to a representable power of two.
         * @throws std::bad_alloc if level or slot storage cannot be allocated.
         */
        template <typename rep_t, typename period_t>
        explicit hierarchical_time_wheel(const std::chrono::duration<rep_t, period_t> tick_duration,
                                         const std::size_t slot_count)
            : _current_ts(floor_to_tick(std::chrono::steady_clock::now()))
            , _release_bound(_current_ts)
            , _tick_duration(time_wheel::checked_tick_duration(tick_duration))
            , _slot_count(time_wheel::checked_slot_count(slot_count)) {

            // Use normalized milliseconds, independent of the caller's duration units.
            // Keep at least the finest level even when one full round cannot fit.
            const auto max_round_ticks = duration_t::max().count() / _tick_duration.count();
            const auto wheels_amount = std::max<std::size_t>(
                1, fast_log(max_round_ticks, _slot_count));
            []<typename toolkit_t = hierarchical_time_wheel_testing::debug_tools> {
                if constexpr (is_debug) {
                    if (toolkit_t::_initialization_hook)
                        toolkit_t::_initialization_hook(0);
                }
            }();
            _time_wheels.reserve(wheels_amount);

            auto tick = _tick_duration;
            for (std::size_t i = 0; i < wheels_amount; ++i) {
                []<typename toolkit_t = hierarchical_time_wheel_testing::debug_tools>(std::size_t index) {
                    if constexpr (is_debug) {
                        if (toolkit_t::_initialization_hook)
                            toolkit_t::_initialization_hook(index + 1);
                    }
                }(i);
                _time_wheels.emplace_back(tick, _slot_count, &_release_budget, this);
                // There is no next level after the last iteration; multiplying
                // there could overflow even for a valid finest tick.
                if (i + 1 < wheels_amount)
                    tick *= static_cast<duration_t::rep>(_slot_count);
            }

            for (std::size_t i = 0; i < (wheels_amount - 1); ++i)
                _time_wheels[i]._upper_time_wheel = &_time_wheels[i + 1];
        }

        /**
         * @brief Advances the wheel by the elapsed time, expiring due timers.
         * @param timestamp Fresh monotonic timestamp sampled for this advance.
         * @return Amount of expired timers
         */
        std::size_t advance(const precise_timepoint_t timestamp) {

            adjust(timestamp);
            const duration_t passed = elapsed();

            if (passed < _tick_duration) [[unlikely]]
                return 0;

            const auto advanced_ticks = _time_wheels[0].advance(passed);
            const auto expired = _release_limit - _release_budget;
            _timer_count -= expired;
            advance_release_bound(_tick_duration * advanced_ticks);
            return expired;
        }

        /**
         * @brief Subscribes a task using a deadline sampled at registration.
         * @param [in] node Task to subscribe
         * @param [in] duration Subscription duration
         * @throws std::overflow_error if the rounded absolute deadline cannot fit timepoint_t.
         * @throws std::bad_alloc on insertion failure; no timer is counted or owned.
         * @return Inserted node ptr
         */
        timer_node* subscribe(omni_node node, duration_t duration) {

            if (duration < duration_t::zero()) [[unlikely]]
                duration = duration_t::zero();

            if (duration == duration_t::zero()) [[unlikely]] {
                core::runner::reattach(node);
                return nullptr;
            }

            const auto timestamp = std::chrono::steady_clock::now();
            // An integral millisecond duration commutes with rounding up. Add
            // it after rounding so large waits never convert to nanoseconds.
            const auto rounded_timestamp = ceil_to_tick(timestamp);
            if (rounded_timestamp.time_since_epoch() > duration_t::max() - duration) [[unlikely]]
                throw std::overflow_error("timer deadline exceeds the millisecond timeline");
            synchronize_if_stopped(timestamp);
            auto* inserted = insert_timer(node, rounded_timestamp + duration);
            ++_timer_count;
            return inserted;
        }

        /**
         * @brief Subscribes a task to an absolute monotonic deadline.
         * @param node Task to subscribe.
         * @param expires Absolute millisecond deadline.
         * @details Deadline comparisons use millisecond precision without
         * converting @p expires to the finer native clock duration.
         * @throws std::bad_alloc on insertion failure; no timer is counted or owned.
         * @return Timer node used for cancellation, or @c nullptr if already due.
         */
        timer_node* subscribe_at(omni_node node, const timepoint_t expires) {
            const auto timestamp = std::chrono::steady_clock::now();
            synchronize_if_stopped(timestamp);

            // An integral millisecond deadline is due exactly when it is no
            // later than the floored timestamp. Avoid converting expires to
            // the finer native duration, which may overflow at either limit.
            if (expires <= std::chrono::floor<duration_t>(timestamp)) [[unlikely]] {
                core::runner::reattach(node);
                return nullptr;
            }

            auto* inserted = insert_timer(node, expires);
            ++_timer_count;
            return inserted;
        }

        /**
         * @brief Re-inserts a cascaded timer into the wheel using its absolute deadline.
         * @param [in] node Timer node being cascaded from an upper wheel
         * @param [in] release_progress Base ticks already advanced in the current advance() call
         */
        void cascade(timer_node&& node, const std::size_t release_progress) {

            const timepoint_t now = _release_bound + duration_t(static_cast<long>(release_progress) * _tick_duration.count());
            duration_t remaining = node.data()->_expires - now;

            if (remaining < duration_t::zero()) [[unlikely]]
                remaining = duration_t::zero();

            const auto idx = select_time_wheel(remaining);
            const auto wheel_index = idx ? idx.value() : 0;

            if (wheel_index == 0) {
                // NOTE: +1 tick safety margin — the current slot has just been expired,
                // so a timer must never be placed into the position the hand is at now.
                const auto hand_offset = static_cast<std::size_t>((remaining / _time_wheels[0]._tick_duration + 1) % _slot_count);
                _time_wheels[0].insert(std::forward<timer_node>(node), hand_offset);
                return;
            }

            // NOTE: The lower wheel's hand is exactly at position 0 at the cascade moment,
            // and a timer placed at slot s is processed at the (s+1)-th advance, hence -1.
            // NOTE: The hand offset must be clamped to at least 1 — the slot the hand points
            // at right now is being drained by the ongoing cascade, so a timer inserted back
            // into it would be re-processed immediately (infinite loop) or, worse, never.
            const auto hand_offset = std::max<std::size_t>((remaining - _time_wheels[wheel_index]._tick_duration) / _time_wheels[wheel_index]._tick_duration, 1);
            _time_wheels[wheel_index].insert(std::forward<timer_node>(node), hand_offset);
        }

        /**
         * @brief Gets the clock service's cached millisecond snapshot.
         * @return Timestamp processed by the most recent wheel advance or idle-wheel synchronization.
         */
        [[nodiscard]] auto current_time() const { return _current_ts; }

        /**
         * @brief Adjusting the wheel before the next advance
         */
        void adjust(const precise_timepoint_t timestamp) {
            _current_ts = floor_to_tick(timestamp);
            _release_budget = _release_limit;
            // NOTE: If the wheel didn't reach empty state and become stopped, then no effect.
            // NOTE: Else increasing with inactivity time
            _release_bound += ((_current_ts - _release_bound) * (_stopped & 0b1));
            _stopped = false;
        }

        /**
         * @return Whether the wheel holds no active timers.
         */
        [[nodiscard]] bool empty() {
            return _stopped = _timer_count == 0;
        }

        /**
         * @brief Cancels a subscribed timer and returns its task to the runner.
         * @param node Timer node to detach.
         */
        void detach(timer_node* node) {
            // NOTE: Pushing context back to the runner. It is already marked as canceled
            core::runner::reattach(node->data()->_context);
            _timer_count -= (node->remove() & 0b1);
        }

    };

    inline void time_wheel::cascade_slot(time_wheel* lower_wheel, const std::size_t release_progress) {

        auto&& timers =
            std::move(_slots[_hand % _slot_count]._timers);

        while (not timers.empty())
            _hierarchical->cascade(std::forward<timer_node>(timers.pop()), release_progress);

        // NOTE: If this wheel finished its round, pump time from the upper wheel.
        // The wrap is detected on the pre-increment hand position, which is exactly
        // position 0 — the phase every cascade relies on.
        if (_hand % _slot_count == 0 and _upper_time_wheel)
            _upper_time_wheel->cascade_slot(this, release_progress);

        ++_hand;
    }
    /**
     * @brief Thread-local service that manages a @c hierarchical_time_wheel.
     *
     * @details On each @c ping(), calls @c hierarchical_time_wheel::advance() to
     * expire due timers.  Provides @c subscribe() (used by @c timeout future)
     * and @c detach() (for timer cancellation). Each registration samples the
     * monotonic clock once to compute its exact deadline, while each @c ping()
     * samples it once to advance the wheel.
     */
    struct clock : core::traits::service_traits<clock, core::service_spawn_mode::e_thread_local> {

        /// @brief Create the current thread's timer wheel for coroutine wakeups.
        clock() = default;

        /**
         * @brief Wheel owned by the function-local thread-local clock instance.
         * @details Failed construction is retried on the next inspect()/touch().
         * Slot construction initializes the timer pool before this instance is
         * registered for destruction, so queued records are destroyed first.
         */
        hierarchical_time_wheel _wheel {std::chrono::milliseconds(1), 256};

        /**
         * @brief Returns the cached millisecond snapshot without a system clock read.
         * @return Timestamp processed by the most recent wheel advance or idle-wheel synchronization.
         */
        static auto current_time() { return inspect()._wheel.current_time(); }

        /**
         * @brief Cancels a subscribed timer.
         * @param node Timer node to detach.
         */
        static auto detach(timer_node* node) { inspect()._wheel.detach(node); }

        /**
         * @brief Subscribes a task to expire after the given duration.
         * @param node     Task node to wake.
         * @param duration Wait duration.
         * @throws std::overflow_error if the rounded absolute deadline cannot fit timepoint_t.
         * @return The inserted timer node, or @c nullptr for immediate expiry.
         */
        [[nodiscard]] static timer_node* subscribe(omni_node node, const duration_t duration) {
            return touch(node->_data._coroutine.promise()._runner.as<runner_pool_t>())
                ._wheel.subscribe(node, duration);
        }

        /**
         * @brief Subscribes a task to an absolute monotonic deadline.
         * @param node Task node to wake.
         * @param expires Absolute millisecond deadline.
         * @details Deadline comparisons use millisecond precision without
         * converting @p expires to the finer native clock duration.
         * @throws std::bad_alloc on insertion failure; no timer is counted or owned.
         * @return Timer node used for cancellation, or @c nullptr if already due.
         */
        [[nodiscard]] static timer_node* subscribe_at(omni_node node, const timepoint_t expires) {
            return touch(node->_data._coroutine.promise()._runner.as<runner_pool_t>())
                ._wheel.subscribe_at(node, expires);
        }

        /**
         * @brief Service ping — advances the wheel and expires due timers.
         * @return @c true while timers remain pending.
         */
        static bool ping() {
            auto& wheel = inspect()._wheel;
            wheel.advance(std::chrono::steady_clock::now());
            return not wheel.empty();
        }
    };

    inline thread_local core::tools::slab_mempool<timer_record> timer_record::_timer_mempool =
        core::tools::slab_mempool<timer_record>();

}

#endif //ACE_SERVICES_CLOCK_H
