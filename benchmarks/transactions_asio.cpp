/**
 * @file transactions_asio.cpp
 * @brief Use an Asio channel token for exclusive suspended updates and native awaitable deadline races.
 */
#define BOOST_ERROR_CODE_HEADER_ONLY
#include "transactions.h"
#include <boost/asio.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/experimental/channel.hpp>
#include <array>
#include <memory>
#include <variant>

namespace {
namespace asio = boost::asio;
namespace work = paired::transactions;
using token = asio::experimental::channel<void(boost::system::error_code, int)>;

/** @brief Retain exclusive ownership of an account token until the suspended update commits. */
asio::awaitable<void> transfer(int client, int count,
    std::array<std::unique_ptr<token>, work::max_accounts>& locks,
    work::ledger& data, paired::latency& samples) {
    for (int op = 0; op < work::updates; ++op) {
        const auto start = work::clock::now();
        const int index = client % count;
        auto& gate = *locks[index];
        (void)co_await gate.async_receive(asio::use_awaitable);
        // The channel retains ownership across post(), unlike strand serialization alone.
        struct unlock {
            token& gate;
            work::ledger& data;
            bool armed = true;
            ~unlock() {
                if (armed) {
                    if (not gate.try_send(boost::system::error_code{}, 1)) data.failed = true;
                }
            }
        } release{gate, data};
        auto& value = data.accounts[index];
        if (value.busy) data.failed = true;
        value.busy = true;
        const auto debit = value.debit;
        const auto credit = value.credit;
        const int version = value.version;
        co_await asio::post(asio::use_awaitable);
        if (value.debit != debit or value.credit != credit or value.version != version)
            data.failed = true;
        const int amount = 1 + (client * 7 + op) % 17;
        value.debit = debit - amount;
        value.credit = credit + amount;
        ++value.version;
        ++data.completed[client * work::updates + op];
        value.busy = false;
        // Token publication belongs to the measured transaction latency.
        if (not gate.try_send(boost::system::error_code{}, 1)) data.failed = true;
        // Disarm the emergency release after successful publication.
        release.armed = false;
        samples.add(start, work::clock::now());
    }
}

/** @brief Keep the event loop warm while constructing fresh account state for each batch. */
void bm_pair_transaction(benchmark::State& state) {
    asio::io_context context(1);
    paired::latency samples;
    const int count = static_cast<int>(state.range(0));
    for (auto _ : state) {
        context.restart();
        work::ledger data;
        std::array<std::unique_ptr<token>, work::max_accounts> locks;
        for (int i = 0; i < count; ++i) {
            locks[i] = std::make_unique<token>(context, 1);
            if (not locks[i]->try_send(boost::system::error_code{}, 1)) data.failed = true;
        }
        try {
            for (int client = 0; client < work::clients; ++client)
                asio::co_spawn(context, transfer(client, count, locks, data, samples),
                    [&data](std::exception_ptr error) { if (error) data.failed = true; });
            context.run();
        } catch (...) {
            // Drain while callbacks still borrow this batch and the token objects.
            context.run();
            throw;
        }
        bool valid = data.valid(count) and context.stopped();
        for (int i = 0; i < count; ++i) if (not locks[i]->ready()) valid = false;
        if (not valid) {
            state.SkipWithError("Asio suspended transaction invariant failed");
            break;
        }
    }
    paired::items(state, work::total_updates);
    samples.report(state);
}

/** @brief Produce the same cache-hit result or park a stalled upstream operation until cancellation. */
asio::awaitable<int> reply(int id, bool stalled, work::response& result, bool& cancelled) {
    work::branch lifetime(result);
    if (stalled) {
        asio::steady_timer timer(co_await asio::this_coro::executor, std::chrono::hours(1));
        boost::system::error_code error;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, error));
        if (error) {
            cancelled = error == asio::error::operation_aborted and result.expired == 1;
            throw boost::system::system_error(error);
        }
    } else co_await asio::post(asio::use_awaitable);
    ++result.replied;
    co_return id * 17 + 3;
}

/** @brief Run the same deadline budget and mark only a normally completed expiry. */
asio::awaitable<void> budget(bool stalled, work::response& result, bool& cancelled) {
    work::branch lifetime(result);
    asio::steady_timer timer(co_await asio::this_coro::executor,
        stalled ? std::chrono::milliseconds(1) : std::chrono::milliseconds(1000));
    boost::system::error_code error;
    co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, error));
    if (error) {
        cancelled = error == asio::error::operation_aborted and result.replied == 1;
        throw boost::system::system_error(error);
    }
    ++result.expired;
}

/** @brief Await the successful branch and have Asio cancel and join its unused peer. */
asio::awaitable<void> request(int id, bool stalled, work::responses& data, paired::latency& samples) {
    using namespace asio::experimental::awaitable_operators;
    const auto start = work::clock::now();
    auto& result = data.values[id];
    // Asio OR can also succeed after an exception in its peer. Require a real timer cancellation.
    bool cancelled = false;
    auto value = co_await (reply(id, stalled, result, cancelled) || budget(stalled, result, cancelled));
    if (not cancelled) data.failed = true;
    if (value.index() == 0) result.value = std::get<0>(value);
    ++result.completed;
    samples.add(start, work::clock::now());
}

/** @brief Drain every cancellation completion before validating or recycling request storage. */
void bm_pair_deadline(benchmark::State& state) {
    asio::io_context context(1);
    paired::latency samples;
    const bool stalled = state.range(0) != 0;
    for (auto _ : state) {
        context.restart();
        work::responses data;
        try {
            for (int id = 0; id < work::requests; ++id)
                asio::co_spawn(context, request(id, stalled, data, samples),
                    [&data](std::exception_ptr error) { if (error) data.failed = true; });
            context.run();
        } catch (...) {
            context.run();
            throw;
        }
        if (not data.valid(stalled) or not context.stopped()) {
            state.SkipWithError("Asio deadline result or loser retirement failed");
            break;
        }
    }
    paired::items(state, work::requests);
    samples.report(state);
}

ACE_REGISTER_TRANSACTION_BENCHMARKS();
}
