/**
 * @file io_asio.cpp
 * @brief Serve cached files and TCP requests through native Boost.Asio sockets.
 */
#define BOOST_ERROR_CODE_HEADER_ONLY
#include "workloads.h"
#include <boost/asio.hpp>
#include <cerrno>
#include <memory>

namespace {
namespace asio = boost::asio;
using socket_t = asio::ip::tcp::socket;

namespace storage = paired::storage;
namespace rpc = paired::rpc;

/** @brief Keep one event loop, the opened file and any fallback worker alive across batches. */
struct reader {
    using task_t = asio::awaitable<void>;
    storage::dataset& data;
    asio::io_context& context;

#if defined(BOOST_ASIO_HAS_IO_URING) && defined(BOOST_ASIO_DISABLE_EPOLL)
    asio::random_access_file file{context};

    /// @brief Adopt a duplicate so the shared dataset retains its own descriptor for teardown.
    reader(storage::dataset& input, asio::io_context& loop) : data(input), context(loop) {
        const int fd = ::dup(data.fd());
        if (fd < 0) throw std::runtime_error("Cannot duplicate dataset descriptor");
        boost::system::error_code error;
        file.assign(fd, error);
        if (error) {
            ::close(fd);
            throw std::runtime_error(error.message());
        }
    }

    /// @brief Submit the same byte range as the ACE positional query.
    auto read(unsigned char* out, std::size_t length, std::size_t offset) {
        return file.async_read_some_at(offset, asio::buffer(out, length), asio::use_awaitable);
    }
#else
    asio::thread_pool worker{1};

    /// @brief Share the dataset across a single event loop and a blocking file worker.
    reader(storage::dataset& input, asio::io_context& loop) : data(input), context(loop) {}

    /// @brief Keep blocking regular-file access off the reactor thread.
    asio::awaitable<ssize_t> pread(unsigned char* out, std::size_t length, std::size_t offset) {
        ssize_t n;
        do {
            n = ::pread(data.fd(), out, length, offset);
        } while (n < 0 and errno == EINTR);
        co_return n;
    }

    /// @brief Resume the caller on its event loop after the file worker completes.
    auto read(unsigned char* out, std::size_t length, std::size_t offset) {
        return asio::co_spawn(worker, pread(out, length, offset), asio::use_awaitable);
    }
#endif

    /// @brief Drain all lanes before their shared completion counter goes out of scope.
    bool run(paired::latency* samples) {
        context.restart();
        int completed = 0;
        bool failed = false;
        try {
            for (int i = 0; i < data.depth; ++i)
                asio::co_spawn(context, storage::read_lane(*this, i, completed, samples),
                               [&failed](std::exception_ptr error) { if (error) failed = true; });
        } catch (...) {
            context.run();
            throw;
        }
        context.run();
        return not failed and completed == data.count();
    }
};

/// @brief Measure the same warmed file, byte checks and read concurrency on either Asio backend.
void bm_pair_file_read(benchmark::State& state) {
    try {
        storage::dataset data(state.range(0), state.range(1));
        asio::io_context context(1);
        reader source{data, context};
        paired::measure_reads(state, source);
    } catch (const std::exception& e) {
        state.SkipWithError(e.what());
    }
}
/** @brief Expose native socket operations with the same response buffer sequence as ACE. */
struct stream {
    using task_t = asio::awaitable<void>;
    socket_t& socket;
    std::array<asio::const_buffer, 2> buffers{};

    /// @brief Receive available bytes while the shared protocol completes its frame.
    auto read(unsigned char* bytes, std::size_t size) {
        return socket.async_receive(asio::buffer(bytes, size), asio::use_awaitable);
    }

    /// @brief Use ordinary contiguous sends for every request and for flat responses.
    auto send(const unsigned char* bytes, std::size_t size) {
        return socket.async_send(asio::buffer(bytes, size), MSG_NOSIGNAL, asio::use_awaitable);
    }

    /// @brief Send both response segments without copying them into a combined allocation.
    auto write(const unsigned char* head, std::size_t head_size, const unsigned char* body, std::size_t body_size) {
        buffers = {asio::buffer(head, head_size), asio::buffer(body, body_size)};
        return socket.async_send(buffers, MSG_NOSIGNAL, asio::use_awaitable);
    }
};

/** @brief Reuse established connections and one io_context while timing complete request batches. */
void run_rpc(benchmark::State& state, rpc::mode scenario) {
    try {
        const int clients = static_cast<int>(state.range(0));
        asio::io_context context(1);
        paired::rpc::connections connections(clients);
        std::optional<storage::dataset> data;
        std::optional<reader> file;
        if (scenario == rpc::mode::file) {
            data.emplace(state.range(1), clients);
            file.emplace(*data, context);
        }
        paired::rpc::session batch(connections.fd);
        std::vector<std::unique_ptr<socket_t>> sockets;
        std::vector<stream> peers;
        sockets.reserve(clients * 2);
        peers.reserve(clients * 2);
        for (int i = 0; i < clients; ++i) for (int side = 0; side < 2; ++side) {
            auto socket = std::make_unique<socket_t>(context, asio::ip::tcp::v4(), connections.fd[i][side]);
            connections.adopted(i, side);
            peers.push_back(stream{*socket});
            sockets.push_back(std::move(socket));
        }

        const auto run_batch = [&](paired::rpc::session& current) {
            context.restart();
            current.reset();
            if (data) data->next();
            auto* source = file ? &*file : nullptr;
            const auto completion = [&current](std::exception_ptr error) { if (error) current.fail(); };
            try {
                for (int i = 0; i < clients; ++i) {
                    asio::co_spawn(context, paired::rpc::worker<true>(peers[i * 2 + 1], current, i, state.range(1), scenario, source), completion);
                    asio::co_spawn(context, paired::rpc::worker<false>(peers[i * 2], current, i, state.range(1), scenario, source), completion);
                }
                context.run();
            } catch (...) {
                current.fail();
                context.run();
            }
            return current.matches();
        };
        paired::measure_rpc(state, batch, run_batch);
    } catch (const std::exception& error) {
        state.SkipWithError(error.what());
    }
}

/// @brief Model a record server using a single contiguous response.
void bm_pair_rpc(benchmark::State& state) { run_rpc(state, rpc::mode::contiguous); }

/// @brief Keep the same wire format but submit the header and body as separate segments.
void bm_pair_rpc_scatter(benchmark::State& state) { run_rpc(state, rpc::mode::scatter); }

/// @brief Include a positional read per TCP request, with the original data checked by the client.
void bm_pair_rpc_file(benchmark::State& state) { run_rpc(state, rpc::mode::file); }

ACE_REGISTER_IO_WORKLOADS();
}
