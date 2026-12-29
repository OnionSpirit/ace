/**
 * @file workloads.h
 * @brief Keep the measured I/O batches identical while allowing native completion mechanisms.
 */
#ifndef ACE_BENCHMARKS_WORKLOADS_H
#define ACE_BENCHMARKS_WORKLOADS_H

#include "paired.h"
#include "rpc.h"
#include "storage.h"
#include <optional>

namespace paired {
/// @brief Keep file creation and first-use service initialization outside the measurement.
inline void measure_reads(benchmark::State& state, auto& reader) {
    auto& data = reader.data;
    latency samples;
    if (not reader.run(nullptr)) {
        state.SkipWithError("File read warmup failed");
        return;
    }
    for (auto _ : state) {
        data.next();
        if (not reader.run(&samples)) {
            state.SkipWithError("Incomplete or corrupt file read");
            break;
        }
    }
    items(state, data.count());
    state.SetBytesProcessed(state.iterations() * data.count() * data.size);
    samples.report(state);
}

/**
 * @brief Time full batches on established sockets after draining a complete warmup.
 * @param state Benchmark arguments identify session count and response size.
 * @param batch Borrowed descriptors and validation state shared by all peers.
 * @param run Drain both endpoints, including their final send completions.
 */
inline void measure_rpc(benchmark::State& state, rpc::session& batch, auto run) {
    if (not run(batch)) {
        state.SkipWithError("Invalid RPC warmup");
        return;
    }
    latency samples;
    batch.samples = &samples;
    for (auto _ : state) {
        if (not run(batch)) {
            state.SkipWithError("Incomplete or invalid RPC batch");
            break;
        }
    }
    batch.samples = nullptr;
    items(state, rpc::requests);
    state.SetBytesProcessed(state.iterations() * rpc::requests * (rpc::header_size * 2 + state.range(1)));
    samples.report(state);
}
}

#define ACE_REGISTER_IO_WORKLOADS() \
    BENCHMARK(bm_pair_rpc)->Args({1, 64})->Args({16, 64})->Args({1, 4096})->Args({16, 4096})->UseRealTime(); \
    BENCHMARK(bm_pair_rpc_scatter)->Args({1, 64})->Args({16, 64})->Args({1, 4096})->Args({16, 4096})->UseRealTime(); \
    BENCHMARK(bm_pair_rpc_file)->Args({1, 4096})->Args({16, 4096})->UseRealTime(); \
    BENCHMARK(bm_pair_file_read)->Args({4096, 1})->Args({4096, 16})->Args({65536, 1})->Args({65536, 16})->UseRealTime()

#endif
