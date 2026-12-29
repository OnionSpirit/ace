/**
 * @file clock.h
 * @brief Hierarchical time wheel and clock service for constant-time timer registration and cancellation.
 *
 * @details The clock module provides:
 *
 *  - <b>@c time_slot</b> — a single slot holding all timers expiring at the
 *    same tick.  Supports batched expiry.
 *  - <b>@c time_wheel</b> — a single level of the hierarchical wheel
 *    (@c slot_count slots per wheel).  Timers of the coarser (upper) wheels
 *    cascade down into finer (lower) ones as the hand wraps around.
 *  - <b>@c hierarchical_time_wheel</b> — the full hierarchical time wheel.
 *    Selects the level from the highest set bit of the remaining ticks.
 *    The default configuration uses 1ms ticks and 256-slot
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
 *    an absolute deadline with the registration phase and inserts the timer directly into a wheel.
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
#include <utility>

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
        return std::chrono::floor<duration_t>(timestamp);
    }

    /// @brief Rounds a precise timestamp up so a relative timer cannot expire early.
    inline timepoint_t ceil_to_tick(const precise_timepoint_t timestamp) {
        return std::chrono::ceil<std::chrono::milliseconds>(timestamp);
    }

    /**
     * @brief A stored timer — holds a task and its absolute expiry time.
     *
     * @details The integral deadline selects the wheel slot. The fraction
     * preserves registration precision without narrowing the millisecond range.
     * Both parts survive every cascade and a delayed service poll. Keep
     * the task next to the queue links so cancellation can skip both times.
     */
    struct timer_record {
        omni_node _context {};   ///< Task node to wake on expiry.
        timepoint_t _expires {}; ///< Whole milliseconds of the monotonic deadline.
        std::chrono::nanoseconds _fraction {}; ///< Remainder used only in the open slot.

        /// @brief Create an unbound timer record for later deadline assignment.
        timer_record() = default;

        /// @brief Keep each timer associated with one queue record.
        timer_record(const timer_record&) = delete;

        /// @brief Prevent duplicating queued timer ownership.
        timer_record& operator=(const timer_record&) = delete;

        /// @brief Preserve both deadline components while transferring a queued task.
        timer_record(timer_record&&) noexcept = default;
        /// @brief Replace the record without recomputing its registration phase.
        timer_record& operator=(timer_record&&) noexcept = default;

        /**
         * @brief Constructs a record bound to a task and a deadline.
         * @param node    Task node to wake.
         * @param expires Absolute expiry time.
         */
        timer_record(const omni_node node, const timepoint_t expires)
            : _context(node)
            , _expires(expires) {}

        /// @brief Thread-local slab pool for timer records.
        static thread_local core::tools::slab_mempool<timer_record> _timer_mempool;
    };

} // namespace ace::services

namespace ace::core::tools {

    /**
     * @brief Link timers through their slot's anchor to avoid a queue pointer per wait.
     * @details A queued timer always has two neighbours, including the anchor
     * at either end. A null previous link identifies a detached timer even
     * while its forward link is used for sorting or recycling. The anchor
     * has no payload and the storage owner stays with the actual timer node.
     */
    template<>
    struct q_links<services::timer_record> {
        q_links* prev = nullptr; ///< Previous timer or the slot anchor while linked.
        q_links* next = nullptr; ///< Following timer, slot anchor or temporary chain link.
        static constexpr bool anchored = true; ///< Repair just the neighbours on cancellation.

        /// @brief Detach a linked timer, including the only timer in a slot, without touching its payload.
        void disconnect() noexcept {
            auto* before = prev;
            auto* after = next;
            before->next = after;
            after->prev = before;
            prev = next = nullptr;
        }
    };
} // namespace ace::core::tools

namespace ace::services {

