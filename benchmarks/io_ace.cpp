/**
 * @file io_ace.cpp
 * @brief Serve cached files and TCP requests through public ACE io_uring queries.
 */
#include "workloads.h"
#include <ace/ace.h>
#include <ace/net.h>

namespace {

namespace storage = paired::storage;
namespace rpc = paired::rpc;

/** @brief Borrow the original file until the runner drains every issued read. */
struct reader {
    using task_t = ace::task;
    storage::dataset& data;

    /// @brief Independent offsets let multiple lanes safely share one open file.
    auto read(unsigned char* out, std::size_t length, std::size_t offset) {
        return ace::io::read_query(data.fd(), out, length, offset);
    }

    /// @brief Reject partial batches, including any interrupted while scheduling lanes.
    bool run(paired::latency* samples) {
        int completed = 0;
        try {
            for (int i = 0; i < data.depth; ++i)
                ace::schedule(storage::read_lane(*this, i, completed, samples));
        } catch (...) {
            ace::run();
            throw;
        }
        ace::run();
        return ace::empty() and completed == data.count();
    }
};

/// @brief Keep file creation and the initial kernel service startup outside the measured batches.
void bm_pair_file_read(benchmark::State& state) {
    try {
        ace::cfg::g_config._runners_amount = 1;
        if (not ace::reload() or not ace::services::kernel_controller::available())
            throw std::runtime_error("ACE file reads require io_uring");
        ace::reset_signal();
        storage::dataset data(state.range(0), state.range(1));
        reader source{data};
        paired::measure_reads(state, source);
    } catch (const std::exception& e) {
        state.SkipWithError(e.what());
    }
}
/** @brief Borrow a connected socket and keep sendmsg metadata alive across suspension. */
struct stream {
    using task_t = ace::task;
    int fd;
    iovec segments[2]{};
    msghdr message{};

    /// @brief Receive available bytes while the shared protocol completes its frame.
    auto read(unsigned char* bytes, std::size_t size) { return ace::net::recv_query(fd, bytes, size); }

    /// @brief Use ordinary contiguous sends for every request and for flat responses.
    auto send(const unsigned char* bytes, std::size_t size) {
        return ace::net::send_query(fd, bytes, size, MSG_NOSIGNAL);
    }

    /// @brief Submit header and record body together while allowing a partial response send.
    auto write(const unsigned char* head, std::size_t head_size, const unsigned char* body, std::size_t body_size) {
        segments[0] = {const_cast<unsigned char*>(head), head_size};
        segments[1] = {const_cast<unsigned char*>(body), body_size};
        message = {};
        message.msg_iov = segments;
        message.msg_iovlen = 2;
        return ace::net::connection::sendmsg_query(fd, &message, MSG_NOSIGNAL);
    }
};

/** @brief Reuse established connections and one runner while timing complete request batches. */
void run_rpc(benchmark::State& state, rpc::mode scenario) {
    ace::cfg::g_config._runners_amount = 1;
    if (not ace::reload()) {
        state.SkipWithError("ACE RPC reload failed");
        return;
    }
    ace::reset_signal();
    if (not ace::services::kernel_controller::available()) {
        state.SkipWithError("ACE RPC requires io_uring");
        return;
    }
    try {
        const int clients = static_cast<int>(state.range(0));
        paired::rpc::connections sockets(clients);
        std::optional<storage::dataset> data;
        std::optional<reader> file;
        if (scenario == rpc::mode::file) {
            data.emplace(state.range(1), clients);
            file.emplace(*data);
        }
        paired::rpc::session batch(sockets.fd);
        std::vector<stream> peers;
        peers.reserve(clients * 2);
        for (const auto& pair : sockets.fd) for (int fd : pair) peers.emplace_back(stream{fd});
        const auto run_batch = [&](paired::rpc::session& current) {
            current.reset();
            if (data) data->next();
            auto* source = file ? &*file : nullptr;
            try {
                for (int i = 0; i < clients; ++i) {
                    ace::schedule(paired::rpc::worker<true>(peers[i * 2 + 1], current, i, state.range(1), scenario, source));
                    ace::schedule(paired::rpc::worker<false>(peers[i * 2], current, i, state.range(1), scenario, source));
                }
                ace::run();
            } catch (...) {
                current.fail();
                ace::run();
            }
            return current.matches() and ace::empty();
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
