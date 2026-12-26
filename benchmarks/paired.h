/**
 * @file paired.h
 * @brief Shared workloads and registration for independent ACE and Asio executables.
 *
 * Each iteration completes an entire batch before validation. Single-runner
 * runtimes are reused; the enqueue scenario includes starting and joining all
 * worker threads. Compare matching names using real_time and repeated runs.
 * These are coroutine-to-coroutine workloads, not interchangeable API claims.
 */
#ifndef ACE_BENCHMARKS_PAIRED_H
#define ACE_BENCHMARKS_PAIRED_H

#include <benchmark/benchmark.h>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <unistd.h>

namespace paired {
inline constexpr int operations = 4096;
inline constexpr int queued_tasks = 16384;
inline constexpr int timer_count = 128;
inline constexpr int channel_capacity = 256;
inline constexpr int pipe_messages = 1024;
inline constexpr int payload_size = 256;

/** @brief Records exact completion and the value checksum for a whole batch. */
struct result {
    std::int64_t count = 0;
    std::int64_t sum = 0;
    bool valid = true;
    void add(std::int64_t value) { ++count; sum += value; }
    bool matches(std::int64_t amount, std::int64_t expected) const {
        return valid and count == amount and sum == expected;
    }
};

/// @brief Expected checksum for sequential identifiers beginning at zero.
inline constexpr std::int64_t sum_to(int count) {
    return std::int64_t(count) * (count - 1) / 2;
}

/** @brief Owns both pipe ends until all borrowed asynchronous requests finish. */
struct pipe_pair {
    int fd[2] {-1, -1};
    pipe_pair() {
        if (::pipe(fd) != 0) throw std::runtime_error("pipe() failed");
    }
    pipe_pair(const pipe_pair&) = delete;
    pipe_pair& operator=(const pipe_pair&) = delete;
    ~pipe_pair() {
        for (int value : fd) if (value >= 0) ::close(value);
    }
};

/// @brief Deterministic binary data makes truncation and stale-buffer reads observable.
inline std::array<unsigned char, payload_size> payload(int message) {
    std::array<unsigned char, payload_size> bytes;
    for (int i = 0; i < payload_size; ++i)
        bytes[i] = static_cast<unsigned char>(message + i * 17);
    return bytes;
}

/// @brief Reports throughput in logical operations, never underlying API callbacks.
inline void items(benchmark::State& state, int count) {
    state.SetItemsProcessed(state.iterations() * count);
    state.counters["batch"] = count;
}
}

// Keep names, arguments, units and wall-clock timing identical across executables.
#define ACE_REGISTER_PAIRED_BENCHMARKS() \
    BENCHMARK(bm_pair_nested_await)->Arg(0)->Arg(3)->Arg(16)->UseRealTime(); \
    BENCHMARK(bm_pair_enqueue_drain)->Arg(1)->Arg(4)->Arg(8)->Arg(16)->Arg(64)->UseRealTime(); \
    BENCHMARK(bm_pair_spawn_join)->UseRealTime(); \
    BENCHMARK(bm_pair_timer)->UseRealTime(); \
    BENCHMARK(bm_pair_channel)->UseRealTime(); \
    BENCHMARK(bm_pair_channel_try)->UseRealTime(); \
    BENCHMARK(bm_pair_pipe_roundtrip)->UseRealTime()

#endif
