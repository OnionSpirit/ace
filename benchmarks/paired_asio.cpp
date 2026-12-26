/**
 * @file paired_asio.cpp
 * @brief Boost.Asio-only half of the coroutine workloads defined in paired.h.
 *
 * Uses header-only Boost.Asio and the standard library, without Beast or other
 * Boost components. Completion handlers only collect uncaught exceptions; all
 * measured application work uses awaitable coroutines. Single-threaded channel
 * topology matches ACE's bounded SPSC queue, with backpressure on both sides.
 */
#define BOOST_ERROR_CODE_HEADER_ONLY
#include "paired.h"
#include <boost/asio.hpp>
#include <boost/asio/experimental/channel.hpp>
#include <atomic>
#include <latch>
#include <thread>
#include <vector>

namespace {
namespace asio = boost::asio;
using asio::awaitable;
using asio::use_awaitable;
using channel_type = asio::experimental::channel<void(boost::system::error_code, int)>;

/** @brief Collects coroutine failures after run/join rather than discarding them. */
struct errors {
    std::atomic<bool> failed {false};
    void operator()(std::exception_ptr error) {
        if (error) failed.store(true, std::memory_order_relaxed);
    }
};

awaitable<int> nested(int depth, int value) {
    if (depth == 0) co_return value;
    co_return co_await nested(depth - 1, value);
}

awaitable<void> nested_batch(int depth, paired::result& result) {
    for (int i = 0; i < paired::operations; ++i)
        result.add(co_await nested(depth, i));
}

awaitable<void> empty_task(int& completed) { ++completed; co_return; }

awaitable<void> spawn_batch(paired::result& result) {
    const auto executor = co_await asio::this_coro::executor;
    for (int i = 0; i < paired::operations; ++i)
        result.add(co_await asio::co_spawn(executor, nested(0, i), use_awaitable));
}

awaitable<void> timer_task(int id, paired::result& result) {
    asio::steady_timer timer(co_await asio::this_coro::executor);
    timer.expires_after(std::chrono::milliseconds(1));
    co_await timer.async_wait(use_awaitable);
    result.add(id);
}

template<bool try_first>
awaitable<void> producer(channel_type& channel, int& completed) {
    for (int i = 0; i < paired::operations; ++i) {
        if constexpr (try_first) {
            if (channel.try_send(boost::system::error_code{}, i)) {
                ++completed;
                continue;
            }
        }
        co_await channel.async_send(boost::system::error_code{}, i, use_awaitable);
        ++completed;
    }
}

template<bool try_first>
awaitable<void> consumer(channel_type& channel, paired::result& result) {
    for (int i = 0; i < paired::operations; ++i) {
        int value = 0;
        bool received = false;
        if constexpr (try_first) {
            received = channel.try_receive([&](boost::system::error_code ec, int message) {
                if (ec) result.valid = false;
                value = message;
            });
        }
        if (not received) value = co_await channel.async_receive(use_awaitable);
        if (value != i) result.valid = false;
        result.add(value);
    }
}

awaitable<void> pipe_worker(asio::posix::stream_descriptor& reader,
    asio::posix::stream_descriptor& writer, paired::result& result) {
    for (int i = 0; i < paired::pipe_messages; ++i) {
        const auto sent = paired::payload(i);
        std::array<unsigned char, paired::payload_size> received {};
        std::size_t offset = 0;
        while (offset < sent.size()) {
            const auto n = co_await writer.async_write_some(
                asio::buffer(sent.data() + offset, sent.size() - offset), use_awaitable);
            if (n == 0) { result.valid = false; co_return; }
            offset += n;
        }
        offset = 0;
        while (offset < received.size()) {
            const auto n = co_await reader.async_read_some(
                asio::buffer(received.data() + offset, received.size() - offset), use_awaitable);
            if (n == 0) { result.valid = false; co_return; }
            offset += n;
        }
        if (sent != received) result.valid = false;
        result.add(i);
    }
}

bool checked(benchmark::State& state, const paired::result& result,
    int count, const errors& error) {
    if (not result.matches(count, paired::sum_to(count)) or error.failed.load()) {
        state.SkipWithError("Incomplete/invalid Asio coroutine batch");
        return false;
    }
    return true;
}

static void bm_pair_nested_await(benchmark::State& state) {
    asio::io_context context(1);
    for (auto _ : state) {
        context.restart();
        paired::result result;
        errors error;
        asio::co_spawn(context, nested_batch(static_cast<int>(state.range(0)), result), std::ref(error));
        context.run();
        if (not checked(state, result, paired::operations, error)) break;
    }
    paired::items(state, paired::operations);
}

static void bm_pair_enqueue_drain(benchmark::State& state) {
    for (auto _ : state) {
        const int count = static_cast<int>(state.range(0));
        asio::io_context context(count);
        errors error;
        std::vector<int> completed(paired::queued_tasks, 0);
        for (int& value : completed)
            asio::co_spawn(context, empty_task(value), std::ref(error));
        std::vector<std::jthread> workers;
        std::latch start(1);
        try {
            for (int i = 1; i < count; ++i)
                workers.emplace_back([&context, &start] {
                    start.wait();
                    context.run();
                });
        } catch (...) {
            // Release already-created workers before jthread destruction joins.
            start.count_down();
            workers.clear();
            throw;
        }
        start.count_down();
        context.run();
        // Joining is timed, as is ACE reload(1) stopping persistent workers.
        workers.clear();
        bool valid = not error.failed.load();
        for (int value : completed) if (value != 1) valid = false;
        if (not valid) { state.SkipWithError("Asio task loss/duplication"); break; }
    }
    paired::items(state, paired::queued_tasks);
}

static void bm_pair_spawn_join(benchmark::State& state) {
    asio::io_context context(1);
    for (auto _ : state) {
        context.restart();
        paired::result result;
        errors error;
        asio::co_spawn(context, spawn_batch(result), std::ref(error));
        context.run();
        if (not checked(state, result, paired::operations, error)) break;
    }
    paired::items(state, paired::operations);
}

static void bm_pair_timer(benchmark::State& state) {
    asio::io_context context(1);
    for (auto _ : state) {
        context.restart();
        paired::result result;
        errors error;
        for (int i = 0; i < paired::timer_count; ++i)
            asio::co_spawn(context, timer_task(i, result), std::ref(error));
        context.run();
        if (not checked(state, result, paired::timer_count, error)) break;
    }
    paired::items(state, paired::timer_count);
}

template<bool try_first>
void channel_batch(benchmark::State& state) {
    asio::io_context context(1);
    for (auto _ : state) {
        context.restart();
        channel_type channel(context, paired::channel_capacity);
        paired::result result;
        int sent = 0;
        errors error;
        asio::co_spawn(context, consumer<try_first>(channel, result), std::ref(error));
        asio::co_spawn(context, producer<try_first>(channel, sent), std::ref(error));
        context.run();
        if (sent != paired::operations) result.valid = false;
        if (channel.ready()) result.valid = false;
        if (not checked(state, result, paired::operations, error)) break;
    }
    paired::items(state, paired::operations);
}

/// @brief Compare the cost of always requesting asynchronous delivery.
void bm_pair_channel(benchmark::State& state) { channel_batch<false>(state); }

/// @brief Give each side a nonblocking fast path before paying for suspension.
void bm_pair_channel_try(benchmark::State& state) { channel_batch<true>(state); }

static void bm_pair_pipe_roundtrip(benchmark::State& state) {
    asio::io_context context(1);
    for (auto _ : state) {
        context.restart();
        paired::pipe_pair pipe;
        // Transfer descriptor ownership so no destructor can double-close it.
        asio::posix::stream_descriptor reader(context, pipe.fd[0]);
        pipe.fd[0] = -1;
        asio::posix::stream_descriptor writer(context, pipe.fd[1]);
        pipe.fd[1] = -1;
        paired::result result;
        errors error;
        asio::co_spawn(context, pipe_worker(reader, writer, result), std::ref(error));
        context.run();
        if (not checked(state, result, paired::pipe_messages, error)) break;
    }
    paired::items(state, paired::pipe_messages);
    state.SetBytesProcessed(state.iterations() * paired::pipe_messages * paired::payload_size);
}
ACE_REGISTER_PAIRED_BENCHMARKS();
}
