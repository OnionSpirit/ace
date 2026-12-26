/**
 * @file probes.cpp
 * @brief Separate setup, publication and consumption costs hidden by end-to-end ACE workloads.
 */
#include "environment.h"
#include <ace/io.h>
#include <array>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <thread>

namespace {
constexpr int messages = 20000;
constexpr int tasks = 200000;

/// @brief Reject a mislabeled measurement if the dispatcher could not change size.
bool set_runners(benchmark::State& state, int count) {
    ace::cfg::g_config._runners_amount = count;
    if (not ace::reload()) {
        state.SkipWithError("failed to configure the requested runner count");
        return false;
    }
    ace::reset_signal();
    return true;
}

/** @brief Measure deep copies of the same chain without repeating its formatted construction. */
void bm_clone_prepared(benchmark::State& state) {
    ace::io::buffer source;
    for (int i = 0; i < 8; ++i) source.append("chunk {}", i);
    const auto text = source.as<std::string>();
    if (text != "chunk 0chunk 1chunk 2chunk 3chunk 4chunk 5chunk 6chunk 7"
        or source.clone().as<std::string>() != text) {
        state.SkipWithError("invalid clone payload");
        return;
    }
    for (auto _ : state) {
        auto copy = source.clone();
        benchmark::DoNotOptimize(copy);
        if (copy.len() != source.len()) {
            state.SkipWithError("clone length mismatch");
            break;
        }
    }
    state.SetBytesProcessed(state.iterations() * source.len());
}
BENCHMARK(bm_clone_prepared)->UseRealTime();

ace::task send_batch(ace::bus<int>& queue) {
    for (int i = 0; i < messages; ++i) co_await queue.pending_push(i);
}

ace::task receive_batch(ace::bus<int>& queue, int& received) {
    for (int i = 0; i < messages; ++i) {
        if (queue.empty()) co_return;
        if (co_await queue.pull() != i) co_return;
        ++received;
    }
}

/** @brief Time eager publication without charging the sender for draining the queue. */
void bm_pending_send(benchmark::State& state) {
    if (not set_runners(state, 1)) return;
    ace::bus<int> queue;
    for (auto _ : state) {
        ace::schedule(send_batch(queue));
        ace::run();
        state.PauseTiming();
        int received = 0;
        ace::schedule(receive_batch(queue, received));
        ace::run();
        const bool valid = received == messages and queue.empty() and ace::empty();
        state.ResumeTiming();
        if (not valid) {
            state.SkipWithError("pending delivery lost or reordered data");
            break;
        }
    }
    state.SetItemsProcessed(state.iterations() * messages);
}
BENCHMARK(bm_pending_send)->UseRealTime();

ace::task mark(int& slot) { ++slot; co_return; }

/** @brief Isolate selection and insertion, including reclamation of the preceding batch. */
void bm_schedule_submit(benchmark::State& state) {
    if (not set_runners(state, static_cast<int>(state.range(0)))) return;
    std::vector<int> completed(tasks);
    for (auto _ : state) {
        for (auto& slot : completed) ace::schedule(mark(slot));
        state.PauseTiming();
        ace::run();
        bool valid = ace::empty();
        for (auto& slot : completed) {
            if (slot != 1) valid = false;
            slot = 0;
        }
        state.ResumeTiming();
        if (not valid) {
            state.SkipWithError("invalid task count");
            break;
        }
    }
    state.SetItemsProcessed(state.iterations() * tasks);
    set_runners(state, 1);
}
BENCHMARK(bm_schedule_submit)->Arg(1)->Arg(4)->Arg(8)->Arg(16)->Arg(64)->UseRealTime();

/** @brief Keep borrowed observations alive until queued work is drained and workers are joined. */
struct runner_scope {
    explicit runner_scope(int count) {
        ace::cfg::g_config._runners_amount = count;
        if (not ace::reload())
            throw std::runtime_error("probe runner configuration failed");
        ace::reset_signal();
    }

    runner_scope(const runner_scope&) = delete;
    runner_scope& operator=(const runner_scope&) = delete;

