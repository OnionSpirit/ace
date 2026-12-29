/**
 * @file flow_asio.cpp
 * @brief Run the same pipelines and result aggregation with Boost.Asio coroutines and channels.
 */
#define BOOST_ERROR_CODE_HEADER_ONLY
#include "flow.h"
#include <boost/asio.hpp>
#include <boost/asio/experimental/channel.hpp>
#include <functional>
#include <utility>

namespace {
namespace asio = boost::asio;
/** @brief Close all completion channels on failure so pending peers retire before batch storage disappears. */
struct runtime {
    using task_t = asio::awaitable<void>;
    asio::io_context context{1};
    bool failed = false;
    std::vector<std::function<void()>> close;

    /** @brief Supply bounded asynchronous send and receive using Asio's single-thread experimental channel. */
    template<typename value_t, int capacity>
    struct channel {
        asio::experimental::channel<void(boost::system::error_code, value_t)> values;
        /// @brief Register cancellation while the common batch owns this queue's address.
        explicit channel(runtime& owner) : values(owner.context, capacity) {
            owner.close.push_back([this] {
                // close() alone leaves senders parked when the buffer is full.
                values.cancel();
                values.close();
            });
        }
        /// @brief Retain the complete record while a full queue parks the producer.
        auto send(value_t value) { return values.async_send(boost::system::error_code{}, std::move(value), asio::use_awaitable); }
        /// @brief Wait for the next record without polling an empty queue.
        auto receive() { return values.async_receive(asio::use_awaitable); }
    };

    /// @brief Start children immediately, retaining completion errors instead of discarding detached failures.
    void launch(task_t task) {
        asio::co_spawn(context, std::move(task), [this](std::exception_ptr error) { if (error) fail(); });
    }
    /// @brief Require every fanout child to return control before computing its response.
    auto yield() { return asio::post(context, asio::use_awaitable); }
    /// @brief Restart the reused event loop and run until all borrowing operations finish.
    void run() { context.restart(); context.run(); }
    /// @brief Unblock pending senders and receivers so failures cannot strand the event loop.
    void fail() {
        if (failed) return;
        failed = true;
        for (auto& channel : close) channel();
    }

    /// @brief Finish cancellations before forgetting the borrowed channel addresses.
    void finish() noexcept {
        try {
            context.restart();
            context.run();
            close.clear();
        } catch (...) { std::terminate(); }
    }
};

/// @brief Compare low-buffering and burst-buffering processing with identical byte transformations.
void bm_pair_pipeline(benchmark::State& state) {
    if (state.range(0) == 1) paired::flow::measure_pipeline<runtime, 1>(state);
    else paired::flow::measure_pipeline<runtime, 64>(state);
}
BENCHMARK(bm_pair_pipeline)->Arg(1)->Arg(64)->UseRealTime();

/// @brief Aggregate two or eight asynchronous service results for each of 128 in-flight requests.
void bm_pair_fanout(benchmark::State& state) { paired::flow::measure_fanout<runtime>(state); }
BENCHMARK(bm_pair_fanout)->Arg(2)->Arg(8)->UseRealTime();
}
