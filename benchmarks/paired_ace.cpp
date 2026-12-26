/**
 * @file paired_ace.cpp
 * @brief ACE half of the coroutine workloads defined in paired.h.
 *
 * Native spawn/join, bounded SPSC pending_push/pull and io_uring queries are
 * intentionally measured as public APIs. Asio uses co_spawn/use_awaitable,
 * experimental::channel and its POSIX descriptor reactor for the same work.
 */
#include "paired.h"
#include <ace/ace.h>
#include <ace/futures/channel.h>
#include <ace/futures/spawn.h>
#include <ace/futures/timeout.h>
#include <ace/io.h>
#include <vector>

namespace {
using channel_type = ace::futures::channel<int,
    ace::futures::allocation_type::e_static,
    ace::futures::access_mode::e_spsc, paired::channel_capacity>;

/// @brief Applies configuration only through the supported runtime interface.
void runners(int count) {
    ace::cfg::g_config._runners_amount = count;
    if (not ace::reload()) throw std::runtime_error("ACE reload failed");
    ace::reset_signal();
}

ace::async<int> nested(int depth, int value) {
    if (depth == 0) co_return value;
    co_return co_await nested(depth - 1, value);
}

ace::task nested_batch(int depth, paired::result& result) {
    for (int i = 0; i < paired::operations; ++i)
        result.add(co_await nested(depth, i));
}

ace::task empty_task(int& completed) { ++completed; co_return; }

ace::task spawn_batch(paired::result& result) {
    for (int i = 0; i < paired::operations; ++i) {
        auto handle = co_await ace::spawn(nested(0, i));
        const auto value = co_await handle.join();
        if (not value.has_value()) { result.valid = false; co_return; }
        result.add(*value);
    }
}

ace::task timer_task(int id, paired::result& result) {
    co_await ace::timeout(std::chrono::milliseconds(1));
    result.add(id);
}

template<bool try_first>
ace::task producer(channel_type& channel, int& completed) {
    for (int i = 0; i < paired::operations; ++i) {
        if constexpr (try_first) {
            if (channel.push(i)) {
                ++completed;
                continue;
            }
        }
        co_await channel.pending_push(i);
        ++completed;
    }
}

template<bool try_first>
ace::task consumer(channel_type& channel, paired::result& result) {
    for (int i = 0; i < paired::operations; ++i) {
        // ACE already checks the queue synchronously in pull().await_ready().
        const int value = co_await channel.pull();
        if (value != i) result.valid = false;
        result.add(value);
    }
}

ace::task pipe_worker(paired::pipe_pair& pipe, paired::result& result) {
    if (not ace::services::kernel_controller::available()) {
        result.valid = false;
        co_return;
    }
    for (int i = 0; i < paired::pipe_messages; ++i) {
        const auto sent = paired::payload(i);
        std::array<unsigned char, paired::payload_size> received {};
        std::size_t offset = 0;
        while (offset < sent.size()) {
            const int n = co_await ace::io::write_query(pipe.fd[1],
                sent.data() + offset, static_cast<unsigned>(sent.size() - offset));
            if (n <= 0) { result.valid = false; co_return; }
            offset += n;
        }
        offset = 0;
        while (offset < received.size()) {
            const int n = co_await ace::io::read_query(pipe.fd[0],
                received.data() + offset, static_cast<unsigned>(received.size() - offset));
            if (n <= 0) { result.valid = false; co_return; }
            offset += n;
        }
        if (sent != received) result.valid = false;
        result.add(i);
    }
}

/// @brief Checks dispatcher quiescence as well as payload integrity.
bool checked(benchmark::State& state, const paired::result& result, int count) {
    if (not result.matches(count, paired::sum_to(count)) or not ace::empty()) {
        state.SkipWithError("Incomplete/invalid ACE batch (I/O requires io_uring)");
        return false;
    }
    return true;
}

static void bm_pair_nested_await(benchmark::State& state) {
    runners(1);
    for (auto _ : state) {
        paired::result result;
        ace::schedule(nested_batch(static_cast<int>(state.range(0)), result));
        ace::run();
        if (not checked(state, result, paired::operations)) break;
    }
    paired::items(state, paired::operations);
}

static void bm_pair_enqueue_drain(benchmark::State& state) {
    runners(1);
    for (auto _ : state) {
        try {
            std::vector<int> completed(paired::queued_tasks, 0);
            runners(static_cast<int>(state.range(0)));
            try {
                for (int& value : completed) ace::schedule(empty_task(value));
                ace::run();
            } catch (...) {
                // A failed worker startup leaves the batch queued. Retry while
                // its slots still exist. Never run another batch over stale references.
                if (not ace::empty()) {
                    try { ace::run(); } catch (...) { std::terminate(); }
                }
                runners(1);
                throw;
            }
            bool valid = ace::empty();
            runners(1);
            for (int value : completed) if (value != 1) valid = false;
            if (not valid) { state.SkipWithError("ACE task loss/duplication"); break; }
        } catch (const std::exception& error) {
            state.SkipWithError(error.what());
            break;
        }
    }
    paired::items(state, paired::queued_tasks);
}

static void bm_pair_spawn_join(benchmark::State& state) {
    runners(1);
    for (auto _ : state) {
        paired::result result;
        ace::schedule(spawn_batch(result));
        ace::run();
        if (not checked(state, result, paired::operations)) break;
    }
    paired::items(state, paired::operations);
}

static void bm_pair_timer(benchmark::State& state) {
    runners(1);
    for (auto _ : state) {
        paired::result result;
        for (int i = 0; i < paired::timer_count; ++i) ace::schedule(timer_task(i, result));
        ace::run();
        if (not checked(state, result, paired::timer_count)) break;
    }
    paired::items(state, paired::timer_count);
}

template<bool try_first>
void channel_batch(benchmark::State& state) {
    runners(1);
    for (auto _ : state) {
        channel_type channel;
        paired::result result;
        int sent = 0;
        ace::schedule(consumer<try_first>(channel, result));
        ace::schedule(producer<try_first>(channel, sent));
        ace::run();
        if (sent != paired::operations) result.valid = false;
        if (not channel.empty()) result.valid = false;
        if (not checked(state, result, paired::operations)) break;
    }
    paired::items(state, paired::operations);
}

/// @brief Compare the cost of always requesting asynchronous delivery.
void bm_pair_channel(benchmark::State& state) { channel_batch<false>(state); }

/// @brief Give each side a nonblocking fast path before paying for suspension.
void bm_pair_channel_try(benchmark::State& state) { channel_batch<true>(state); }

static void bm_pair_pipe_roundtrip(benchmark::State& state) {
    runners(1);
    for (auto _ : state) {
        paired::pipe_pair pipe;
        paired::result result;
        ace::schedule(pipe_worker(pipe, result));
        ace::run();
        if (not checked(state, result, paired::pipe_messages)) break;
    }
    paired::items(state, paired::pipe_messages);
    state.SetBytesProcessed(state.iterations() * paired::pipe_messages * paired::payload_size);
}
ACE_REGISTER_PAIRED_BENCHMARKS();
}
