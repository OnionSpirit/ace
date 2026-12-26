/**
 * @file timer_churn.h
 * @brief Share cancellation deadlines and validation between both runtimes and correctness tests.
 */
#ifndef ACE_BENCHMARKS_TIMER_CHURN_H
#define ACE_BENCHMARKS_TIMER_CHURN_H

#include <algorithm>
#include <chrono>
#include <vector>

namespace paired::timers {

/** @brief Split a complete cancel-and-drain batch at matching points in each event loop. */
struct churn {
    using clock = std::chrono::steady_clock;
    using deadline = std::chrono::time_point<clock, std::chrono::milliseconds>;

    std::vector<int> retired; ///< Each armed wait must release its frame or acknowledge cancellation.
    int started = 0;
    bool failed = false;
    deadline base;
    clock::time_point start, armed, canceled;

    /// @brief Reuse the same result storage across all iterations.
    explicit churn(int count) : retired(count) {}

    /// @brief Use identical far-future deadlines so every wait is still live at cancellation.
    deadline expires(int id) const {
        return base + std::chrono::milliseconds((static_cast<unsigned>(id) * 4051u) & 8191u);
    }

    /// @brief Clear the previous batch before any timer borrows its completion counter.
    void reset() {
        std::fill(retired.begin(), retired.end(), 0);
        started = 0;
        failed = false;
        base = std::chrono::ceil<std::chrono::milliseconds>(clock::now()) + std::chrono::minutes(1);
        armed = canceled = {};
    }

    /// @brief Check both phase boundaries and every cancellation before accepting a measurement.
    bool valid() const {
        return not failed and started == static_cast<int>(retired.size())
            and start <= armed and armed <= canceled and canceled < base
            and std::all_of(retired.begin(), retired.end(), [](int n) { return n == 1; });
    }
};

} // namespace paired::timers

#endif