    /// @brief Keep a stable cancellation handle while the timer moves through the wheel.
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
         * @brief Allocate one level from geometry that the hierarchy has already validated.
         * @details Each coarser tick is an exact multiple of the previous one.
         * Keeping it integral avoids repeating duration conversion and slot rounding.
         * @param tick Validated positive step size.
         * @param slots Power-of-two slot count.
         * @param budget Shared expiration budget owned by the hierarchy.
         * @param owner Hierarchy that redistributes timers on wrap.
         * @param upper Next coarser level, if already available.
         */
        time_wheel(std::in_place_t, duration_t tick, std::size_t slots, int* budget,
                   hierarchical_time_wheel* owner, time_wheel* upper = nullptr)
            : _slot_count(slots)
            , _tick_duration(tick)
            , _slots(_slot_count)
            , _release_budget_ptr(budget)
            , _upper_time_wheel(upper)
            , _hierarchical(owner) {}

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
            : time_wheel(std::in_place, checked_tick_duration(tick_duration),
                         checked_slot_count(slot_count), release_budget_ptr, hierarchical, upper_time_wheel) {}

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

    private:
        /**
         * @brief Stage timers from elapsed ticks without invoking callbacks mid-advance.
         * @param ticks Number of elapsed ticks.
         * @param ready Holds cancellable nodes until the cursor matches the new hand.
         * @return Number of fully consumed ticks.
         */
        std::size_t collect(std::size_t ticks, time_slot& ready) {
            std::size_t steps = 0;
            while (steps < ticks and *_release_budget_ptr > 0) {
                auto& slot = _slots[_hand % _slot_count]._timers;
                while (not slot.empty() and *_release_budget_ptr > 0) {
                    ready._timers.enqueue(slot.pop());
                    --*_release_budget_ptr;
                }
                if (not slot.empty()) break;
                // The hand always denotes the open interval, including during
                // a multi-tick advance. Cascade before checking its deadlines.
                ++_hand;
                ++steps;
                cascade_on_wrap(0, steps);
            }
            return steps;
        }

    public:
        /**
         * @brief Expire completed ticks without passing a partially drained slot.
         * @param ticks Maximum number of hand steps to take.
         * @return Number of fully consumed ticks.
         */
        std::size_t advance_hand(const std::size_t ticks) {
            time_slot ready;
            const auto steps = collect(ticks, ready);
            ready.expire_all();
            return steps;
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
         * @brief Advance the upper hand and redistribute timers from the newly opened slot.
         * @param lower_wheel Calling level. The hierarchy selects each timer's actual destination.
         * @param release_progress Base ticks already advanced in the current call.
         */
        void cascade_slot(time_wheel* lower_wheel, const std::size_t release_progress);
    };

    /**
     * @brief Hierarchical multi-level time wheel with constant-time insertion and bounded releases per poll.
     *
     * @details Composed of multiple @c time_wheel instances arranged in increasing
     * tick duration.  Timers are placed into the level that best matches their
     * duration using the highest set bit of the remaining tick count.
     * Each call to @c advance() moves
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
        std::chrono::nanoseconds _next_check {}; ///< Earliest pending phase in the observed millisecond.
        bool                    _ordered {}; ///< The open slot is known to have nondecreasing deadlines.
        bool                    _stopped            { false };///< Whether the wheel is empty and idle.


        /**
         * @brief Locate a deadline relative to the open slot at the current hand.
         * @param remaining Whole milliseconds from the cursor to the deadline.
         * @return Bucket containing the deadline at its selected level.
         * @details Level k is indexed by the corresponding group of bits in
         * the absolute tick number. This accounts for every lower wheel's
         * phase, including when one poll crosses several round boundaries.
         * A deadline in the current revolution needs only the base hand and
         * slot mask. The default millisecond tick also needs no unit conversion.
         */
        time_slot& bucket(duration_t remaining) noexcept {
            const auto delay = std::max(remaining, duration_t::zero());
            const auto ticks = static_cast<std::size_t>(
                _tick_duration == duration_t{1} ? delay.count() : delay / _tick_duration);
            if (ticks < _slot_count) {
                auto& base = _time_wheels[0];
                return base._slots[(base._hand + ticks) & (_slot_count - 1)];
            }
            const auto bits = static_cast<unsigned>(std::countr_zero(_slot_count));
            const auto top = static_cast<unsigned>(std::bit_width(ticks) - 1);
            const auto level = top / bits;
            const auto index = (_time_wheels[0]._hand + ticks) >> (level * bits);
            return _time_wheels[level]._slots[index & (_slot_count - 1)];
        }

