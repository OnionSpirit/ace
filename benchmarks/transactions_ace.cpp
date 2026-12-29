/**
 * @file transactions_ace.cpp
 * @brief Measure suspended exclusive updates and native request/deadline races through ACE.
 */
#include "transactions.h"
#include <ace/ace.h>
#include <ace/futures/cutex.h>
#include <ace/futures/timeout.h>
#include <array>
#include <exception>
#include <stdexcept>

namespace {
namespace work = paired::transactions;

/** @brief Restore the single-runner runtime only after all borrowed batch state has drained. */
struct runtime {
    runtime() {
        ace::cfg::g_config._runners_amount = 1;
        if (not ace::reload()) throw std::runtime_error("ACE transaction reload failed");
        ace::reset_signal();
    }
    ~runtime() {
        if (not ace::empty()) ace::run();
        if (not ace::reload()) std::terminate();
        ace::reset_signal();
    }
};

/** @brief Hold the account lock over a suspension before committing its snapshotted values. */
ace::task transfer(int client, int count, std::array<ace::cutex, work::max_accounts>& locks,
                   work::ledger& data, paired::latency& samples) {
    try {
        for (int op = 0; op < work::updates; ++op) {
            const auto start = work::clock::now();
            const int index = client % count;
            auto& value = data.accounts[index];
            ace::guard lock(locks[index]);
            co_await lock.capture();
            if (value.busy) data.failed = true;
            value.busy = true;
            const auto debit = value.debit;
            const auto credit = value.credit;
            const int version = value.version;
            // A handler-serialization primitive alone cannot protect this interval.
            co_await ace::suspend{};
            if (value.debit != debit or value.credit != credit or value.version != version)
                data.failed = true;
            const int amount = 1 + (client * 7 + op) % 17;
            value.debit = debit - amount;
            value.credit = credit + amount;
            ++value.version;
            ++data.completed[client * work::updates + op];
            value.busy = false;
            co_await lock.release();
            samples.add(start, work::clock::now());
        }
    } catch (...) {
        data.failed = true;
    }
}

/** @brief Time a fixed set of stateful transfers on the reused event-loop thread. */
void bm_pair_transaction(benchmark::State& state) {
    runtime owner;
    paired::latency samples;
    const int count = static_cast<int>(state.range(0));
    for (auto _ : state) {
        work::ledger data;
        std::array<ace::cutex, work::max_accounts> locks;
        try {
            for (int client = 0; client < work::clients; ++client)
                ace::schedule(transfer(client, count, locks, data, samples));
            ace::run();
        } catch (...) {
            if (not ace::empty()) ace::run();
            throw;
        }
        if (not data.valid(count) or not ace::empty()) {
            state.SkipWithError("ACE suspended transaction invariant failed");
            break;
        }
    }
    paired::items(state, work::total_updates);
    samples.report(state);
}

/** @brief Produce one result after yielding, or model an upstream operation with no timely response. */
ace::async<int> reply(int id, bool stalled, work::response& result) {
    work::branch lifetime(result);
    if (stalled) co_await ace::timeout(std::chrono::hours(1));
    else co_await ace::suspend{};
    ++result.replied;
    co_return id * 17 + 3;
}

/** @brief Use a short deadline for an unavailable upstream and a generous budget for a cache hit. */
ace::task budget(bool stalled, work::response& result) {
    work::branch lifetime(result);
    co_await ace::timeout(stalled ? std::chrono::milliseconds(1) : std::chrono::milliseconds(1000));
    ++result.expired;
}

/** @brief Complete exactly once and let native OR composition cancel the unused branch. */
ace::task request(int id, bool stalled, work::responses& data, paired::latency& samples) {
    try {
        const auto start = work::clock::now();
        auto& result = data.values[id];
        auto value = co_await (reply(id, stalled, result) or budget(stalled, result));
        if (value) result.value = *value;
        ++result.completed;
        samples.add(start, work::clock::now());
    } catch (...) {
        data.failed = true;
    }
}

/** @brief Include registration, winner selection and loser reclamation in each concurrent request batch. */
void bm_pair_deadline(benchmark::State& state) {
    runtime owner;
    paired::latency samples;
    const bool stalled = state.range(0) != 0;
    for (auto _ : state) {
        work::responses data;
        try {
            for (int id = 0; id < work::requests; ++id)
                ace::schedule(request(id, stalled, data, samples));
            ace::run();
        } catch (...) {
            if (not ace::empty()) ace::run();
            throw;
        }
        if (not data.valid(stalled) or not ace::empty()) {
            state.SkipWithError("ACE deadline result or loser retirement failed");
            break;
        }
    }
    paired::items(state, work::requests);
    samples.report(state);
}

ACE_REGISTER_TRANSACTION_BENCHMARKS();
}
