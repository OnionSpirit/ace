#include <gtest/gtest.h>
#include <chrono>
#include <cstdint>
#include <map>
#include <string>

#include "../benchmarks/latency.h"
#include "../benchmarks/rpc.h"
#include "../benchmarks/storage.h"

namespace {
using namespace std::chrono_literals;

/// @brief Drive the shared protocol synchronously to force short transfers without a kernel race.
struct fragmented_stream {
    struct task_t {
        struct promise_type {
            task_t get_return_object() { return {}; }
            std::suspend_never initial_suspend() noexcept { return {}; }
            std::suspend_never final_suspend() noexcept { return {}; }
            void return_void() {}
            void unhandled_exception() { std::terminate(); }
        };
    };
    struct result : std::suspend_never {
        std::size_t count;
        std::size_t await_resume() const { return count; }
    };
    std::vector<unsigned char> input, output;
    std::size_t cursor = 0;
    result read(unsigned char* bytes, std::size_t size) {
        const auto n = std::min({size, input.size() - cursor, std::size_t{3}});
        std::copy_n(input.begin() + cursor, n, bytes);
        cursor += n;
        return {{}, n};
    }
    result send(const unsigned char* bytes, std::size_t size) {
        return write(bytes, size, bytes, 0);
    }
    result write(const unsigned char* a, std::size_t head, const unsigned char* b, std::size_t body) {
        // A five-byte write crosses the 16-byte header on the fourth call.
        const auto h = std::min<std::size_t>(head, 5);
        const auto n = std::min(body, 5 - h);
        output.insert(output.end(), a, a + h);
        output.insert(output.end(), b, b + n);
        return {{}, h + n};
    }
};

struct file_source {
    paired::storage::dataset& data;
    fragmented_stream::result read(unsigned char* bytes, std::size_t size, std::size_t offset) {
        return {{}, static_cast<std::size_t>(::pread(data.fd(), bytes, std::min<std::size_t>(size, 509), offset))};
    }
};

// Short writes and reads must preserve both segments. Corrupt or incomplete replies invalidate the run.
TEST(workload_fixture, rpc_validates_fragmented_records) {
    using namespace paired::rpc;
    paired::storage::dataset data(4096, 1);
    file_source source{data};
    // One exchange per logical connection. No real descriptors are borrowed in this test.
    session batch(std::vector<std::array<int, 2>>(requests, {-1, -1}));
    for (auto scenario : {mode::contiguous, mode::scatter, mode::file}) {
        batch.reset();
        auto* file = scenario == mode::file ? &source : nullptr;
        const auto request = frame(false, 7, 4096);
        fragmented_stream server{{request.begin(), request.end()}, {}};
        worker<true>(server, batch, 7, 4096, scenario, file);
        ASSERT_TRUE(batch.valid);
        ASSERT_EQ(header_size + 4096, server.output.size());
        fragmented_stream client{server.output, {}};
        worker<false>(client, batch, 7, 4096, scenario, file);
        EXPECT_TRUE(batch.valid);
        EXPECT_EQ(2, batch.completed);
        EXPECT_EQ((std::array<int, 2>{1, 1}), batch.delivered[7]);
        EXPECT_EQ((std::vector<unsigned char>{request.begin(), request.end()}), client.output);
        for (int fault : {0, 1, 2}) {
            batch.reset();
            fragmented_stream invalid{server.output, {}};
            if (fault == 0) invalid.input.front() ^= 1;
            if (fault == 1) invalid.input.back() ^= 1;
            if (fault == 2) invalid.input.pop_back();
            worker<false>(invalid, batch, 7, 4096, scenario, file);
            EXPECT_FALSE(batch.valid);
            EXPECT_EQ(0, batch.delivered[7][0]);
        }
    }
}

// Changing depth must preserve the same set of logical reads and disjoint destination buffers.
TEST(workload_fixture, file_batches_cover_each_block_once) {
    using namespace paired::storage;
    for (auto size : {4096, 65536}) {
        for (auto depth : {1, 16}) {
            dataset blocks(size, depth);
            for (int pass = 0; pass < 2; ++pass) {
                std::vector<bool> visited(blocks.count());
                for (int lane = 0; lane < depth; ++lane) {
                    for (int i = lane; i < blocks.count(); i += depth) {
                        const auto offset = blocks.offset(i);
                        ASSERT_EQ(0u, offset % size);
                        ASSERT_LT(offset / size, visited.size());
                        ASSERT_FALSE(visited[offset / size]);
                        visited[offset / size] = true;
                        if (size == 65536) { EXPECT_EQ(i * size, offset); }
                    }
                }
                // A stale block with the correct length must still fail validation.
                auto* destination = blocks.buffer(0);
                ASSERT_EQ(size, ::pread(blocks.fd(), destination, size, blocks.offset(0)));
                EXPECT_TRUE(blocks.matches(0, 0));
                EXPECT_FALSE(blocks.matches(0, 1));
                if (depth > 1) { EXPECT_NE(destination, blocks.buffer(1)); }
                blocks.next();
            }
        }
    }
}

// Nearest-rank percentiles must count every request, including exact bucket boundaries.
TEST(workload_fixture, latency_includes_every_sample) {
    paired::latency samples;
    const auto start = std::chrono::steady_clock::time_point{};
    for (int i = 1; i <= 100; ++i) samples.add(start, start + std::chrono::nanoseconds(i));
    EXPECT_EQ(50, samples.percentile(50));
    EXPECT_EQ(95, samples.percentile(95));
    EXPECT_EQ(99, samples.percentile(99));
    for (const auto ns : {0LL, 127LL, 255LL, 256LL, 257LL, 511LL, 512LL, 1000000LL, 5000000000LL}) {
        paired::latency one;
        one.add(start, start + std::chrono::nanoseconds(ns));
        // Reporting the upper endpoint must never underestimate a slow request.
        EXPECT_GE(one.percentile(99), ns);
        EXPECT_LE(one.percentile(99), ns + ns / 128);
    }
}

// A missing, extra or reversed sample invalidates a run before ratios can be published.
TEST(workload_fixture, latency_rejects_bad_accounting) {
    struct counters_t {
        std::map<std::string, double> counters{{"batch", 2}};
        bool failed = false;
        int iterations() const { return 1; }
        bool skipped() const { return failed; }
        void SkipWithError(const char*) { failed = true; }
    };
    const auto start = std::chrono::steady_clock::time_point{};
    for (int n : {1, 2, 3}) {
        counters_t result;
        paired::latency samples;
        for (int i = 0; i < n; ++i) samples.add(start, start + 1us);
        samples.report(result);
        EXPECT_EQ(n != 2, result.failed);
        if (n == 2) { EXPECT_NEAR(1.0, result.counters.at("p99_us"), 0.008); }
    }
    counters_t result;
    paired::latency reversed;
    reversed.add(start + 1us, start);
    reversed.add(start, start + 1us);
    reversed.report(result);
    EXPECT_TRUE(result.failed);
}
} // namespace