        /**
         * @brief Keep the timer cancellable as soon as insertion succeeds.
         * @param node Task to deliver.
         * @param expires Integral part of its absolute deadline.
         * @return Stable slab node used by cancellation.
         */
        timer_node* insert_timer(omni_node node, timepoint_t expires) {
            const auto remaining = expires - _release_bound;
            auto* stored = bucket(remaining)._timers.enqueue(timer_record{node, expires});
            ++_timer_count;
            // Later slots cannot change either the next due phase or the
            // ordering of the open slot, even if they share its lower bits.
            if (remaining < _tick_duration) {
                _next_check = {};
                _ordered = false;
            }
            return stored;
        }

        /**
         * @brief Order mixed phases once so each later poll can stop at the first future timer.
         * @param timers Unexpired records from a single millisecond, in registration order.
         * @details A nanosecond remainder has 20 significant bits. Four stable
         * radix passes need 32 pairs of links. Detached nodes form temporary
         * FIFO lists without constructing queues or looking up the slab pool.
         * Restore queue ownership before any router can cancel a neighbour.
         * Node addresses and registration order for equal phases stay intact.
         */
        static void sort_phases(core::tools::queue<timer_record>& timers) noexcept {
            constexpr int bits = 5;
            constexpr int count = 1 << bits;
            /// @brief Keep both ends so a detached timer joins its phase group in constant time.
            struct chain {
                timer_node* head{};
                timer_node* tail{};
            };
            for (int shift = 0; shift < 20; shift += bits) {
                chain bins[count]{};
                while (not timers.empty()) {
                    auto&& node = timers.pop();
                    auto& bin = bins[(node.data()->_fraction.count() >> shift) & (count - 1)];
                    if (bin.tail) bin.tail->next = &node;
                    else bin.head = &node;
                    bin.tail = &node;
                }
                for (const auto& bin : bins) {
                    for (auto* node = bin.head; node; ) {
                        // Detached bins end in null. Save the link before enqueue() replaces it.
                        auto* next = static_cast<timer_node*>(node->next);
                        timers.enqueue(std::move(*node));
                        node = next;
                    }
                }
            }
        }

        /**
         * @brief Stage due tasks without closing the slot before its tick ends.
         * @param ready Nodes awaiting delivery after all queue walks have finished.
         * @param phase Fraction elapsed since the last whole millisecond.
         * @details Order a mixed 1 ms slot once, including when a future prefix
         * precedes a full budget of due timers. Wider custom ticks can span
         * multiple milliseconds and retain the full deadline comparison. Stage
         * nodes before releasing routers, since a destructor can cancel any neighbour.
         */
        void collect_open(time_slot& ready, std::chrono::nanoseconds phase) {
            if (phase < _next_check) return;
            _next_check = duration_t{1};
            auto& base = _time_wheels[0];
            auto& queue = base._slots[base._hand % _slot_count]._timers;
            bool ordered = true;
            const timer_record* last = nullptr;
            for (auto* node = queue.first(); node; ) {
                auto* next = queue.next(node);
                const auto& timer = *node->data();
                const bool current = timer._expires == _current_ts;
                if (timer._expires < _current_ts or (current and timer._fraction <= phase)) {
                    queue.unlink(node);
                    ready._timers.enqueue(std::move(*node));
                    if (--_release_budget == 0) {
                        _next_check = {};
                        // Removing only a prefix preserves the previous ordering
                        // information. Otherwise sort now to avoid revisiting the
                        // same future prefix once per delivery budget.
                        if (not last) return;
                        ordered = false;
                        break;
                    }
                } else {
                    if (current) _next_check = std::min(_next_check, timer._fraction);
                    if (_ordered) break;
                    if (last and (last->_expires > timer._expires or
                        (last->_expires == timer._expires and last->_fraction > timer._fraction)))
                        ordered = false;
                    last = &timer;
                }
                node = next;
            }
            if (not ordered and _tick_duration == duration_t{1}) {
                sort_phases(queue);
                ordered = true;
            }
            _ordered = ordered;
        }

