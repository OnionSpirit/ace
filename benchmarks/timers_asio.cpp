/**
 * @file timers_asio.cpp
 * @brief Measure complete warmed Boost.Asio timer batches with the same requests and validation as ACE.
 */
#define BOOST_ERROR_CODE_HEADER_ONLY
#include "timers.h"
#include "timer_post.h"
#include <boost/asio.hpp>
#include <exception>

namespace {
namespace asio = boost::asio;

/** @brief Preserve one identifier and detect early delivery against the original relative request. */
template<bool spread>
asio::awaitable<void> wait_timer(int id, paired::timers::batch& results) {
    const auto duration = paired::timers::delay<spread>(id);
    const auto start = std::chrono::steady_clock::now();
    asio::steady_timer timer(co_await asio::this_coro::executor);
    timer.expires_after(duration);
    co_await timer.async_wait(asio::use_awaitable);
    auto& value = results.samples[id];
    value.late_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start - duration).count();
    ++value.completed;
}

/** @brief Include native coroutine creation, registration, waiting and validation in each timed batch. */
template<bool spread>
void measure_timers(benchmark::State& state) {
    const int count = static_cast<int>(state.range(0));
    paired::timers::statistics measured;
    try {
        paired::timers::batch results(count);
        // Context teardown destroys pending operations before their borrowed result slots.
        asio::io_context context(1);
        auto run_batch = [&] {
            context.restart();
            results.reset();
            for (int id = 0; id < count; ++id) {
                asio::co_spawn(context, wait_timer<spread>(id, results),
                    [&results](std::exception_ptr error) {
                        if (error) results.failed = true;
                    });
            }
            context.run();
            return context.stopped();
        };
        paired::timers::statistics warmup;
        if (not run_batch() or not warmup.collect(results)) {
            state.SkipWithError("Asio timer warmup failed, incomplete, duplicated or early");
            return;
        }
        for (auto _ : state) {
            if (not run_batch() or not measured.collect(results)) {
                state.SkipWithError("Asio timer batch failed, incomplete, duplicated or early");
                break;
            }
        }
    } catch (const std::exception& error) {
        state.SkipWithError(error.what());
    }
    measured.report(state, count);
}

/// @brief Expose uniform one-millisecond timer populations without changing the original timer pair.
void bm_pair_timer_batch(benchmark::State& state) { measure_timers<false>(state); }

/// @brief Exercise mixed one-to-sixteen-millisecond deadlines in varied registration order.
void bm_pair_timer_spread(benchmark::State& state) { measure_timers<true>(state); }

using paired::timers::churn;

/** @brief Keep pending timers in their coroutine frames until cancellation is acknowledged. */
struct cancel_batch {
    std::vector<asio::steady_timer*> timers;
    asio::io_context context{1}; ///< Destroy pending frames before the borrowed pointer slots.

    explicit cancel_batch(int count) : timers(count) {}

    /// @brief Publish the timer while its wait is active and require operation_aborted on return.
    asio::awaitable<void> wait(churn& result, int id) {
        if (result.failed) co_return;
        asio::steady_timer timer(co_await asio::this_coro::executor, result.expires(id));
        // A throwing async_wait can destroy the frame before co_spawn posts its completion.
        struct reset {
            asio::steady_timer*& slot;
            ~reset() { slot = nullptr; }
        } active{timers[id]};
        timers[id] = &timer;
        ++result.started;
        boost::system::error_code error;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, error));
        if (error != asio::error::operation_aborted) result.failed = true;
        ++result.retired[id];
    }

    /// @brief Include timer lifetime, queued cancellation completions and teardown in the batch.
    void run(churn& result) {
        context.restart();
        for (int id = 0; id < static_cast<int>(timers.size()); ++id) {
            asio::co_spawn(context, wait(result, id), [&result](std::exception_ptr error) {
                if (error) result.failed = true;
            });
        }
        asio::post(context, [&] {
            result.armed = churn::clock::now();
            if (result.started != static_cast<int>(timers.size())) result.failed = true;
            for (auto* timer : timers)
                if (not timer or timer->cancel() != 1) result.failed = true;
            result.canceled = churn::clock::now();
        });
        result.start = churn::clock::now();
        context.run();
        if (not context.stopped()) result.failed = true;
    }
};

/// @brief Compare complete batches of waits canceled through steady_timer.
void bm_pair_timer_churn(benchmark::State& state) { paired::timers::measure_churn<cancel_batch>(state); }

ACE_REGISTER_TIMER_BENCHMARKS();

namespace submissions = paired::timer_post;

/** @brief Destroy queued operations before the caller releases observation storage. */
struct post_batch {
    asio::io_context context{1}; ///< One event-loop thread, with a separate external publisher.

    /// @brief Trigger the helper from the waiting coroutine and preserve the original request time.
    static asio::awaitable<void> wait(submissions::batch& results) {
        asio::steady_timer timer(co_await asio::this_coro::executor);
        results.start();
        timer.expires_after(submissions::duration);
        co_await timer.async_wait(asio::use_awaitable);
        results.finish_timer();
    }

    /// @brief Enter one externally submitted task and retain its original identifier.
    static asio::awaitable<void> delivery(submissions::batch& results, int id, submissions::clock::time_point published) {
        results.deliver(id, published);
        co_return;
    }

    /// @brief Surface asynchronous setup and completion failures in the batch validation.
    static auto completion(submissions::batch& results) {
        return [&results](std::exception_ptr error) {
            if (error) results.failed.store(true, std::memory_order_relaxed);
        };
    }

    /// @brief Queue the timer before creating the external publisher.
    void begin(submissions::batch& results) {
        if (context.stopped()) context.restart();
        asio::co_spawn(context, wait(results), completion(results));
    }

    /// @brief Publish one coroutine through Asio's thread-safe executor entry point.
    void post(submissions::batch& results, int id, submissions::clock::time_point published) {
        asio::co_spawn(context, delivery(results, id, published), completion(results));
    }

    /// @brief Restart after a late publication and drain every operation already submitted.
    void drain() {
        if (context.stopped()) context.restart();
        context.run();
    }
};

/// @brief Compare complete batches while reporting latency of sixteen external coroutine deliveries.
void bm_pair_timer_post(benchmark::State& state) { submissions::measure<post_batch>(state); }
BENCHMARK(bm_pair_timer_post)->UseRealTime();
}
