/**
 * @file echo.h
 * @brief Identical local stream-echo protocol for the ACE and Asio benchmarks.
 *
 * Each batch uses two application coroutines on one thread and a fresh UNIX
 * socketpair. Creation, native-stream adoption, scheduling, transfer, validation
 * and destruction are timed on both sides; no external endpoint is contacted.
 */
#ifndef ACE_BENCHMARKS_ECHO_H
#define ACE_BENCHMARKS_ECHO_H

#include "paired.h"
#include <coroutine>
#include <cstddef>
#include <sys/socket.h>
#include <utility>

namespace paired::echo {
inline constexpr int requests = pipe_messages;
inline constexpr std::size_t max_payload = 4096;

/** @brief Own the two local endpoints until a runtime explicitly adopts them. */
struct socket_pair {
    int fd[2] {-1, -1};

    /// @brief Create an already-connected local stream without a listener or external network.
    socket_pair() {
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fd) != 0)
            throw std::runtime_error("local echo socketpair() failed");
    }
    socket_pair(const socket_pair&) = delete;
    socket_pair& operator=(const socket_pair&) = delete;

    /// @brief Relinquish one endpoint only after its runtime wrapper successfully adopts it.
    void adopted(int index) noexcept { fd[index] = -1; }

    /// @brief Close endpoints still owned here after all asynchronous operations are drained.
    ~socket_pair() {
        for (int endpoint : fd) if (endpoint >= 0) ::close(endpoint);
    }
};

/**
 * @brief Share exact completion and an error wakeup between the client and server.
 * @warning Borrowed descriptors must stay open until both coroutines finish.
 * Access is confined to the single runtime thread.
 */
struct session {
    int fd[2];
    result outcomes[2];
    int completed = 0;
    bool valid = true;

    /// @brief Retain borrowed addresses for shutdown even after Asio adopts descriptor ownership.
    explicit session(const socket_pair& sockets) : fd{sockets.fd[0], sockets.fd[1]} {}

    /// @brief Wake either blocked peer on error without closing or reusing its descriptor.
    void fail() noexcept {
        if (not valid) return;
        valid = false;
        for (int endpoint : fd) ::shutdown(endpoint, SHUT_RDWR);
    }

    /// @brief Reject lost requests, payload corruption, exceptions and incomplete coroutine cleanup.
    bool matches() const {
        return valid and completed == 2
            and outcomes[0].matches(requests, sum_to(requests))
            and outcomes[1].matches(requests, sum_to(requests));
    }
};

/// @brief Distinguish each request and byte position so stale or truncated echoes are visible.
inline unsigned char byte(int request, std::size_t offset) noexcept {
    return static_cast<unsigned char>(request + offset * 17 + (request >> 8));
}

/**
 * @brief Execute the same complete-message protocol through either runtime's native awaiters.
 * @tparam server True for receive-then-echo, false for send-then-verify.
 * @tparam stream_t Adapter providing task_t, read() and write() native asynchronous operations.
 * @param stream Endpoint borrowed until this coroutine finishes.
 * @param batch Shared error wakeup and completion accounting.
 * @param size Bytes per request and response, bounded by max_payload.
 * @details Each request waits for its entire response before the next request.
 * Short reads and writes retry only the remaining bytes. EOF, failed operations,
 * impossible lengths, corrupt payloads and exceptions shut down both endpoints
 * so a pending peer can finish. No helper coroutine is introduced by this protocol.
 */
template<bool server, typename stream_t>
typename stream_t::task_t worker(stream_t& stream, session& batch, std::size_t size) {
    struct completion {
        session& batch;
        ~completion() { ++batch.completed; }
    } done {batch};
    try {
        if (size == 0 or size > max_payload) {
            batch.fail();
            co_return;
        }
        std::array<unsigned char, max_payload> bytes {};
        for (int request = 0; request < requests; ++request) {
            if (not batch.valid) co_return;
            if constexpr (not server) {
                for (std::size_t i = 0; i < size; ++i) bytes[i] = byte(request, i);
            }
            for (int phase = 0; phase < 2; ++phase) {
                const bool reading = server ? phase == 0 : phase == 1;
                std::size_t offset = 0;
                while (offset < size) {
                    // Both adapters report byte counts; ACE can additionally return negative errno.
                    std::int64_t transferred;
                    if (reading)
                        transferred = co_await stream.read(bytes.data() + offset, size - offset);
                    else
                        transferred = co_await stream.write(bytes.data() + offset, size - offset);
                    if (transferred <= 0 or transferred > static_cast<std::int64_t>(size - offset)) {
                        batch.fail();
                        co_return;
                    }
                    offset += static_cast<std::size_t>(transferred);
                }
                if (reading) {
                    for (std::size_t i = 0; i < size; ++i) {
                        if (bytes[i] != byte(request, i)) {
                            batch.fail();
                            co_return;
                        }
                    }
                }
            }
            batch.outcomes[server ? 1 : 0].add(request);
        }
    } catch (...) {
        batch.fail();
    }
}

/// @brief Count one logical echo per request and bytes in both stream directions.
inline void counters(benchmark::State& state) {
    items(state, requests);
    state.SetBytesProcessed(state.iterations() * requests * state.range(0) * 2);
}
}

#endif