    ~runner_scope() noexcept {
        try {
            if (not ace::empty()) ace::run();
        } catch (...) {
            std::terminate();
        }
        ace::cfg::g_config._runners_amount = 1;
        if (not ace::reload()) std::terminate();
        ace::reset_signal();
    }
};

/// @brief Record actual runtime identities so a same-runner no-op cannot masquerade as migration.
ace::task identify_runner(ace::core::runner*& runner, std::thread::id& thread) {
    runner = co_await ace::get_runner{};
    thread = std::this_thread::get_id();
}

/** @brief Validate every continuation on its requested runner while amortizing run startup. */
ace::task migrate_batch(const std::array<ace::core::runner*, 2>& runners,
                        int& completed, bool& valid) {
    constexpr int hops = 20000;
    for (int i = 0; i < hops; ++i) {
        for (int destination : {1, 0}) {
            co_await ace::reattach{runners[destination]};
            if (co_await ace::get_runner{} != runners[destination]) {
                valid = false;
                co_return;
            }
            ++completed;
        }
    }
}

/** @brief Measure 40000 verified handoffs with both runner threads already started. */
void bm_reattach_hops(benchmark::State& state) {
    std::array<ace::core::runner*, 2> targets {};
    std::array<std::thread::id, 2> threads {};
    int completed = 0;
    bool valid = true;
    try {
        // Observation storage outlives scope cleanup even if enqueue or run throws.
        runner_scope runtime(2);
        for (int i = 0; i < 2; ++i)
            ace::schedule(identify_runner(targets[i], threads[i]));
        ace::run();
        if (targets[0] == nullptr or targets[1] == nullptr
            or targets[0] == targets[1] or threads[0] == threads[1]) {
            state.SkipWithError("probe requires two distinct runner threads");
            return;
        }
        auto batch = [&] {
            completed = 0;
            valid = true;
            ace::schedule(migrate_batch(targets, completed, valid), targets[0]);
            ace::run();
            return valid and completed == 40000 and ace::empty();
        };
        if (not batch()) {
            state.SkipWithError("migration warmup lost a handoff or used the wrong runner");
            return;
        }
        for (auto _ : state) {
            if (not batch()) {
                state.SkipWithError("migration lost a handoff or used the wrong runner");
                break;
            }
        }
    } catch (const std::exception& error) {
        state.SkipWithError(error.what());
    }
    state.SetItemsProcessed(state.iterations() * 40000);
}
BENCHMARK(bm_reattach_hops)->UseRealTime();

/// @brief Distinguish an unwoken timer, an early wake and duplicate delivery without a shared hot counter.
struct timer_sample {
    int completed = 0;
    std::int64_t late_ns = 0;
};

/// @brief Observe lateness against the original request rather than the rounded wheel deadline.
ace::task observe_timer(timer_sample& sample) {
    const auto start = std::chrono::steady_clock::now();
    co_await ace::timeout(1ms);
    sample.late_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start - 1ms).count();
    ++sample.completed;
}

/** @brief Measure the full warmed batch and expose average and worst observed timer lateness. */
void bm_timer_lateness(benchmark::State& state) {
    const int count = static_cast<int>(state.range(0));
    std::vector<timer_sample> samples(count);
    double total_late_ns = 0;
    std::int64_t max_late_ns = 0;
    try {
        runner_scope runtime(1);
        auto batch = [&] {
            for (auto& sample : samples) sample = {};
            for (auto& sample : samples) ace::schedule(observe_timer(sample));
            ace::run();
            if (not ace::empty()) return false;
            for (const auto& sample : samples)
                if (sample.completed != 1 or sample.late_ns < 0) return false;
            return true;
        };
        if (not batch()) {
            state.SkipWithError("timer warmup incomplete, duplicated or early");
            return;
        }
        for (auto _ : state) {
            if (not batch()) {
                state.SkipWithError("timer delivery incomplete, duplicated or early");
                break;
            }
            for (const auto& sample : samples) {
                total_late_ns += sample.late_ns;
                if (sample.late_ns > max_late_ns) max_late_ns = sample.late_ns;
            }
        }
    } catch (const std::exception& error) {
        state.SkipWithError(error.what());
    }
    if (state.iterations() != 0)
        state.counters["mean_late_ns"] = total_late_ns / (state.iterations() * count);
    state.counters["max_late_ns"] = static_cast<double>(max_late_ns);
    state.counters["batch"] = count;
    state.SetItemsProcessed(state.iterations() * count);
}
BENCHMARK(bm_timer_lateness)->Arg(1)->Arg(128)->UseRealTime();
}
