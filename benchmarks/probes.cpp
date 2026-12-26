/**
 * @file probes.cpp
 * @brief Separate setup, publication and consumption costs hidden by end-to-end ACE workloads.
 */
#include "environment.h"
#include <ace/io.h>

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
}
