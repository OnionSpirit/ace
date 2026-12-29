/**
 * @file transactions.h
 * @brief Shared validation for serialized updates and requests with cancellation deadlines.
 */
#ifndef ACE_BENCHMARKS_TRANSACTIONS_H
#define ACE_BENCHMARKS_TRANSACTIONS_H

#include "paired.h"
#include "latency.h"
#include <array>
#include <chrono>
#include <cstdint>

namespace paired::transactions {
using clock = std::chrono::steady_clock;
inline constexpr int clients = 32;
inline constexpr int updates = 64;
inline constexpr int total_updates = clients * updates;
inline constexpr int max_accounts = 16;
inline constexpr int requests = 32;

/** @brief Two balances and their version expose interleaving across the suspended critical section. */
struct account {
    std::int64_t debit = 1'000'000;
    std::int64_t credit = 1'000'000;
    int version = 0;
    bool busy = false;
};

/** @brief Check every completed update independently of the final conserved sum. */
struct ledger {
    std::array<account, max_accounts> accounts {};
    std::array<int, total_updates> completed {};
    bool failed = false;

    /// @brief A lost update, duplicate transaction or unreleased owner invalidates the batch.
    bool valid(int count) const {
        if (failed) return false;
        for (const int done : completed) if (done != 1) return false;
        for (int i = 0; i < count; ++i) {
            const auto& value = accounts[i];
            std::int64_t amount = 0;
            int versions = 0;
            for (int client = i; client < clients; client += count) {
                for (int op = 0; op < updates; ++op) amount += 1 + (client * 7 + op) % 17;
                versions += updates;
            }
            if (value.busy or value.debit != 1'000'000 - amount
                or value.credit != 1'000'000 + amount or value.version != versions) return false;
        }
        return true;
    }
};

/** @brief Keep each request observable until both competing branches have released their frames. */
struct response {
    int started = 0;
    int retired = 0;
    int replied = 0;
    int expired = 0;
    int completed = 0;
    int value = -1;
};

/** @brief Count frame destruction on success and cancellation without depending on coroutine internals. */
struct branch {
    response& result;
    explicit branch(response& value) : result(value) { ++result.started; }
    branch(const branch&) = delete;
    ~branch() { ++result.retired; }
};

/** @brief Distinguish an asynchronous cache hit from an upstream request that never responds. */
struct responses {
    std::array<response, requests> values {};
    bool failed = false;

    /// @brief A loser must be retired and may never produce a late reply in either scenario.
    bool valid(bool stalled) const {
        if (failed) return false;
        for (int i = 0; i < requests; ++i) {
            const auto& value = values[i];
            if (value.started != 2 or value.retired != 2 or value.completed != 1) return false;
            if (stalled) {
                if (value.replied != 0 or value.expired != 1 or value.value != -1) return false;
            } else {
                if (value.replied != 1 or value.expired != 0 or value.value != i * 17 + 3) return false;
            }
        }
        return true;
    }
};
}

#define ACE_REGISTER_TRANSACTION_BENCHMARKS() \
    BENCHMARK(bm_pair_transaction)->Arg(1)->Arg(16)->UseRealTime(); \
    BENCHMARK(bm_pair_deadline)->Arg(0)->Arg(1)->UseRealTime()

#endif