        friend struct clock;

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
        ACE_NOINLINE explicit hierarchical_time_wheel(
            const std::chrono::duration<rep_t, period_t> tick_duration, const std::size_t slot_count)
            : _current_ts(floor_to_tick(std::chrono::steady_clock::now()))
            , _release_bound(_current_ts)
            , _tick_duration(time_wheel::checked_tick_duration(tick_duration))
            , _slot_count(time_wheel::checked_slot_count(slot_count)) {

            // Use normalized milliseconds, independent of the caller's duration units.
            // Include the highest partial round so no two live deadlines alias across it.
            const auto max_round_ticks = duration_t::max().count() / _tick_duration.count();
            const std::size_t wheels_amount = 1 + (std::bit_width(static_cast<std::size_t>(max_round_ticks)) - 1)
                                            / std::countr_zero(_slot_count);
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
                _time_wheels.push_back(time_wheel(std::in_place, tick, _slot_count, &_release_budget, this));
                // There is no next level after the last iteration; multiplying
                // there could overflow even for a valid finest tick.
                if (i + 1 < wheels_amount)
                    tick *= static_cast<duration_t::rep>(_slot_count);
            }

            for (std::size_t i = 0; i < (wheels_amount - 1); ++i)
                _time_wheels[i]._upper_time_wheel = &_time_wheels[i + 1];
        }

        /**
         * @brief Stage due timers within the release budget before resuming their tasks.
         * @param timestamp Fresh monotonic timestamp sampled for this advance.
         * @return Number delivered by this call, excluding staged timers canceled by a peer.
         * @details Retire each registration before invoking its router. A nested
         * poll must still see staged neighbours as live until their own turn.
         * A batch large enough to fill half a polling interval tells the active
         * runner to favour local resumptions if both queues stay busy this round.
         * No scheduling hint survives into another round or crosses threads.
         */
        std::size_t advance(const precise_timepoint_t timestamp) {

            adjust(timestamp);
            time_slot ready;
            const auto passed = _current_ts - _release_bound;
            if (passed >= _tick_duration) {
                const auto steps = _time_wheels[0].collect(passed / _tick_duration, ready);
                _release_bound += _tick_duration * steps;
                _next_check = {};
                _ordered = false;
            }
            if (_release_budget > 0 and _current_ts >= _release_bound)
                collect_open(ready, timestamp - _current_ts);
            // Router retirement can cancel the next node, so fetch it afresh.
            std::size_t expired = 0;
            while (auto* node = ready._timers.first()) {
                detach(node);
                ++expired;
            }
            if (expired >= core::detail::service_interval / 2) {
                if (auto* active = core::runner::get().as<core::runner>())
                    active->_waiting.timer_burst = true;
            }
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
            // Keep the full millisecond horizon, even for durations that do
            // not fit in the native steady clock's finer representation.
            const auto start = floor_to_tick(timestamp);
            if (ceil_to_tick(timestamp).time_since_epoch() > duration_t::max() - duration) [[unlikely]]
                throw std::overflow_error("timer deadline exceeds the millisecond timeline");
            synchronize_if_stopped(timestamp);
            auto* inserted = insert_timer(node, start + duration);
            inserted->data()->_fraction = timestamp - start;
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

            return insert_timer(node, expires);
        }

        /**
         * @brief Re-inserts a cascaded timer into the wheel using its absolute deadline.
         * @param [in] node Timer node being cascaded from an upper wheel
         * @param [in] release_progress Base ticks already advanced in the current advance() call
         */
        void cascade(timer_node&& node, const std::size_t release_progress) {

            const auto cursor = _release_bound + _tick_duration * static_cast<duration_t::rep>(release_progress);
            bucket(node.data()->_expires - cursor)._timers.enqueue(std::move(node));
        }

        /**
         * @brief Gets the clock service's cached millisecond snapshot.
         * @return Timestamp processed by the most recent wheel advance or idle-wheel synchronization.
         */
        [[nodiscard]] auto current_time() const { return _current_ts; }

        /**
         * @brief Refresh the cached millisecond and replenish the release budget.
         * @param timestamp Monotonic time observed on this poll.
         */
        void adjust(const precise_timepoint_t timestamp) {
            const auto observed = floor_to_tick(timestamp);
            if (_current_ts != observed) _next_check = {};
            _current_ts = observed;
            _release_budget = _release_limit;
            // NOTE: If the wheel didn't reach empty state and become stopped, then no effect.
            // NOTE: Else increasing with inactivity time
            _release_bound += ((_current_ts - _release_bound) * (_stopped & 0b1));
            _stopped = false;
        }

        /**
         * @brief Allow an idle wheel to skip unused ticks when the next timer arrives.
         * @return Whether the wheel holds no active timers.
         */
        [[nodiscard]] bool empty() {
            return _stopped = _timer_count == 0;
        }

        /**
         * @brief Retire a timer before returning its task to the runner.
         * @param node Live registration in this wheel, consumed by the call.
         * @details Reattachment destroys the router. Its destructor may inspect
         * or advance the same wheel, so the task must no longer be eligible
         * for delivery and the timer count must already reflect the removal.
         */
        void detach(timer_node* node) {
            auto task = node->data()->_context;
            if (node->remove()) {
                --_timer_count;
                core::runner::reattach(task);
            }
        }

    };

    ACE_COLD ACE_NOINLINE inline void time_wheel::cascade_slot(time_wheel*, const std::size_t release_progress) {

        ++_hand;
        auto& timers = _slots[_hand % _slot_count]._timers;
        while (not timers.empty())
            _hierarchical->cascade(timers.pop(), release_progress);
        cascade_on_wrap(0, release_progress);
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
         * @brief Deliver due tasks and bound the next idle sleep on this thread.
         * @details A lone timer in the next base slot can supply its own phase
         * immediately. Empty wheels withdraw the hint to avoid delaying other services.
         * @return @c true while timers remain pending.
         */
        static bool ping() {
            auto& wheel = inspect()._wheel;
            const auto now = std::chrono::steady_clock::now();
            wheel.advance(now);
            if (wheel.empty()) {
                core::detail::poll_until = precise_timepoint_t::max();
                return false;
            }
            auto next = wheel.current_time() + wheel._next_check;
            // A lone timer in the next slot can sleep straight to its phase.
            // Otherwise look ahead at most two empty ticks to distinguish an
            // intermediate wait from the final one. Never skip a wrap: a
            // cascade can fill slot zero even if it is currently empty.
            if (wheel._next_check == duration_t{1} and wheel._timer_count == 1) {
                auto& base = wheel._time_wheels.front();
                const auto index = (base._hand + 1) & (base._slot_count - 1);
                auto& slot = base._slots[index];
                if (auto* timer = slot._timers.first()) next += timer->data()->_fraction;
                else if (index != 0) {
                    next += duration_t{1};
                    if (index + 1 < base._slot_count and base._slots[index + 1]._timers.empty())
                        next += duration_t{1};
                }
            }
            core::detail::poll_until = next;
            return true;
        }
    };

    inline thread_local core::tools::slab_mempool<timer_record> timer_record::_timer_mempool =
        core::tools::slab_mempool<timer_record>();

}

#endif //ACE_SERVICES_CLOCK_H
