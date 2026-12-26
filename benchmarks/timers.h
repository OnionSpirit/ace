/**
 * @file timers.h
 * @brief Matched timer batches expose scaling while validating each deadline and delivery.
 *
 * Every batch creates independent waiting coroutines on one runtime thread.
 * Completion storage and one full warmup batch precede measurement. Timed work
 * includes storage reset, coroutine creation, scheduling, timer registration,
 * waiting, delivery, destruction and validation. Report elapsed time per batch
 * because timers overlap. Lateness includes scheduling after the deadline.
 */
#ifndef ACE_BENCHMARKS_TIMERS_H
#define ACE_BENCHMARKS_TIMERS_H

#include "paired.h"
#include <algorithm>
#include <chrono>
#include <vector>

namespace paired::timers {

/** @brief Keep one result per identifier so missing and duplicate deliveries remain observable. */
struct sample {
    int completed = 0;
    std::int64_t late_ns = 0;
};

/**
 * @brief Own the storage borrowed by all waiting coroutines on one runtime thread.
 * @warning The runtime must drain or destroy every coroutine before this storage is destroyed.
 */
struct batch {
    std::vector<sample> samples;
    bool failed = false;

    /// @brief Allocate completion slots before warmup and timed coroutine creation.
    explicit batch(int count) : samples(count) {}

    /// @brief Prepare identifiers for another batch after all preceding coroutines finish.
    void reset() {
        std::fill(samples.begin(), samples.end(), sample{});
        failed = false;
    }
};

/** @brief Accumulate validated lateness independently from benchmark calibration and warmup. */
struct statistics {
    double total_late_ns = 0;
    std::int64_t max_late_ns = 0;
    std::int64_t batches = 0;

    /**
     * @brief Reject failed, early, missing or duplicate waits before recording batch lateness.
     * @param results Completion slots after the runtime has drained.
     * @return Whether every identifier completed once at or after its requested deadline.
     */
    bool collect(const batch& results) {
        if (results.failed) return false;
        double total = 0;
        std::int64_t maximum = 0;
        for (const auto& value : results.samples) {
            if (value.completed != 1 or value.late_ns < 0) return false;
            total += static_cast<double>(value.late_ns);
            maximum = std::max(maximum, value.late_ns);
        }
        total_late_ns += total;
        max_late_ns = std::max(max_late_ns, maximum);
        ++batches;
        return true;
    }

    /// @brief Report lateness per wait and logical throughput while retaining full-batch timing.
    void report(benchmark::State& state, int count) const {
        if (batches != 0)
            state.counters["mean_late_ns"] = total_late_ns / (batches * count);
        state.counters["max_late_ns"] = static_cast<double>(max_late_ns);
        items(state, count);
    }
};

/**
 * @brief Select identical relative delays with deterministic out-of-order deadlines for spread batches.
 * @tparam spread Whether to mix delays from one through sixteen milliseconds.
 * @param id Identifier in registration order.
 * @return One millisecond for uniform batches, or a reproducible mixed duration.
 */
template<bool spread>
std::chrono::milliseconds delay(int id) {
    if constexpr (spread) return std::chrono::milliseconds(1 + ((id * 13 + id / 16 * 7) & 15));
    return std::chrono::milliseconds(1);
}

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

/**
 * @brief Measure dispatch through registration, cancellation requests and the full batch separately.
 * @tparam runtime_t Single-thread runtime that drains all completions before returning.
 * @param state The shared batch size comes from the benchmark argument.
 */
template<typename runtime_t>
void measure_churn(benchmark::State& state) {
    const int count = static_cast<int>(state.range(0));
    double arm_ns = 0, cancel_ns = 0;
    try {
        churn results(count);
        runtime_t runtime(count);
        auto run = [&] {
            results.reset();
            runtime.run(results);
            return results.valid();
        };
        if (not run()) {
            state.SkipWithError("invalid timer cancellation warmup");
            return;
        }
        for (auto _ : state) {
            if (not run()) {
                state.SkipWithError("missing, late or invalid timer cancellation");
                break;
            }
            using nanos = std::chrono::duration<double, std::nano>;
            arm_ns += nanos(results.armed - results.start).count();
            cancel_ns += nanos(results.canceled - results.armed).count();
        }
    } catch (const std::exception& error) {
        state.SkipWithError(error.what());
        return;
    }
    if (state.iterations()) {
        const auto total = state.iterations() * count;
        state.counters["arm_ns"] = arm_ns / total;
        state.counters["cancel_ns"] = cancel_ns / total;
    }
    items(state, count);
}
}

// Match the entire population and wall-clock timing across both runtime executables.
#define ACE_REGISTER_TIMER_BENCHMARKS() \
    BENCHMARK(bm_pair_timer_batch)->Arg(1)->Arg(128)->Arg(1024)->Arg(8192)->Arg(65536)->Arg(262144)->Arg(1048576)->UseRealTime(); \
    BENCHMARK(bm_pair_timer_spread)->Arg(128)->Arg(1024)->Arg(8192)->Arg(65536)->Arg(262144)->Arg(1048576)->UseRealTime(); \
    BENCHMARK(bm_pair_timer_churn)->Arg(128)->Arg(1024)->Arg(8192)->Arg(65536)->Arg(262144)->Arg(1048576)->UseRealTime()

#endif
