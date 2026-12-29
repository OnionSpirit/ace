/**
 * @file rpc.h
 * @brief Fetch deterministic records over persistent localhost TCP sessions.
 * @details A request names a record and its response size. Both runtimes use
 * the same framing, optional file lookup, byte validation and short-I/O
 * loops. Establishing connections is outside the measured batches.
 */
#ifndef ACE_BENCHMARKS_RPC_H
#define ACE_BENCHMARKS_RPC_H

#include "latency.h"
#include <arpa/inet.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <coroutine>
#include <cstdint>
#include <netinet/tcp.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace paired::rpc {
inline constexpr int requests = 1024;
inline constexpr std::size_t header_size = 16;
inline constexpr std::size_t max_body = 4096;
using header = std::array<unsigned char, header_size>;
/// @brief Separate ordinary sends, two-segment replies and server-side file access.
enum class mode { contiguous, scatter, file };

/** @brief Keep native endpoints open until the runtime drains every borrowed operation. */
struct connections {
    std::vector<std::array<int, 2>> fd;

    /** @brief Establish localhost TCP pairs with identical native setup for both runtimes. */
    explicit connections(int clients) : fd(clients, {-1, -1}) {
        const int listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listener < 0) throw std::runtime_error("RPC listener socket failed");
        struct close_listener {
            int fd;
            ~close_listener() { ::close(fd); }
        } listener_guard{listener};
        try {
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
                throw std::runtime_error("RPC bind failed");
            socklen_t length = sizeof(address);
            if (::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) != 0
                or ::listen(listener, clients) != 0)
                throw std::runtime_error("RPC listen failed");
            for (auto& pair : fd) {
                pair[0] = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
                if (pair[0] < 0 or ::connect(pair[0], reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
                    throw std::runtime_error("RPC connect failed");
                pair[1] = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
                if (pair[1] < 0) throw std::runtime_error("RPC accept failed");
                const int enabled = 1;
                for (int endpoint : pair)
                    if (::setsockopt(endpoint, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) != 0)
                        throw std::runtime_error("RPC TCP_NODELAY failed");
            }
        } catch (...) {
            close();
            throw;
        }
    }
    connections(const connections&) = delete;
    connections& operator=(const connections&) = delete;

    /// @brief Stop owning a descriptor after a native runtime wrapper accepts ownership.
    void adopted(int client, int side) noexcept { fd[client][side] = -1; }

    /// @brief Close remaining descriptors after all coroutines have stopped.
    ~connections() { close(); }

private:
    /// @brief Release partially constructed sessions when setup fails.
    void close() noexcept {
        for (auto& pair : fd) for (auto& endpoint : pair) {
            if (endpoint >= 0) ::close(endpoint);
            endpoint = -1;
        }
    }
};

/** @brief Validate complete batches and wake every pending peer on an error. */
struct session {
    std::vector<std::array<int, 2>> fd;
    std::vector<std::array<int, 2>> delivered;
    int completed = 0;
    bool valid = true;
    latency* samples = nullptr; ///< Warmup uses the same protocol without publishing samples.

    /// @brief Borrow connected descriptors and latency storage for the whole runtime lifetime.
    explicit session(const std::vector<std::array<int, 2>>& endpoints)
        : fd(endpoints), delivered(endpoints.size()) {}

    /// @brief Reset completion accounting only after the previous batch drained.
    void reset() {
        for (auto& count : delivered) count = {};
        completed = 0;
        valid = true;
    }

    /// @brief Shutdown retains descriptor ownership while waking pending reads and writes.
    void fail() noexcept {
        if (not valid) return;
        valid = false;
        for (const auto& pair : fd) for (int endpoint : pair)
            if (endpoint >= 0) ::shutdown(endpoint, SHUT_RDWR);
    }

    /// @brief Require every client and server to consume the expected number of framed records.
    bool matches() const {
        if (not valid or completed != static_cast<int>(fd.size()) * 2) return false;
        for (const auto& pair : delivered)
            if (pair[0] != requests / static_cast<int>(fd.size()) or pair[0] != pair[1]) return false;
        return true;
    }
};

/// @brief Encode fields explicitly so the wire format has no alignment or endianness assumptions.
inline void put(header& value, std::size_t offset, std::uint32_t field) noexcept {
    for (unsigned i = 0; i < 4; ++i) value[offset + i] = static_cast<unsigned char>(field >> (i * 8));
}

/// @brief Derive the lookup key from the logical request to make stale replies observable.
inline std::uint32_t key(std::uint32_t id) noexcept { return id * 2654435761u + 17u; }

/// @brief Generate the same request or response frame independently at both endpoints.
inline header frame(bool response, std::uint32_t id, std::size_t size) noexcept {
    header value{};
    put(value, 0, response ? 0x52504352u : 0x52504351u);
    put(value, 4, id);
    put(value, 8, key(id));
    put(value, 12, static_cast<std::uint32_t>(size));
    return value;
}

