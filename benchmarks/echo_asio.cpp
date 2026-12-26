/**
 * @file echo_asio.cpp
 * @brief Measure the shared local echo workload through header-only Boost.Asio sockets.
 */
#define BOOST_ERROR_CODE_HEADER_ONLY
#include "echo.h"
#include <boost/asio.hpp>

namespace {
namespace asio = boost::asio;
using socket_t = asio::local::stream_protocol::socket;

/** @brief Expose native socket awaitables without adding helper coroutines to the protocol. */
struct stream {
    using task_t = asio::awaitable<void>;
    socket_t& socket;

    /// @brief Receive available bytes while the shared protocol handles short messages.
    auto read(unsigned char* bytes, std::size_t size) {
        return socket.async_receive(asio::buffer(bytes, size), asio::use_awaitable);
    }

    /// @brief Use the same no-SIGPIPE send flags as the ACE query adapter.
    auto write(const unsigned char* bytes, std::size_t size) {
        return socket.async_send(asio::buffer(bytes, size), MSG_NOSIGNAL, asio::use_awaitable);
    }
};

/// @brief Time a fresh two-endpoint batch on a reused single-threaded Asio context.
static void bm_pair_socket_echo(benchmark::State& state) {
    asio::io_context context(1);
    for (auto _ : state) {
        try {
            context.restart();
            paired::echo::socket_pair sockets;
            paired::echo::session batch(sockets);
            socket_t client_socket(context, asio::local::stream_protocol(), sockets.fd[0]);
            sockets.adopted(0);
            socket_t server_socket(context, asio::local::stream_protocol(), sockets.fd[1]);
            sockets.adopted(1);
            stream client {client_socket}, server {server_socket};
            const auto completion = [&batch](std::exception_ptr error) {
                if (error) batch.fail();
            };
            try {
                asio::co_spawn(context, paired::echo::worker<true>(server, batch, state.range(0)), completion);
                asio::co_spawn(context, paired::echo::worker<false>(client, batch, state.range(0)), completion);
                context.run();
            } catch (...) {
                // Drain any peer published before a later co_spawn allocation failed.
                batch.fail();
                context.run();
            }
            if (not batch.matches()) {
                state.SkipWithError("Incomplete/invalid Asio local socket echo");
                break;
            }
        } catch (const std::exception& error) {
            state.SkipWithError(error.what());
            break;
        }
    }
    paired::echo::counters(state);
}
BENCHMARK(bm_pair_socket_echo)->Arg(64)->Arg(4096)->UseRealTime();
}
