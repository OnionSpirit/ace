/**
 * @file echo_ace.cpp
 * @brief Measure complete local socket echoes through public ACE io_uring queries.
 */
#include "echo.h"
#include <ace/ace.h>
#include <ace/net.h>

namespace {
/** @brief Borrow one local endpoint for direct kernel queries without taking descriptor ownership. */
struct stream {
    using task_t = ace::task;
    int fd;

    /// @brief Receive available bytes while the shared protocol handles short messages.
    auto read(unsigned char* bytes, std::size_t size) {
        return ace::net::recv_query(fd, bytes, size);
    }

    /// @brief Send without SIGPIPE so a failed peer becomes a checked query result.
    auto write(const unsigned char* bytes, std::size_t size) {
        return ace::net::send_query(fd, bytes, size, MSG_NOSIGNAL);
    }
};

/// @brief Time a fresh two-endpoint batch on a reused single-runner runtime.
static void bm_pair_socket_echo(benchmark::State& state) {
    ace::cfg::g_config._runners_amount = 1;
    if (not ace::reload()) {
        state.SkipWithError("ACE reload failed");
        return;
    }
    ace::reset_signal();
    if (not ace::services::kernel_controller::available()) {
        state.SkipWithError("Local ACE echo requires io_uring");
        return;
    }
    for (auto _ : state) {
        try {
            paired::echo::socket_pair sockets;
            paired::echo::session batch(sockets);
            stream client {sockets.fd[0]}, server {sockets.fd[1]};
            try {
                ace::schedule(paired::echo::worker<true>(server, batch, state.range(0)));
                ace::schedule(paired::echo::worker<false>(client, batch, state.range(0)));
                ace::run();
            } catch (...) {
                // A failed second publication must also release the first queued peer.
                batch.fail();
                ace::run();
            }
            if (not batch.matches() or not ace::empty()) {
                state.SkipWithError("Incomplete/invalid ACE local socket echo");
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