/// @brief Produce record bytes from the lookup key instead of echoing the request.
inline unsigned char byte(std::uint32_t id, std::size_t offset) noexcept {
    const auto value = key(id) + static_cast<std::uint32_t>(offset * 37);
    return static_cast<unsigned char>(value ^ (value >> 13) ^ (value >> 23));
}

/**
 * @brief Run framed record lookups through native asynchronous socket operations.
 * @tparam server Select the record generator or its verifying client.
 * @tparam stream_t Exposes native socket awaiters.
 * @tparam reader_t Exposes a native positional read and a separate reference dataset.
 * @param stream Connected endpoint borrowed until this worker completes.
 * @param batch Completion state and peer shutdown path, confined to one runtime thread.
 * @param client Session index, included in request identifiers.
 * @param size Record payload bytes, at most max_body.
 * @param scenario Response construction and send strategy.
 * @param file Borrowed reader for file-backed requests, otherwise null.
 * @details Clients wait for a complete response before the next request. Responses
 * combine header and body in one native send when possible. A partial transfer
 * advances only the affected segment. EOF, corruption and exceptions wake every
 * peer. The latency ends after full response validation.
 */
template<bool server, typename stream_t, typename reader_t>
typename stream_t::task_t worker(stream_t& stream, session& batch, int client, std::size_t size,
                                 mode scenario, reader_t* file) {
    struct completion {
        session& batch;
        ~completion() { ++batch.completed; }
    } done{batch};
    try {
        if (size == 0 or size > max_body or (scenario == mode::file) != (file != nullptr)
            or (file != nullptr and static_cast<std::size_t>(file->data.size) != size)) {
            batch.fail();
            co_return;
        }
        header wire{};
        std::array<unsigned char, header_size + max_body> response{};
        auto* body = response.data() + header_size;
        const int per_client = requests / static_cast<int>(batch.fd.size());
        for (int request = 0; request < per_client; ++request) {
            if (not batch.valid) co_return;
            const auto id = static_cast<std::uint32_t>(client * per_client + request);
            const auto page = file ? key(id) % file->data.count() : 0;
            std::chrono::steady_clock::time_point start{};
            if constexpr (not server) {
                start = std::chrono::steady_clock::now();
                wire = frame(false, id, size);
            }
            constexpr int phases = server ? 2 : 3;
            for (int phase = 0; phase < phases; ++phase) {
                const bool reading = server ? phase == 0 : phase != 0;
                const std::size_t length = server ? (phase == 0 ? header_size : header_size + size)
                                                  : (phase == 2 ? size : header_size);
                std::size_t offset = 0;
                while (offset < length) {
                    std::int64_t transferred;
                    if (reading) {
                        auto* destination = (not server and phase == 2) ? body : wire.data();
                        transferred = co_await stream.read(destination + offset, length - offset);
                    } else if (not server or scenario != mode::scatter) {
                        const auto* source = server ? response.data() : wire.data();
                        transferred = co_await stream.send(source + offset, length - offset);
                    } else {
                        // Both adapters use two native buffers for the server response.
                        const auto head_left = offset < header_size ? header_size - offset : 0;
                        const auto body_offset = offset > header_size ? offset - header_size : 0;
                        const auto body_left = server ? size - body_offset : 0;
                        transferred = co_await stream.write(wire.data() + std::min(offset, header_size),
                            head_left, body + body_offset, body_left);
                    }
                    if (transferred <= 0 or transferred > static_cast<std::int64_t>(length - offset)) {
                        batch.fail();
                        co_return;
                    }
                    offset += static_cast<std::size_t>(transferred);
                }
                if constexpr (server) {
                    if (phase == 0) {
                        if (wire != frame(false, id, size)) {
                            batch.fail();
                            co_return;
                        }
                        wire = frame(true, id, size);
                        if (scenario != mode::scatter) std::copy(wire.begin(), wire.end(), response.begin());
                        if (file) {
                            std::size_t done = 0;
                            while (done < size) {
                                const auto n = co_await file->read(body + done, size - done, file->data.offset(page) + done);
                                if (n <= 0 or static_cast<std::size_t>(n) > size - done) {
                                    batch.fail();
                                    co_return;
                                }
                                done += n;
                            }
                        } else {
                            for (std::size_t i = 0; i < size; ++i) body[i] = byte(id, i);
                        }
                    }
                } else {
                    if (phase == 1 and wire != frame(true, id, size)) {
                        batch.fail();
                        co_return;
                    }
                    if (phase == 2) {
                        if (file) {
                            if (not file->data.verify(body, page)) {
                                batch.fail();
                                co_return;
                            }
                            continue;
                        }
                        for (std::size_t i = 0; i < size; ++i) if (body[i] != byte(id, i)) {
                            batch.fail();
                            co_return;
                        }
                    }
                }
            }
            ++batch.delivered[client][server ? 1 : 0];
            if constexpr (not server) {
                if (batch.samples) batch.samples->add(start, std::chrono::steady_clock::now());
            }
        }
    } catch (...) {
        batch.fail();
    }
}

}
#endif
