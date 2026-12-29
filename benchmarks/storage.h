/**
 * @file storage.h
 * @brief Share the same hot-file contents, read schedule and validation between runtimes.
 */
#ifndef ACE_BENCHMARKS_STORAGE_H
#define ACE_BENCHMARKS_STORAGE_H

#include "latency.h"
#include <coroutine>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <unistd.h>
#include <vector>

namespace paired::storage {

/**
 * @brief Keep a private 8 MiB file and a validation copy alive across batches.
 * @details Each lane owns its destination until completion. The file is populated
 * before warmup, so this measures cached reads and dispatch, not disk latency.
 */
class dataset {
    static constexpr int bytes = 8 * 1024 * 1024;
    std::unique_ptr<std::FILE, int(*)(std::FILE*)> file {std::tmpfile(), &std::fclose};
    std::vector<unsigned char> expected, buffers;
    unsigned rotation {};

public:
    const int size; ///< Requested bytes per logical read.
    const int depth; ///< Maximum number of independent reads outstanding.

    /**
     * @brief Create distinct content at each offset so stale or misplaced data is detectable.
     * @param block_size Either 4 KiB for lookups or 64 KiB for a scan.
     * @param readers Number of concurrent lanes.
     * @throws std::runtime_error if temporary file setup fails.
     */
    dataset(int block_size, int readers)
        : expected(bytes), buffers(block_size * readers), size(block_size), depth(readers) {
        if (not file) throw std::runtime_error("Cannot create the temporary read dataset");
        std::uint32_t pattern = 1;
        for (auto& byte : expected) {
            pattern = pattern * 1664525u + 1013904223u;
            byte = static_cast<unsigned char>(pattern >> 24);
        }
        if (std::fwrite(expected.data(), 1, bytes, file.get()) != bytes or std::fflush(file.get()) != 0)
            throw std::runtime_error("Cannot populate the temporary read dataset");
    }

    /// @brief Borrow the descriptor until all lanes finish.
    int fd() const { return ::fileno(file.get()); }
    /// @brief Cover the whole dataset once regardless of depth.
    int count() const { return bytes / size; }
    /// @brief Rotate the first lookup so successive batches cannot reuse a stale reply.
    void next() { rotation += 41; }
    /// @brief Give each lane stable storage throughout short reads and retries.
    unsigned char* buffer(int lane) { return buffers.data() + lane * size; }

    /**
     * @brief Select either a scan or a reproducible permutation without a timed random generator.
     * @param id Zero-based block index in this batch.
     * @return Byte offset in the file. The odd stride visits each power-of-two page index once.
     */
    std::size_t offset(int id) const {
        const auto block = size == 4096 ? (id * 1543u + rotation) % count() : static_cast<unsigned>(id);
        return block * size;
    }

    /// @brief Compare every byte, including the tail of a partially completed read.
    bool matches(int lane, int id) { return verify(buffer(lane), id); }

    /// @brief Check the client's received payload against the original file, independently of server storage.
    bool verify(const unsigned char* payload, int id) const {
        return std::memcmp(payload, expected.data() + offset(id), size) == 0;
    }
};

/**
 * @brief Read one lane in order and validate all its bytes before reusing the destination.
 * @tparam source_t Adapter exposing the native awaiter for an explicit-offset read.
 * @param source Runtime and borrowed dataset, kept alive through the final completion.
 * @param lane Unique destination and position in the interleaved request sequence.
 * @param completed Number of fully validated reads on the event-loop thread.
 * @param samples Null for an untimed warmup, otherwise latency through validation.
 * @return A coroutine that leaves the batch incomplete on EOF, error or corruption.
 */
template<class source_t>
typename source_t::task_t read_lane(source_t& source, int lane, int& completed, latency* samples) {
    using clock = std::chrono::steady_clock;
    auto& data = source.data;
    try {
        for (int id = lane; id < data.count(); id += data.depth) {
            const auto start = clock::now();
            const auto offset = data.offset(id);
            std::size_t done = 0;
            const auto size = static_cast<std::size_t>(data.size);
            while (done < size) {
                const auto n = co_await source.read(data.buffer(lane) + done, size - done, offset + done);
                if (n <= 0 or static_cast<std::size_t>(n) > size - done) co_return;
                done += n;
            }
            if (not data.matches(lane, id)) co_return;
            ++completed;
            if (samples) samples->add(start, clock::now());
        }
    } catch (const std::exception&) {
        // Leave the short count visible after the other independent reads drain.
    }
}
}
#endif
