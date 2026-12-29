/**
 * @file latency.h
 * @brief Measure individual requests even when their execution overlaps in one batch.
 */
#ifndef ACE_BENCHMARKS_LATENCY_H
#define ACE_BENCHMARKS_LATENCY_H

#include <array>
#include <bit>
#include <chrono>
#include <cstdint>

namespace paired {

/**
 * @brief Bound measurement overhead independently of throughput and calibration length.
 * @details A single runtime thread records all observations of a repetition.
 * Keep eight significant bits of each nonnegative nanosecond duration. The
 * upper endpoint overstates the actual duration by less than 1/128 for
 * positive samples. Values through 255 ns and zero are exact.
 */
class latency {
    std::array<std::uint64_t, 64 * 128> bins {};
    std::uint64_t count {};

public:
    /**
     * @brief Record one completed request without allocating in the timed path.
     * @param start First observable step of the request.
     * @param end Completion including validation. A reversed interval fails accounting.
     */
    void add(std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point end) {
        if (end < start) return;
        const auto ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
        const auto shift = ns < 256 ? 0 : std::bit_width(ns) - 8;
        ++bins[(ns >> shift) + 128 * shift];
        ++count;
    }

    /**
     * @brief Select the nearest rank without interpolating across outliers.
     * @param pct Requested percentile between 1 and 100 inclusive.
     * @return Upper bound in nanoseconds for the selected rank, or zero for no samples.
     */
    [[nodiscard]] std::uint64_t percentile(unsigned pct) const {
        auto rank = (count * pct + 99) / 100;
        for (std::size_t i = 0; i < bins.size(); ++i) {
            if (rank <= bins[i]) {
                const auto shift = i < 256 ? 0 : i / 128 - 1;
                return ((i - shift * 128 + 1) << shift) - 1;
            }
            rank -= bins[i];
        }
        return 0;
    }

    /**
     * @brief Reject incomplete runs and expose request latency separately from batch throughput.
     * @param state Benchmark state with its logical batch size already recorded.
     */
    void report(auto& state) const {
        if (state.skipped()) return;
        if (count == 0 or count != state.iterations() * static_cast<std::uint64_t>(state.counters.at("batch"))) {
            state.SkipWithError("Request latency count differs from completed work");
            return;
        }
        state.counters["p50_us"] = percentile(50) / 1000.0;
        state.counters["p95_us"] = percentile(95) / 1000.0;
        state.counters["p99_us"] = percentile(99) / 1000.0;
        state.counters["requests"] = static_cast<double>(count);
    }
};
}
#endif
