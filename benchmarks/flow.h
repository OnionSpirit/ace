/**
 * @file flow.h
 * @brief Share message-processing contracts so both runtimes perform the same application work.
 */
#ifndef ACE_BENCHMARKS_FLOW_H
#define ACE_BENCHMARKS_FLOW_H

#include "paired.h"
#include "latency.h"
#include <array>
#include <bit>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <memory>
#include <vector>

namespace paired::flow {
using clock = std::chrono::steady_clock;
inline constexpr int messages = 1024;
inline constexpr int requests = 128;

/** @brief Keep the identifier and admission time with the payload across all pipeline stages. */
struct message {
    int id {};
    clock::time_point admitted {};
    std::array<std::uint64_t, 8> words {};
};

/// @brief Derive deterministic input words so stale or reordered messages cannot pass validation.
inline std::uint64_t input(int id, int word) {
    return std::uint64_t(id + 1) * 0x9e3779b97f4a7c15ULL + std::uint64_t(word);
}

/// @brief Model a record transformation whose output is checked independently at the sink.
inline std::uint64_t transformed(std::uint64_t word) {
    return std::rotl(word ^ 0xa5a5a5a5a5a5a5a5ULL, 17) * 0xbf58476d1ce4e5b9ULL;
}

/**
 * @brief Own every pipeline channel until all four borrowing tasks have completed or been canceled.
 * @tparam runtime_t Native coroutine, channel and submission adapter.
 * @tparam capacity Maximum buffered records at each processing stage.
 */
template<typename runtime_t, int capacity>
struct pipeline {
    typename runtime_t::template channel<message, capacity> encoded, decoded, output;
    std::array<int, 4> completed {};
    bool valid = true;
    paired::latency* samples;

    /// @brief Keep the same queue capacity at every stage and optionally record completed message latency.
    pipeline(runtime_t& runtime, paired::latency* observations)
        : encoded(runtime), decoded(runtime), output(runtime), samples(observations) {}

    /// @brief Admit one message before waiting for space, exposing queueing delay under backpressure.
    static typename runtime_t::task_t produce(runtime_t& runtime, pipeline& batch) {
        try {
            for (int id = 0; id < messages; ++id) {
                message value;
                value.admitted = clock::now();
                value.id = id;
                for (int k = 0; k < 8; ++k) value.words[k] = input(id, k);
                co_await batch.encoded.send(std::move(value));
                ++batch.completed[0];
            }
        } catch (...) { runtime.fail(); }
    }

    /// @brief Decode each word and forward the full record through a bounded second queue.
    static typename runtime_t::task_t decode(runtime_t& runtime, pipeline& batch) {
        try {
            for (int id = 0; id < messages; ++id) {
                auto value = co_await batch.encoded.receive();
                if (value.id != id) batch.valid = false;
                for (auto& word : value.words) word ^= 0xa5a5a5a5a5a5a5a5ULL;
                co_await batch.decoded.send(std::move(value));
                ++batch.completed[1];
            }
        } catch (...) { runtime.fail(); }
    }

    /// @brief Transform decoded records while allowing the sink to impose backpressure.
    static typename runtime_t::task_t transform(runtime_t& runtime, pipeline& batch) {
        try {
            for (int id = 0; id < messages; ++id) {
                auto value = co_await batch.decoded.receive();
                if (value.id != id) batch.valid = false;
                for (auto& word : value.words) word = std::rotl(word, 17) * 0xbf58476d1ce4e5b9ULL;
                co_await batch.output.send(std::move(value));
                ++batch.completed[2];
            }
        } catch (...) { runtime.fail(); }
    }

    /// @brief Check every record and record admission-to-result latency after all three queue transfers.
    static typename runtime_t::task_t consume(runtime_t& runtime, pipeline& batch) {
        try {
            for (int id = 0; id < messages; ++id) {
                const auto value = co_await batch.output.receive();
                if (value.id != id) batch.valid = false;
                for (int k = 0; k < 8; ++k)
                    if (value.words[k] != transformed(input(id, k))) batch.valid = false;
                if (batch.samples) batch.samples->add(value.admitted, clock::now());
                ++batch.completed[3];
            }
        } catch (...) { runtime.fail(); }
    }

    /// @brief Start the consumers first so a capacity-one pipeline necessarily exercises parked operations.
    void start(runtime_t& runtime) {
        runtime.launch(consume(runtime, *this));
        runtime.launch(transform(runtime, *this));
        runtime.launch(decode(runtime, *this));
        runtime.launch(produce(runtime, *this));
    }

    /// @brief Reject lost, duplicated, reordered or partially processed messages.
    bool matches() const {
        return valid and completed == std::array<int, 4>{messages, messages, messages, messages};
    }
};

/** @brief Preserve the child identity so aggregation checks every branch exactly once. */
struct reply { int branch {}; std::uint64_t value {}; };

/// @brief Produce a deterministic service result, independent of its completion order.
inline std::uint64_t service_value(int request, int branch) {
    return transformed(input(request, branch));
}

/**
 * @brief Keep completion queues alive until all concurrently running requests and children retire.
 * @tparam runtime_t Native coroutine, channel and submission adapter.
 */
template<typename runtime_t>
struct fanout {
    using channel_t = typename runtime_t::template channel<reply, 8>;
    std::vector<std::unique_ptr<channel_t>> results;
    int branches;
    int completed {};
    int children {};
    bool valid = true;
    paired::latency* samples;

    /// @brief Allocate one completion queue per logical request before any child can borrow it.
    fanout(runtime_t& runtime, int count, paired::latency* observations)
        : branches(count), samples(observations) {
        results.reserve(requests);
        for (int id = 0; id < requests; ++id) results.push_back(std::make_unique<channel_t>(runtime));
    }

    /// @brief Force an asynchronous boundary before producing one independently identifiable result.
    static typename runtime_t::task_t child(runtime_t& runtime, fanout& batch, int id, int branch) {
        try {
            co_await runtime.yield();
            co_await batch.results[id]->send(reply{branch, service_value(id, branch)});
            ++batch.children;
        } catch (...) { runtime.fail(); }
    }

    /// @brief Start every child before collecting replies, as an application aggregates parallel services.
    static typename runtime_t::task_t request(runtime_t& runtime, fanout& batch, int id) {
        try {
            const auto admitted = clock::now();
            for (int branch = 0; branch < batch.branches; ++branch)
                runtime.launch(child(runtime, batch, id, branch));
            unsigned seen = 0;
            std::uint64_t actual = 0, expected = 0;
            for (int branch = 0; branch < batch.branches; ++branch) {
                const auto value = co_await batch.results[id]->receive();
                if (value.branch < 0 or value.branch >= batch.branches) batch.valid = false;
                else {
                    const unsigned bit = 1u << value.branch;
                    if ((seen & bit) != 0) batch.valid = false;
                    seen |= bit;
                    if (value.value != service_value(id, value.branch)) batch.valid = false;
                }
                actual += value.value;
                expected += service_value(id, branch);
            }
            if (actual != expected or seen != (1u << batch.branches) - 1) batch.valid = false;
            if (batch.samples) batch.samples->add(admitted, clock::now());
            ++batch.completed;
        } catch (...) { runtime.fail(); }
    }

    /// @brief Submit the same number of in-flight logical requests to each single-thread runtime.
    void start(runtime_t& runtime) {
        for (int id = 0; id < requests; ++id) runtime.launch(request(runtime, *this, id));
    }

    /// @brief Require every request and every yielded child to finish before accepting its timings.
    bool matches() const {
        return valid and completed == requests and children == requests * branches;
    }
};

/**
 * @brief Cancel and drain borrowing tasks before the channels and results leave scope, including on exceptions.
 * @tparam runtime_t Adapter responsible for retiring all borrowing tasks.
 */
template<typename runtime_t>
struct drain {
    runtime_t& runtime;
    ~drain() { runtime.finish(); }
};

/** @brief Time a fresh validated message pipeline on an already configured single-thread runtime. */
template<typename runtime_t, int capacity>
void measure_pipeline(benchmark::State& state) {
    paired::latency samples;
    try {
        runtime_t runtime;
        auto run = [&](paired::latency* observations) {
            pipeline<runtime_t, capacity> batch(runtime, observations);
            drain<runtime_t> cleanup{runtime};
            try {
                batch.start(runtime);
                runtime.run();
            } catch (...) {
                runtime.fail();
                throw;
            }
            return not runtime.failed and batch.matches();
        };
        if (not run(nullptr)) { state.SkipWithError("invalid pipeline warmup"); return; }
        for (auto _ : state)
            if (not run(&samples)) { state.SkipWithError("invalid pipeline result"); break; }
    } catch (const std::exception& error) { state.SkipWithError(error.what()); }
    paired::items(state, messages);
    if (not state.skipped()) samples.report(state);
}

/** @brief Include request, child and completion-queue lifetimes in the cost of one concurrent fanout batch. */
template<typename runtime_t>
void measure_fanout(benchmark::State& state) {
    paired::latency samples;
    try {
        runtime_t runtime;
        auto run = [&](paired::latency* observations) {
            fanout<runtime_t> batch(runtime, static_cast<int>(state.range(0)), observations);
            drain<runtime_t> cleanup{runtime};
            try {
                batch.start(runtime);
                runtime.run();
            } catch (...) {
                runtime.fail();
                throw;
            }
            return not runtime.failed and batch.matches();
        };
        if (not run(nullptr)) { state.SkipWithError("invalid fanout warmup"); return; }
        for (auto _ : state)
            if (not run(&samples)) { state.SkipWithError("invalid fanout result"); break; }
    } catch (const std::exception& error) { state.SkipWithError(error.what()); }
    paired::items(state, requests);
    if (not state.skipped()) samples.report(state);
}
}
#endif
