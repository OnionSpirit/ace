#include "allocation_failure.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <span>
#include <string>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <ace/ace.h>
#include <ace/fs.h>
#include <ace/futures/channel.h>
#include <ace/futures/get_runner.h>
#include <ace/futures/reattach.h>
#include <ace/futures/spawn.h>
#include <ace/futures/timeout.h>
#include <ace/io.h>
#include <ace/net.h>

struct test_io_entity : ace::io::entity<test_io_entity> {
    IMPORT_IO_ENTITY_ENV(test_io_entity)
    IMPORT_IO_ENTITY_FABRICATION
};

struct test_kernel_observer final : ace::services::kernel_observer {
    void on_result(const int) override {}
};

namespace {

int reject_kernel_queue_init(unsigned, io_uring*, io_uring_params*) {
    return -EPERM;
}

std::atomic<int> outcast_init_failure {INT_MIN};

void record_outcast_init_failure(const int error, const std::span<const char>&) {
    outcast_init_failure.store(error, std::memory_order_relaxed);
}

struct kernel_init_override final {
    explicit kernel_init_override(int (*initializer)(unsigned, io_uring*, io_uring_params*)) {
        ace::services::kernel_controller::set_queue_init_for_testing(initializer);
    }

    kernel_init_override(const kernel_init_override&) = delete;
    kernel_init_override& operator=(const kernel_init_override&) = delete;

    ~kernel_init_override() {
        ace::services::kernel_controller::set_queue_init_for_testing(nullptr);
    }
};

struct outcast_handler_override final {
    using handler_t = decltype(ace::io::outcast::fail_cb_handler);

    explicit outcast_handler_override(const handler_t handler)
        : _previous(ace::io::outcast::fail_cb_handler) {
        ace::io::outcast::fail_cb_handler = handler;
    }

    outcast_handler_override(const outcast_handler_override&) = delete;
    outcast_handler_override& operator=(const outcast_handler_override&) = delete;

    ~outcast_handler_override() {
        ace::io::outcast::fail_cb_handler = _previous;
    }

private:
    handler_t _previous;
};

} // namespace

struct io_entity_fixture : ::testing::Test {
    struct exact_read_storage {
        std::array<unsigned char, 4> bytes {0xCC, 0xCC, 0xCC, 0xCC};
        unsigned char canary = 0xA5;
    };

    static ace::task read_exact(const int fd, exact_read_storage& storage, int& result) {
        result = co_await ace::io::read_query(fd, storage.bytes.data(), storage.bytes.size());
    }

    static ace::task read_after_kernel_init_failure(const int fd, int& result) {
        char byte = 0;
        result = co_await ace::io::read_query(fd, &byte, 1);
    }

    static ace::task write_file_link(ace::fs::file_link& link, const std::string_view payload, const int repeats = 1) {
        for (int i = 0; i < repeats; ++i)
            link.write(std::string_view {payload});
        co_return;
    }

    static ace::task await_close(test_io_entity& entity, int& result) {
        result = co_await entity.close();
    }

    static ace::task await_close_twice(
        test_io_entity& entity,
        int& first_result,
        int& second_result)
    {
        first_result = co_await entity.close();
        second_result = co_await entity.close();
    }

    static ace::task receive_vector(
        ace::net::connection& connection,
        std::vector<char>& buffer,
        int& result)
    {
        result = co_await connection.recv(buffer);
    }

    static ace::task receive_string(
        ace::net::connection& connection,
        std::string& buffer,
        int& result)
    {
        result = co_await connection.recv(buffer);
    }

    static ace::task await_oversize_queries(
        const int read_fd,
        const int write_fd,
        const int socket_fd,
        char& byte,
        int& read_result,
        int& write_result,
        int& send_result,
        int& sendto_result,
        int& recv_result)
    {
        const auto oversize = static_cast<std::size_t>(UINT_MAX) + 1U;
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        read_result = co_await ace::io::read_query(read_fd, &byte, oversize);
        write_result = co_await ace::io::write_query(write_fd, &byte, oversize);
        send_result = co_await ace::net::send_query(socket_fd, &byte, oversize);
        sendto_result = co_await ace::net::net_interface::sendto_query(
            socket_fd,
            &byte,
            oversize,
            0,
            reinterpret_cast<const sockaddr*>(&address),
            sizeof(address));
        recv_result = co_await ace::net::recv_query(socket_fd, &byte, oversize);
    }

    static ace::task stalled_link_read(
        ace::net::connection_link& link,
        bool& entered,
        bool& completed)
    {
        char byte = 0;
        entered = true;
        (void)co_await link.read(&byte, 1);
        completed = true;
    }

    static ace::task cancel_stalled_link_read(
        ace::net::connection_link& link,
        bool& entered,
        bool& timer_fired,
        bool& read_completed,
        bool& join_failed)
    {
        auto handle = co_await ace::spawn(stalled_link_read(link, entered, read_completed));
        co_await ace::timeout(std::chrono::milliseconds(10));
        timer_fired = true;
        handle.cancel();
        join_failed = not co_await handle.join();
    }

    static ace::task read_link(
        ace::net::connection_link& link,
        char *const data,
        const std::size_t len,
        int& result)
    {
        result = co_await link.read(data, len);
    }

    static ace::task gather_runner(ace::bus<ace::core::runner*>& result) {
        result << co_await ace::get_runner{};
    }

    static ace::task read_link_after_migration(
        ace::net::connection_link& link,
        ace::core::runner *const first,
        ace::core::runner *const second,
        ace::bus<int>& result)
    {
        co_await ace::reattach(first);
        result << ((co_await ace::get_runner{}) == first ? 1 : 0);
        co_await ace::reattach(second);
        result << ((co_await ace::get_runner{}) == second ? 1 : 0);

        char byte = 0;
        const int read_result = co_await link.read(&byte, 1);
        result << (read_result == 1 ? 1 : 0);
        result << ((co_await ace::get_runner{}) == second ? 1 : 0);
    }

    template <typename value_t>
    static ace::task drain_channel(ace::bus<value_t>& channel, std::vector<value_t>& values) {
        while (not channel.empty())
            values.emplace_back(co_await channel.pull());
    }

    template <typename value_t>
    static std::vector<value_t> fetch(ace::bus<value_t>& channel) {
        std::vector<value_t> values;
        ace::schedule(drain_channel(channel, values));
        run_dispatcher();
        return values;
    }

    static void run_dispatcher() {
        ace::run();
        EXPECT_TRUE(ace::empty());
    }

    static void expect_fd_open(const int fd) {
        EXPECT_NE(-1, ::fcntl(fd, F_GETFD));
    }

    static void expect_fd_closed(const int fd) {
        errno = 0;
        EXPECT_EQ(-1, ::fcntl(fd, F_GETFD));
        EXPECT_EQ(EBADF, errno);
    }

    void TearDown() override {
        ace::cfg::g_config._runners_amount = 1;
        ace::reload();
        ace::reset_signal();
    }
};

// Verifies that a default entity is closed and has no valid descriptor.
TEST_F(io_entity_fixture, entity_default_construction) {
    test_io_entity entity;
    EXPECT_TRUE(entity.is_closed());
    EXPECT_FALSE(entity);
}

// Verifies that the parameterized entity constructor preserves its closed state.
TEST_F(io_entity_fixture, entity_param_construction) {
    // A closed state avoids assigning ownership of the synthetic descriptor.
    test_io_entity entity(42, true);
    EXPECT_TRUE(entity.is_closed());
}

// Verifies that move construction transfers the live descriptor and invalidates the source.
TEST_F(io_entity_fixture, entity_move) {
    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));
    const int owned_fd = pipe_fds[0];

    test_io_entity source(owned_fd, false);
    test_io_entity destination(std::move(source));
    EXPECT_TRUE(source.is_closed());
    EXPECT_FALSE(source);
    EXPECT_FALSE(destination.is_closed());
    EXPECT_TRUE(destination);
    expect_fd_open(owned_fd);

    { auto close = destination.close(); }
    run_dispatcher();
    expect_fd_closed(owned_fd);
    ::close(pipe_fds[1]);
}

// Verifies that extract() returns the descriptor and invalidates its former owner.
TEST_F(io_entity_fixture, entity_extract) {
    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));

    test_io_entity entity(pipe_fds[0], false);
    auto [fd, closed] = entity.extract();
    EXPECT_EQ(pipe_fds[0], fd);
    EXPECT_FALSE(closed);
    EXPECT_TRUE(entity.is_closed());
    EXPECT_FALSE(entity);
    expect_fd_open(fd);

    ::close(fd);
    ::close(pipe_fds[1]);
}

// Verifies that close() immediately invalidates the entity before async dispatch.
TEST_F(io_entity_fixture, entity_close) {
    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));
    const int owned_fd = pipe_fds[0];

    {
        test_io_entity entity(owned_fd, false);
        auto close = entity.close();
        EXPECT_TRUE(entity.is_closed());
        EXPECT_FALSE(entity);

        // The query now owns the still-open descriptor; dropping it below must
        // dispatch the close rather than letting the entity guard close it.
        expect_fd_open(owned_fd);
    }
    run_dispatcher();
    expect_fd_closed(owned_fd);
    ::close(pipe_fds[1]);
}

// Verifies is_closed() for both explicit and default closed states.
TEST_F(io_entity_fixture, entity_is_closed) {
    test_io_entity explicitly_closed(26, true);
    EXPECT_TRUE(explicitly_closed.is_closed());

    test_io_entity default_entity;
    EXPECT_TRUE(default_entity.is_closed());
}

// Verifies that destroying an invalid entity schedules no close operation.
TEST_F(io_entity_fixture, entity_guard_no_runner) {
    { test_io_entity entity; }
    EXPECT_TRUE(ace::empty());
}

// Verifies that a live entity guard closes its descriptor outside a runner context.
TEST_F(io_entity_fixture, guard_valid_fd_no_runner) {
    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));
    const int owned_fd = pipe_fds[0];

    { test_io_entity entity(owned_fd, false); }
    run_dispatcher();
    expect_fd_closed(owned_fd);
    ::close(pipe_fds[1]);
}

// Verifies that a guard marked closed does not close the descriptor again.
TEST_F(io_entity_fixture, guard_already_closed) {
    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));

    { test_io_entity entity(pipe_fds[0], true); }
    expect_fd_open(pipe_fds[0]);
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
}

// Verifies that an exact-size binary read never writes a trailing NUL over a canary.
TEST_F(io_entity_fixture, read_query_exact_buffer_preserves_canary_and_binary_data) {
    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));
    const std::array<unsigned char, 4> payload = {0x41, 0x00, 0xFF, 0x42};
    ASSERT_EQ(
        static_cast<ssize_t>(payload.size()),
        ::write(pipe_fds[1], payload.data(), payload.size()));

    exact_read_storage storage;
    int result = INT_MIN;
    ace::schedule(read_exact(pipe_fds[0], storage, result));
    run_dispatcher();

    EXPECT_EQ(static_cast<int>(payload.size()), result);
    EXPECT_EQ(payload, storage.bytes);
    // A canary adjacent to an exact-size destination detects the historical
    // _buf[_res] terminator write while the embedded NUL proves binary safety.
    EXPECT_EQ(0xA5, storage.canary);
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
}

// Verifies that query construction preserves the full io_uring length boundary.
TEST_F(io_entity_fixture, io_query_lengths_preserve_uint_max_boundary) {
    char byte = 0;
    constexpr auto max_length = static_cast<std::size_t>(UINT_MAX);
    constexpr auto almost_max_length = max_length - 1U;
    sockaddr_in address {};
    address.sin_family = AF_INET;

    ace::io::read_query read(0, &byte, max_length);
    ace::io::read_query almost_max_read(0, &byte, almost_max_length);
    ace::io::write_query write(1, &byte, max_length);
    ace::net::send_query send(2, &byte, max_length);
    ace::net::recv_query recv(3, &byte, max_length);
    ace::net::net_interface::sendto_query sendto(
        4,
        &byte,
        max_length,
        0,
        reinterpret_cast<const sockaddr*>(&address),
        sizeof(address));

    // These constructors do not submit I/O, so a one-byte object safely proves
    // the public query representation reaches UINT_MAX without truncation.
    EXPECT_EQ(max_length, read._nbytes);
    EXPECT_EQ(almost_max_length, almost_max_read._nbytes);
    EXPECT_EQ(max_length, write._nbytes);
    EXPECT_EQ(max_length, send._len);
    EXPECT_EQ(max_length, recv._len);
    EXPECT_EQ(max_length, sendto._len);
    EXPECT_TRUE(ace::services::kernel_controller::is_io_length_supported(max_length));
    EXPECT_TRUE(ace::services::kernel_controller::is_io_length_supported(almost_max_length));
    EXPECT_FALSE(ace::services::kernel_controller::is_io_length_supported(max_length + 1U));
}

// Verifies that typed send, recv and sendto use complete byte lengths without consuming the entities.
TEST_F(io_entity_fixture, typed_network_queries_preserve_byte_lengths) {
    int sockets[2];
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
    ace::net::connection connection(sockets[0], false);
    ace::net::net_interface interface(sockets[1], false);
    sockaddr_in address {};
    address.sin_family = AF_INET;
    const auto* destination = reinterpret_cast<const sockaddr*>(&address);

    std::vector<std::uint16_t> vector {1, 2, 3};
    std::array<std::uint32_t, 2> array {4, 5};
    std::span fixed(array);
    std::span<std::uint16_t> dynamic(vector);
    std::span<std::uint32_t> empty;
    const auto check_range = [&](auto& range, const std::size_t expected_bytes) {
        // Query construction performs no I/O. The published length can be
        // checked for all families without touching a kernel controller.
        EXPECT_EQ(expected_bytes, connection.send(range)._len);
        EXPECT_EQ(expected_bytes, connection.recv(range)._len);
        EXPECT_EQ(expected_bytes, interface.sendto(range, 0, destination, sizeof(address))._len);
    };

    check_range(vector, 3 * sizeof(std::uint16_t));
    check_range(array, 2 * sizeof(std::uint32_t));
    check_range(fixed, 2 * sizeof(std::uint32_t));
    check_range(dynamic, 3 * sizeof(std::uint16_t));
    check_range(empty, 0);
    vector.clear();
    check_range(vector, 0);
    std::array<std::uint32_t, 0> empty_array;
    check_range(empty_array, 0);
    EXPECT_FALSE(connection.is_closed());
    EXPECT_FALSE(interface.is_closed());
    const auto [connection_fd, connection_closed] = connection.extract();
    const auto [interface_fd, interface_closed] = interface.extract();
    EXPECT_EQ(sockets[0], connection_fd);
    EXPECT_EQ(sockets[1], interface_fd);
    EXPECT_FALSE(connection_closed);
    EXPECT_FALSE(interface_closed);
    EXPECT_EQ(0, ::close(sockets[0]));
    EXPECT_EQ(0, ::close(sockets[1]));
}

// Verifies that every raw read/write/send/receive query reports oversize input asynchronously.
TEST_F(io_entity_fixture, oversize_io_queries_return_eoverflow_without_submission) {
    int pipe_fds[2] = {-1, -1};
    int socket_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, socket_fds));
    char byte = 0;
    int read_result = INT_MIN;
    int write_result = INT_MIN;
    int send_result = INT_MIN;
    int sendto_result = INT_MIN;
    int recv_result = INT_MIN;

    ace::schedule(await_oversize_queries(
        pipe_fds[0],
        pipe_fds[1],
        socket_fds[0],
        byte,
        read_result,
        write_result,
        send_result,
        sendto_result,
        recv_result));
    run_dispatcher();

    // A common negative errno result is observable without allocating or
    // submitting a gigantic buffer; any submission would instead require the
    // caller's one-byte storage to remain valid for kernel access.
    EXPECT_EQ(-EOVERFLOW, read_result);
    EXPECT_EQ(-EOVERFLOW, write_result);
    EXPECT_EQ(-EOVERFLOW, send_result);
    EXPECT_EQ(-EOVERFLOW, sendto_result);
    EXPECT_EQ(-EOVERFLOW, recv_result);
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
    ::close(socket_fds[0]);
    ::close(socket_fds[1]);
}

// Verifies that direct kernel wrappers reject oversize arguments before touching the ring.
TEST_F(io_entity_fixture, kernelic_rejects_oversize_lengths_without_submission) {
    test_kernel_observer observer;
    char byte = 0;
    iovec vec {&byte, 1};
    sockaddr_in address {};
    address.sin_family = AF_INET;
    const auto oversize = static_cast<std::size_t>(UINT_MAX) + 1U;

    // These calls deliberately use no initialized controller: returning false
    // before submit proves the guard precedes every liburing conversion/access.
    EXPECT_FALSE(ace::services::kernel_controller::read(&observer, 0, &byte, oversize, 0));
    EXPECT_FALSE(ace::services::kernel_controller::write(&observer, 0, &byte, oversize, 0));
    EXPECT_FALSE(ace::services::kernel_controller::send(&observer, 0, &byte, oversize, 0));
    EXPECT_FALSE(ace::services::kernel_controller::send_zc(&observer, 0, &byte, oversize, 0, 0));
    EXPECT_FALSE(ace::services::kernel_controller::send_zc_fixed(&observer, 0, &byte, oversize, 0, 0, 0));
    EXPECT_FALSE(ace::services::kernel_controller::sendto(
        &observer,
        0,
        &byte,
        oversize,
        0,
        reinterpret_cast<const sockaddr*>(&address),
        sizeof(address)));
    EXPECT_FALSE(ace::services::kernel_controller::recv(&observer, 0, &byte, oversize, 0));
    EXPECT_FALSE(ace::services::kernel_controller::writev(&observer, 0, &vec, oversize, 0, 0));
}

// Verifies that a failed io_uring initialization is observable and never touches a null ring.
TEST_F(io_entity_fixture, kernelic_init_failure_reports_availability_and_rejects_ring_operations) {
    const kernel_init_override init_override {reject_kernel_queue_init};
    test_kernel_observer observer;
    int fds[1] = {-1};

    // The injected -EPERM must flow through every direct controller API so no
    // caller can mistake an unusable thread-local ring for a usable one.
    EXPECT_FALSE(ace::services::kernel_controller::available());
    EXPECT_EQ(-EPERM, ace::services::kernel_controller::initialization_error());
    EXPECT_FALSE(ace::services::kernel_controller::nop(&observer));
    EXPECT_EQ(-EPERM, ace::services::kernel_controller::register_files(fds, 1));
    EXPECT_EQ(-EPERM, ace::services::kernel_controller::register_files_update(0, -1));
    EXPECT_EQ(-EPERM, ace::services::kernel_controller::unregister_files());
    EXPECT_FALSE(ace::services::kernel_controller::ping());
    // Status and rejected direct operations must not enqueue a polling service
    // that cannot ever receive a CQE.
    EXPECT_TRUE(ace::empty());
}

// Verifies that an I/O query returns the exact ring initialization error without suspending.
TEST_F(io_entity_fixture, io_query_returns_kernel_init_error_without_submission) {
    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));
    int result = INT_MIN;
    const kernel_init_override init_override {reject_kernel_queue_init};

    ace::schedule(read_after_kernel_init_failure(pipe_fds[0], result));
    run_dispatcher();

    // The coroutine finishes immediately instead of installing a router that
    // cannot receive a CQE from an unavailable ring.
    EXPECT_EQ(-EPERM, result);
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
}

// Verifies file output reports init failure without writing through the blocking fallback.
TEST_F(io_entity_fixture, file_output_reports_kernel_init_error_without_fallback_bytes) {
    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));
    ASSERT_NE(-1, ::fcntl(pipe_fds[0], F_SETFL, O_NONBLOCK));
    ace::fs::file_link output {pipe_fds[1], true};
    outcast_init_failure.store(INT_MIN, std::memory_order_relaxed);
    const outcast_handler_override handler_override {record_outcast_init_failure};
    const kernel_init_override init_override {reject_kernel_queue_init};

    ace::schedule(write_file_link(output, "B38 injected init failure"));
    run_dispatcher();

    // Exact error plus an empty nonblocking pipe proves the failed async submit
    // was observed without silently switching to the blocking writev path.
    EXPECT_EQ(-EPERM, outcast_init_failure.load(std::memory_order_relaxed));
    char byte = 0;
    errno = 0;
    EXPECT_EQ(-1, ::read(pipe_fds[0], &byte, 1));
    EXPECT_EQ(EAGAIN, errno);
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
}

// Verifies repeated successful outcast completions preserve exact file output without sanitizer leaks.
TEST_F(io_entity_fixture, file_output_reuses_completed_outcast_commands_without_payload_leaks) {
    if (not ace::services::kernel_controller::available()) {
        // Environments that deny io_uring exercise the deterministic failure
        // branch above; successful recycle coverage requires actual CQEs.
        EXPECT_LT(ace::services::kernel_controller::initialization_error(), 0);
        return;
    }

    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));
    ace::fs::file_link output {pipe_fds[1], true};
    constexpr std::string_view payload {"completed payload"};
    constexpr int repeats = 3;

    ace::schedule(write_file_link(output, payload, repeats));
    run_dispatcher();

    std::array<char, payload.size() * repeats> bytes {};
    // Exact bytes verify all recycled commands reached successful CQEs; the
    // ASan+LSan run supplies the payload-lifetime regression assertion.
    ASSERT_EQ(static_cast<ssize_t>(bytes.size()), ::read(pipe_fds[0], bytes.data(), bytes.size()));
    EXPECT_EQ("completed payloadcompleted payloadcompleted payload",
              std::string_view(bytes.data(), bytes.size()));
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
}

// Verifies that a stalled connection_link read no longer blocks a sibling timer and is cancelable.
TEST_F(io_entity_fixture, connection_link_stalled_read_keeps_runner_responsive_and_cancels) {
    int socket_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, socket_fds));
    bool entered = false;
    bool timer_fired = false;
    bool read_completed = false;
    bool join_failed = false;

    {
        ace::net::connection_link link(socket_fds[0], false);
        ace::schedule(cancel_stalled_link_read(
            link,
            entered,
            timer_fired,
            read_completed,
            join_failed));
        run_dispatcher();

        // The timeout is serviced while the receive is pending; the old
        // blocking ::recv path could not reach this line until the peer wrote.
        EXPECT_TRUE(entered);
        EXPECT_TRUE(timer_fired);
        EXPECT_FALSE(read_completed);
        EXPECT_TRUE(join_failed);
    }
    run_dispatcher();
    ::close(socket_fds[1]);
}

// Verifies that connection_link preserves partial data, EOF, and kernel errno results.
TEST_F(io_entity_fixture, connection_link_read_preserves_partial_eof_and_error_results) {
    const std::array<char, 2> payload = {'A', 'B'};
    char data[4] = {};
    int result = INT_MIN;

    int partial_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, partial_fds));
    {
        ace::net::connection_link link(partial_fds[0], false);
        ASSERT_EQ(static_cast<ssize_t>(payload.size()), ::write(partial_fds[1], payload.data(), payload.size()));
        ace::schedule(read_link(link, data, sizeof(data), result));
        run_dispatcher();
        // A short successful result distinguishes partial data from EOF and
        // proves the link uses the receive query's raw byte contract.
        EXPECT_EQ(static_cast<int>(payload.size()), result);
        EXPECT_EQ(payload[0], data[0]);
        EXPECT_EQ(payload[1], data[1]);

        ::close(partial_fds[1]);
        result = INT_MIN;
        ace::schedule(read_link(link, data, sizeof(data), result));
        run_dispatcher();
        EXPECT_EQ(0, result);
    }
    run_dispatcher();

    int error_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, error_fds));
    {
        ace::net::connection_link link(error_fds[0], false);
        // Keeping the object's positive FD while closing the OS descriptor
        // makes io_uring report EBADF instead of triggering query's invalid-FD guard.
        ASSERT_EQ(0, ::close(error_fds[0]));
        result = INT_MIN;
        ace::schedule(read_link(link, data, sizeof(data), result));
        run_dispatcher();
        EXPECT_EQ(-EBADF, result);
    }
    run_dispatcher();
    ::close(error_fds[1]);
}

// Verifies that a connection_link receive resumes on the runner selected before submission.
TEST_F(io_entity_fixture, connection_link_read_preserves_runner_after_migration) {
    ace::cfg::g_config._runners_amount = 2;
    ace::reload();
    ace::bus<ace::core::runner*> runners_channel;
    ace::schedule(gather_runner(runners_channel));
    ace::schedule(gather_runner(runners_channel));
    ace::run();
    const auto runners = fetch(runners_channel);
    ASSERT_EQ(2u, runners.size());
    ASSERT_NE(runners[0], runners[1]);

    int socket_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, socket_fds));
    ASSERT_EQ(1, ::write(socket_fds[1], "x", 1));
    ace::bus<int> result;
    {
        ace::net::connection_link link(socket_fds[0], false);
        ace::schedule(read_link_after_migration(link, runners[0], runners[1], result));
        ace::run();
        EXPECT_TRUE(ace::empty());
    }
    ace::run();
    ::close(socket_fds[1]);

    const auto values = fetch(result);
    ASSERT_EQ(4u, values.size());
    // The final marker proves completion was routed back to the runner that
    // submitted the receive after both explicit migration steps.
    EXPECT_EQ(1, values[0]);
    EXPECT_EQ(1, values[1]);
    EXPECT_EQ(1, values[2]);
    EXPECT_EQ(1, values[3]);
}

// Verifies that move assignment closes the old descriptor and keeps the incoming one.
TEST_F(io_entity_fixture, entity_move_assignment_releases_old_and_keeps_incoming) {
    int old_pipe[2] = {-1, -1};
    int incoming_pipe[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(old_pipe));
    ASSERT_EQ(0, ::pipe(incoming_pipe));
    const int old_fd = old_pipe[0];
    const int incoming_fd = incoming_pipe[0];

    test_io_entity destination(old_fd, false);
    test_io_entity source(incoming_fd, false);
    destination = std::move(source);

    EXPECT_TRUE(source.is_closed());
    EXPECT_FALSE(source);
    EXPECT_FALSE(destination.is_closed());
    expect_fd_open(old_fd);
    expect_fd_open(incoming_fd);

    // Move assignment dispatches cleanup of the destination's former owner;
    // the transferred descriptor must remain independently valid.
    run_dispatcher();
    expect_fd_closed(old_fd);
    expect_fd_open(incoming_fd);

    { auto close = destination.close(); }
    run_dispatcher();
    expect_fd_closed(incoming_fd);
    ::close(old_pipe[1]);
    ::close(incoming_pipe[1]);
}

// Verifies that self-move assignment is a no-op for descriptor ownership.
TEST_F(io_entity_fixture, entity_self_move_preserves_ownership) {
    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));
    const int owned_fd = pipe_fds[0];

    test_io_entity entity(owned_fd, false);
    auto* self = &entity;
    entity = std::move(*self);
    EXPECT_TRUE(entity);
    EXPECT_FALSE(entity.is_closed());
    expect_fd_open(owned_fd);

    { auto close = entity.close(); }
    run_dispatcher();
    expect_fd_closed(owned_fd);
    ::close(pipe_fds[1]);
}

// Verifies that awaiting an entity-owned close closes its sole descriptor once.
TEST_F(io_entity_fixture, entity_close_awaited_single_ownership) {
    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));
    const int owned_fd = pipe_fds[0];
    test_io_entity entity(owned_fd, false);
    int result = INT_MIN;

    ace::schedule(await_close(entity, result));
    run_dispatcher();
    EXPECT_EQ(0, result);
    EXPECT_TRUE(entity.is_closed());
    EXPECT_FALSE(entity);
    expect_fd_closed(owned_fd);
    ::close(pipe_fds[1]);
}

// Verifies that discarding an entity-owned close still dispatches exactly one close.
TEST_F(io_entity_fixture, entity_close_discarded_single_ownership) {
    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));
    const int owned_fd = pipe_fds[0];

    {
        test_io_entity entity(owned_fd, false);
        { auto close = entity.close(); }
        EXPECT_TRUE(entity.is_closed());
        EXPECT_FALSE(entity);
    }
    run_dispatcher();
    expect_fd_closed(owned_fd);

    // Reusing the exact descriptor number turns a delayed duplicate close into
    // an observable failure instead of a harmless EBADF on the old descriptor.
    ASSERT_EQ(owned_fd, ::dup2(pipe_fds[1], owned_fd));
    expect_fd_open(owned_fd);
    ace::run();
    EXPECT_TRUE(ace::empty());
    expect_fd_open(owned_fd);
    ::close(owned_fd);
    ::close(pipe_fds[1]);
}

// Verifies that repeated close() is an awaited no-op after the first ownership transfer.
TEST_F(io_entity_fixture, entity_close_repeated_is_idempotent) {
    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));
    const int owned_fd = pipe_fds[0];
    test_io_entity entity(owned_fd, false);
    int first_result = INT_MIN;
    int second_result = INT_MIN;

    ace::schedule(await_close_twice(entity, first_result, second_result));
    run_dispatcher();
    EXPECT_EQ(0, first_result);
    EXPECT_EQ(0, second_result);
    EXPECT_TRUE(entity.is_closed());
    EXPECT_FALSE(entity);
    expect_fd_closed(owned_fd);
    ::close(pipe_fds[1]);
}

// Verifies that discarding a directly constructed close_query does not take FD ownership.
TEST_F(io_entity_fixture, direct_close_query_discard_remains_non_owning) {
    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));

    { ace::io::close_query query(pipe_fds[0]); }
    expect_fd_open(pipe_fds[0]);
    EXPECT_TRUE(ace::empty());
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
}

// Verifies bind, connect and listen transfer FD ownership at query creation.
TEST_F(io_entity_fixture, transitions_own_socket_before_await) {
    using socket_type = ace::net::socket_entity<AF_INET, SOCK_STREAM>;
    using stream_type = ace::net::stream_mode_entity<AF_INET, SOCK_STREAM>;
    const auto source_is_consumed = [&](auto start, auto make_entity) {
        const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        ASSERT_GE(fd, 0);
        auto source = make_entity(fd);
        {
            auto request = start(source);
            auto moved_request = std::move(request);
            // The query must keep the FD alive even though source was consumed.
            EXPECT_TRUE(source.is_closed());
            expect_fd_open(fd);
            (void)moved_request;
        }
        // Draining the dispatcher checks that discarding the query releases its FD.
        run_dispatcher();
        const auto [remaining_fd, closed] = source.extract();
        if (not closed)
            (void)::close(remaining_fd);
        else {
            const int result = ::fcntl(fd, F_GETFD);
            EXPECT_EQ(-1, result);
            if (result != -1)
                (void)::close(fd);
        }
    };
    const auto make_socket = [](int fd) { return socket_type(fd); };
    source_is_consumed([](auto& source) { return source.bind(INADDR_LOOPBACK, 0); }, make_socket);
    source_is_consumed([](auto& source) { return source.connect(INADDR_LOOPBACK, 1); }, make_socket);
    source_is_consumed([](auto& source) { return source.listen(); },
        [](int fd) { return stream_type(fd, false); });
}

// Verifies a successful accept CQE owns the accepted FD before the waiter resumes.
TEST_F(io_entity_fixture, accept_query_closes_unclaimed_completion) {
    const int listener_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(listener_fd, 0);
    const int accepted_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ace::net::listener listener(listener_fd, false);
    ASSERT_GE(accepted_fd, 0);
    {
        auto request = listener.accept();
        request.on_result(accepted_fd);
        // Dropping a successful query models the waiter being canceled before resume.
        expect_fd_open(accepted_fd);
    }
    const auto status = ::fcntl(accepted_fd, F_GETFD);
    EXPECT_EQ(-1, status);
    if (status != -1)
        (void)::close(accepted_fd);
    const auto [fd, closed] = listener.extract();
    EXPECT_EQ(listener_fd, fd);
    EXPECT_FALSE(closed);
    EXPECT_EQ(0, ::close(fd));
}

// Verifies that connection::recv(vector) writes only the vector's logical size.
TEST_F(io_entity_fixture, connection_recv_vector_uses_logical_size) {
    int socket_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, socket_fds));
    ace::net::connection connection(socket_fds[0], false);
    const std::array<char, 6> payload = {'a', 'b', 'c', 'd', 'e', 'f'};
    ASSERT_EQ(
        static_cast<ssize_t>(payload.size()),
        ::write(socket_fds[1], payload.data(), payload.size()));

    std::vector<char> buffer;
    buffer.reserve(32);
    buffer.resize(3, '?');
    int result = INT_MIN;
    ace::schedule(receive_vector(connection, buffer, result));
    run_dispatcher();

    // Capacity is intentionally much larger: receiving three bytes proves the
    // public overload uses size(), not writable-but-logically-absent capacity.
    EXPECT_EQ(3, result);
    EXPECT_EQ((std::vector<char>{'a', 'b', 'c'}), buffer);
    { auto close = connection.close(); }
    run_dispatcher();
    ::close(socket_fds[1]);
}

// Verifies that connection::recv(string) writes only the string's logical size.
TEST_F(io_entity_fixture, connection_recv_string_uses_logical_size) {
    int socket_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, socket_fds));
    ace::net::connection connection(socket_fds[0], false);
    const std::string payload = "uvwxyz";
    ASSERT_EQ(
        static_cast<ssize_t>(payload.size()),
        ::write(socket_fds[1], payload.data(), payload.size()));

    std::string buffer;
    buffer.reserve(32);
    buffer.resize(3, '?');
    int result = INT_MIN;
    ace::schedule(receive_string(connection, buffer, result));
    run_dispatcher();

    // The reserve/resize difference distinguishes logical writable characters
    // from spare capacity without relying on implementation internals.
    EXPECT_EQ(3, result);
    EXPECT_EQ("uvw", buffer);
    { auto close = connection.close(); }
    run_dispatcher();
    ::close(socket_fds[1]);
}


namespace {

struct counted_observer final : ace::services::kernel_observer {
    int calls = 0;
    int result = INT_MIN;
    void on_result(int value) override { ++calls; result = value; }
};

ace::task submit_with_service_failure(bool& accepted, int& error, counted_observer& observer) {
    const service_failure_scope<ace::services::kernel_controller> failure;
    accepted = ace::services::kernel_controller::nop(&observer);
    error = observer._submission_error;
    co_return;
}

ace::task submit_until_overflow_failure(
    std::vector<counted_observer>& observers, std::size_t& accepted, int& error)
{
    const slab_failure_scope failure {slab_failure_scope::allocation};
    for (auto& observer : observers) {
        if (not ace::services::kernel_controller::nop(&observer)) {
            error = observer._submission_error;
            co_return;
        }
        ++accepted;
    }
}

} // namespace

// Verifies direct submission rejects service allocation failure without a callback.
TEST_F(io_entity_fixture, direct_submit_returns_false_on_service_allocation_failure) {
    ASSERT_TRUE(ace::services::kernel_controller::available());
    counted_observer observer;
    bool accepted = true;
    int error = 0;
    ace::schedule(submit_with_service_failure(accepted, error, observer));
    ace::run();
    EXPECT_FALSE(accepted);
    EXPECT_EQ(-ENOMEM, error);
    EXPECT_EQ(0, observer.calls);
    EXPECT_TRUE(ace::empty());
}

// Verifies awaited I/O returns -ENOMEM instead of suspending on rejected submission.
TEST_F(io_entity_fixture, awaited_io_returns_enomem_on_service_allocation_failure) {
    ASSERT_TRUE(ace::services::kernel_controller::available());
    int pipe_fds[2];
    ASSERT_EQ(0, ::pipe(pipe_fds));
    int result = INT_MIN;
    {
        const service_failure_scope<ace::services::kernel_controller> failure;
        ace::schedule(read_after_kernel_init_failure(pipe_fds[0], result));
        ace::run();
    }
    EXPECT_EQ(-ENOMEM, result);
    EXPECT_TRUE(ace::empty());
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
}

// Verifies overflow allocation failure preserves accepted requests and drains query accounting.
TEST_F(io_entity_fixture, overflow_allocation_failure_preserves_accepted_requests) {
    ASSERT_TRUE(ace::services::kernel_controller::available());
    // Existing shuffled tests can leave reusable overflow slabs; fill them too.
    std::vector<counted_observer> observers(32768);
    std::size_t accepted = 0;
    int error = 0;
    ace::schedule(submit_until_overflow_failure(observers, accepted, error));
    ace::run();
    EXPECT_GE(accepted, ace::services::kernel_controller::max_entries);
    ASSERT_LT(accepted, observers.size());
    EXPECT_EQ(-ENOMEM, error);
    for (std::size_t i = 0; i < accepted; ++i) {
        EXPECT_EQ(1, observers[i].calls) << i;
        EXPECT_EQ(0, observers[i].result) << i;
    }
    EXPECT_EQ(0, observers[accepted].calls);
    EXPECT_TRUE(ace::empty());
    // Successful retry proves both the ring and the overflow queue remain usable.
    counted_observer retry;
    EXPECT_TRUE(ace::services::kernel_controller::nop(&retry));
    ace::run();
    EXPECT_EQ(1, retry.calls);
}

// Verifies fire-and-forget allocation failure releases the command and reports -ENOMEM.
TEST_F(io_entity_fixture, file_output_reports_allocation_failure_without_fallback_bytes) {
    ASSERT_TRUE(ace::services::kernel_controller::available());
    int pipe_fds[2];
    ASSERT_EQ(0, ::pipe2(pipe_fds, O_NONBLOCK));
    ace::fs::file_link link {pipe_fds[1], true};
    outcast_init_failure.store(INT_MIN, std::memory_order_relaxed);
    const outcast_handler_override handler {record_outcast_init_failure};
    {
        const service_failure_scope<ace::services::kernel_controller> failure;
        ace::schedule(write_file_link(link, "allocation failure"));
        ace::run();
    }
    EXPECT_EQ(-ENOMEM, outcast_init_failure.load(std::memory_order_relaxed));
    char byte;
    EXPECT_EQ(-1, ::read(pipe_fds[0], &byte, 1));
    EXPECT_EQ(EAGAIN, errno);
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
}

namespace {
struct accept_result {
    bool entered = false;
    sockaddr_in peer{};
    bool completed = false;
    bool connected = false;
    int received = INT_MIN;
    char byte = 0;
    std::string error;
};

ace::task accept_into_storage(ace::net::listener& listener, sockaddr* address,
                              socklen_t* length, accept_result& result) {
    result.entered = true;
    auto connection = co_await listener.accept(address, length, SOCK_CLOEXEC);
    result.connected = static_cast<bool>(connection);
    if (result.connected) {
        // Net entities expose address metadata as fields, with no address accessor.
        result.peer = connection._peer_sin;
        result.received = co_await connection.recv(&result.byte, 1);
        (void)co_await connection.close();
    } else {
        result.error = connection.error();
    }
    (void)co_await listener.close();
    result.completed = true;
}

struct native_accept_client {
    int fd = -1;
    ~native_accept_client() { if (fd >= 0) ::close(fd); }
};
}

// Verifies the public accept overload fills peer address/length and returns usable ownership.
TEST_F(io_entity_fixture, listener_accept_external_address_and_length) {
    const int server_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(server_fd, 0);
    ace::net::listener listener(server_fd, false);
    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(0, ::bind(server_fd, reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)));
    ASSERT_EQ(0, ::listen(server_fd, 1));
    socklen_t endpoint_length = sizeof(endpoint);
    ASSERT_EQ(0, ::getsockname(server_fd, reinterpret_cast<sockaddr*>(&endpoint), &endpoint_length));
    native_accept_client client{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    ASSERT_GE(client.fd, 0);
    ASSERT_EQ(0, ::connect(client.fd, reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)));
    ASSERT_EQ(1, ::send(client.fd, "x", 1, MSG_NOSIGNAL));
    sockaddr_in client_endpoint{};
    socklen_t client_length = sizeof(client_endpoint);
    ASSERT_EQ(0, ::getsockname(client.fd, reinterpret_cast<sockaddr*>(&client_endpoint), &client_length));
    sockaddr_storage peer{};
    socklen_t peer_length = sizeof(peer);
    accept_result result;
    ace::schedule(accept_into_storage(listener, reinterpret_cast<sockaddr*>(&peer), &peer_length, result));
    run_dispatcher();
    ASSERT_TRUE(result.completed);
    ASSERT_TRUE(result.connected) << result.error;
    EXPECT_EQ(sizeof(sockaddr_in), peer_length);
    sockaddr_in actual{};
    std::memcpy(&actual, &peer, sizeof(actual));
    EXPECT_EQ(AF_INET, actual.sin_family);
    EXPECT_EQ(client_endpoint.sin_addr.s_addr, actual.sin_addr.s_addr);
    EXPECT_EQ(client_endpoint.sin_port, actual.sin_port);
    EXPECT_EQ(1, result.received);
    EXPECT_EQ('x', result.byte);
    expect_fd_closed(server_fd);
}

// Verifies accept on a non-listening TCP socket returns an error without changing output storage.
TEST_F(io_entity_fixture, listener_accept_external_address_error) {
    const int server_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(server_fd, 0);
    ace::net::listener listener(server_fd, false);
    sockaddr_in peer{};
    peer.sin_port = htons(1234);
    socklen_t peer_length = sizeof(peer);
    accept_result result;
    ace::schedule(accept_into_storage(listener, reinterpret_cast<sockaddr*>(&peer), &peer_length, result));
    run_dispatcher();
    ASSERT_TRUE(result.completed);
    EXPECT_FALSE(result.connected);
    EXPECT_EQ(std::string(std::strerror(EINVAL)), result.error);
    EXPECT_EQ(sizeof(peer), peer_length);
    EXPECT_EQ(htons(1234), peer.sin_port);
    expect_fd_closed(server_fd);
}


namespace {
::testing::AssertionResult prepare_accept_loopback(ace::net::listener& listener,
    native_accept_client& client, sockaddr_in& client_endpoint) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return ::testing::AssertionFailure() << "socket: " << errno;
    sockaddr_in stale_peer{};
    stale_peer.sin_family = AF_INET;
    stale_peer.sin_port = htons(1234);
    stale_peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    listener = ace::net::listener(fd, false, sockaddr_in{}, stale_peer);
    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)) != 0)
        return ::testing::AssertionFailure() << "bind: " << errno;
    if (::listen(fd, 1) != 0) return ::testing::AssertionFailure() << "listen: " << errno;
    socklen_t size = sizeof(endpoint);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&endpoint), &size) != 0)
        return ::testing::AssertionFailure() << "getsockname: " << errno;
    client.fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (client.fd < 0) return ::testing::AssertionFailure() << "client socket: " << errno;
    if (::connect(client.fd, reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)) != 0)
        return ::testing::AssertionFailure() << "connect: " << errno;
    if (::send(client.fd, "x", 1, MSG_NOSIGNAL) != 1)
        return ::testing::AssertionFailure() << "send: " << errno;
    size = sizeof(client_endpoint);
    if (::getsockname(client.fd, reinterpret_cast<sockaddr*>(&client_endpoint), &size) != 0)
        return ::testing::AssertionFailure() << "client getsockname: " << errno;
    return ::testing::AssertionSuccess();
}
}

// Verifies accept never reads beyond a genuinely short address allocation, even after addrlen grows.
TEST_F(io_entity_fixture, listener_accept_short_address_storage) {
    for (const socklen_t capacity : {1u, 2u, 7u, 15u}) {
        SCOPED_TRACE(capacity);
        ace::net::listener listener;
        native_accept_client client;
        sockaddr_in expected_peer{};
        ASSERT_TRUE(prepare_accept_loopback(listener, client, expected_peer));
        // Exact heap sizes expose a full sockaddr_in read to ASan instead of hiding
        // the overread inside a larger sockaddr_storage object.
        auto bytes = std::make_unique<unsigned char[]>(capacity);
        std::memset(bytes.get(), 0xA5, capacity);
        socklen_t length = capacity;
        accept_result result;
        ace::schedule(accept_into_storage(listener, reinterpret_cast<sockaddr*>(bytes.get()), &length, result));
        run_dispatcher();
        ASSERT_TRUE(result.completed);
        ASSERT_TRUE(result.connected) << result.error;
        EXPECT_EQ(sizeof(sockaddr_in), length);
        EXPECT_EQ(0, std::memcmp(bytes.get(), &expected_peer, capacity));
        sockaddr_in expected_metadata{};
        std::memcpy(&expected_metadata, &expected_peer, capacity);
        EXPECT_EQ(0, std::memcmp(&result.peer, &expected_metadata, sizeof(expected_metadata)));
        EXPECT_EQ(1, result.received);
        EXPECT_EQ('x', result.byte);
        EXPECT_TRUE(listener.is_closed());
    }
}

// Verifies zero-capacity output is untouched while actual addrlen and a usable connection are returned.
TEST_F(io_entity_fixture, listener_accept_zero_address_capacity) {
    ace::net::listener listener;
    native_accept_client client;
    sockaddr_in expected_peer{};
    ASSERT_TRUE(prepare_accept_loopback(listener, client, expected_peer));
    auto byte = std::make_unique<unsigned char>(0xA5);
    socklen_t length = 0;
    accept_result result;
    ace::schedule(accept_into_storage(listener, reinterpret_cast<sockaddr*>(byte.get()), &length, result));
    run_dispatcher();
    ASSERT_TRUE(result.completed);
    ASSERT_TRUE(result.connected) << result.error;
    EXPECT_EQ(sizeof(sockaddr_in), length);
    EXPECT_EQ(0xA5, *byte);
    const sockaddr_in empty{};
    EXPECT_EQ(0, std::memcmp(&empty, &result.peer, sizeof(empty)));
    EXPECT_EQ(1, result.received);
    EXPECT_EQ('x', result.byte);
    EXPECT_TRUE(listener.is_closed());
}

// Verifies a null address suppresses output with either a null or ignored length pointer.
TEST_F(io_entity_fixture, listener_accept_null_address_storage) {
    for (const bool with_length : {false, true}) {
        ace::net::listener listener;
        native_accept_client client;
        sockaddr_in expected_peer{};
        ASSERT_TRUE(prepare_accept_loopback(listener, client, expected_peer));
        socklen_t ignored_length = 31;
        accept_result result;
        ace::schedule(accept_into_storage(listener, nullptr,
            with_length ? &ignored_length : nullptr, result));
        run_dispatcher();
        ASSERT_TRUE(result.completed);
        ASSERT_TRUE(result.connected) << result.error;
        EXPECT_EQ(31u, ignored_length);
        const sockaddr_in empty{};
        // A previous peer must not survive when this accept requested no address.
        EXPECT_EQ(0, std::memcmp(&empty, &result.peer, sizeof(empty)));
        EXPECT_EQ(1, result.received);
        EXPECT_EQ('x', result.byte);
        EXPECT_TRUE(listener.is_closed());
    }
}

// Verifies a nonnull address with a missing length produces the kernel error without dereferencing null.
TEST_F(io_entity_fixture, listener_accept_missing_address_length) {
    ace::net::listener listener;
    native_accept_client client;
    sockaddr_in expected_peer{};
    ASSERT_TRUE(prepare_accept_loopback(listener, client, expected_peer));
    sockaddr_in output{};
    output.sin_port = htons(1234);
    accept_result result;
    ace::schedule(accept_into_storage(listener, reinterpret_cast<sockaddr*>(&output), nullptr, result));
    run_dispatcher();
    ASSERT_TRUE(result.completed);
    EXPECT_FALSE(result.connected);
    EXPECT_EQ(std::string(std::strerror(EFAULT)), result.error);
    EXPECT_EQ(htons(1234), output.sin_port);
    EXPECT_TRUE(listener.is_closed());
}

namespace {
ace::task cancel_accept_into_storage(ace::net::listener& listener, sockaddr* address,
    socklen_t* length, accept_result& result, bool& suspended, bool& canceled) {
    auto handle = co_await ace::spawn(accept_into_storage(listener, address, length, result));
    co_await ace::timeout(std::chrono::milliseconds(1));
    suspended = result.entered && !result.completed;
    handle.cancel();
    canceled = !co_await handle.join();
    (void)co_await listener.close();
}
}

// Verifies cancellation releases pending short/null-output accepts without touching output or completing the body.
TEST_F(io_entity_fixture, listener_accept_optional_address_cancellation) {
    for (const bool null_output : {false, true}) {
        const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        ASSERT_GE(fd, 0);
        ace::net::listener listener(fd, false);
        sockaddr_in endpoint{};
        endpoint.sin_family = AF_INET;
        endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ASSERT_EQ(0, ::bind(fd, reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)));
        ASSERT_EQ(0, ::listen(fd, 1));
        auto byte = std::make_unique<unsigned char>(0xA5);
        socklen_t length = 1;
        accept_result result;
        bool suspended = false;
        bool canceled = false;
        // No client connects: the task must be suspended in accept when canceled.
        ace::schedule(cancel_accept_into_storage(listener,
            null_output ? nullptr : reinterpret_cast<sockaddr*>(byte.get()),
            null_output ? nullptr : &length, result, suspended, canceled));
        run_dispatcher();
        EXPECT_TRUE(suspended);
        EXPECT_TRUE(canceled);
        EXPECT_FALSE(result.completed);
        EXPECT_EQ(0xA5, *byte);
        EXPECT_EQ(1u, length);
        expect_fd_closed(fd);
    }
}


namespace {

struct buffer_fd_owner final {
    explicit buffer_fd_owner(const int descriptor) : fd(descriptor) {}
    ~buffer_fd_owner() { if (fd >= 0) ::close(fd); }
    int release() { return std::exchange(fd, -1); }
    int fd;
};

// Prepare connected TCP endpoints synchronously so recv_buf sees a fixed queued payload.
bool make_buffer_tcp_pair(int (&fds)[2]) {
    buffer_fd_owner listener(::socket(AF_INET, SOCK_STREAM, 0));
    if (listener.fd < 0) return false;
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    if (::bind(listener.fd, reinterpret_cast<const sockaddr*>(&address), length) < 0) return false;
    if (::listen(listener.fd, 1) < 0) return false;
    if (::getsockname(listener.fd, reinterpret_cast<sockaddr*>(&address), &length) < 0) return false;
    buffer_fd_owner peer(::socket(AF_INET, SOCK_STREAM, 0));
    if (peer.fd < 0) return false;
    if (::connect(peer.fd, reinterpret_cast<const sockaddr*>(&address), length) < 0) return false;
    fds[0] = ::accept(listener.fd, nullptr, nullptr);
    if (fds[0] < 0) return false;
    fds[1] = peer.release();
    return true;
}

struct buffer_read_result {
    bool has_value = false;
    int error = INT_MIN;
    std::string content;
};

// Scripts the virtual input boundary while exercising the public lazy read_buf API.
struct scripted_buffer_link final : ace::io::link {
    explicit scripted_buffer_link(std::vector<int> results) : results(std::move(results)) {}

    std::vector<int> results;
    std::size_t calls = 0;

protected:
    void output_action(ace::io::buffer&&) override {}

    ace::promise<int> input_action(void* data, std::size_t len) override {
        EXPECT_EQ(64u, len);
        if (calls >= results.size()) {
            ADD_FAILURE() << "read_buf read beyond its terminal result";
            co_return -EIO;
        }
        const int result = results[calls++];
        if (result > 0)
            std::memset(data, 'a' + static_cast<int>(calls - 1), result);
        co_return result;
    }
};

void save_buffer_result(ace::io::input_t input, buffer_read_result& result) {
    result.has_value = input.has_value();
    if (input)
        result.content = input.value().as<std::string>();
    else
        result.error = input.error();
}

ace::task read_buffer_link(ace::io::link& link, buffer_read_result& result) {
    save_buffer_result(co_await link.read_buf(), result);
}

ace::task receive_buffer(ace::net::connection& connection, buffer_read_result& result) {
    save_buffer_result(co_await connection.recv_buf(), result);
}

thread_local int buffer_recv_submissions = 0;

int reject_second_buffer_recv() {
    return ++buffer_recv_submissions == 2 ? -EIO : INT_MIN;
}

struct buffer_submit_override final {
    explicit buffer_submit_override(int (*callback)())
        : previous(ace::services::kernel_controller::set_submit_rejection_for_testing(callback)) {}
    ~buffer_submit_override() {
        ace::services::kernel_controller::set_submit_rejection_for_testing(previous);
    }
    int (*previous)();
};

ace::task receive_buffer_with_error(ace::net::connection& connection, buffer_read_result& result) {
    buffer_recv_submissions = 0;
    // Install on the executing runner, whose submit hook is thread-local.
    buffer_submit_override override(reject_second_buffer_recv);
    save_buffer_result(co_await connection.recv_buf(), result);
}

} // namespace

// Verifies empty EOF, short reads and EOF after one or two full chunks through link::read_buf.
TEST_F(io_entity_fixture, read_buf_scripted_eof_matrix) {
    const std::vector<std::vector<int>> scripts {{0}, {7}, {64, 0}, {64, 64, 0}};
    const std::vector<std::string> expected {"", std::string(7, 'a'),
        std::string(64, 'a'), std::string(64, 'a') + std::string(64, 'b')};
    for (std::size_t i = 0; i < scripts.size(); ++i) {
        SCOPED_TRACE(i);
        scripted_buffer_link link(scripts[i]);
        buffer_read_result result;
        auto task = read_buffer_link(link, result);
        EXPECT_EQ(0u, link.calls); // The lazy link API must not read before scheduling.
        ace::schedule(std::move(task));
        run_dispatcher();
        EXPECT_EQ(scripts[i].size(), link.calls);
        if (i == 0) {
            EXPECT_FALSE(result.has_value);
            EXPECT_EQ(0, result.error);
        } else {
            EXPECT_TRUE(result.has_value);
            // Exact content also excludes the unused tail reserved for the EOF probe.
            EXPECT_EQ(expected[i], result.content);
        }
    }
}

// Verifies a negative link read wins over accumulated data and keeps a positive errno.
TEST_F(io_entity_fixture, read_buf_scripted_error_after_data) {
    for (const auto& script : {std::vector<int>{-EIO}, std::vector<int>{64, -EIO},
                              std::vector<int>{64, 64, -EIO}}) {
        scripted_buffer_link link(script);
        buffer_read_result result;
        ace::schedule(read_buffer_link(link, result));
        run_dispatcher();
        EXPECT_EQ(script.size(), link.calls);
        EXPECT_FALSE(result.has_value);
        EXPECT_EQ(EIO, result.error); // The expected error stores errno, not the negative query result.
    }
}

// Verifies actual file reads preserve exact 64-byte multiples when the next read reaches EOF.
TEST_F(io_entity_fixture, read_buf_file_eof_matrix) {
    ASSERT_TRUE(ace::services::kernel_controller::available());
    for (const std::size_t size : {0u, 7u, 64u, 128u}) {
        SCOPED_TRACE(size);
        char path[] = "/tmp/ace-b24-read-XXXXXX";
        const int fd = ::mkstemp(path);
        ASSERT_NE(-1, fd);
        buffer_fd_owner descriptor(fd);
        ASSERT_EQ(0, ::unlink(path));
        const std::string payload(size, 'f');
        ASSERT_EQ(static_cast<ssize_t>(size), ::write(fd, payload.data(), size));
        ASSERT_EQ(0, ::lseek(fd, 0, SEEK_SET));
        buffer_read_result result;
        {
            ace::fs::file_link link(descriptor.release(), false);
            ace::schedule(read_buffer_link(link, result));
            run_dispatcher();
        }
        run_dispatcher(); // Complete the owning link's asynchronous descriptor close.
        if (size == 0) {
            EXPECT_FALSE(result.has_value);
            EXPECT_EQ(0, result.error);
        } else {
            ASSERT_TRUE(result.has_value);
            EXPECT_EQ(payload, result.content);
        }
    }
}

// Verifies transport recv_buf distinguishes empty EOF and retains short or full-chunk payloads.
TEST_F(io_entity_fixture, recv_buf_eof_matrix) {
    ASSERT_TRUE(ace::services::kernel_controller::available());
    for (const std::size_t size : {0u, 7u, 64u, 128u}) {
        SCOPED_TRACE(size);
        int fds[2] = {-1, -1};
        ASSERT_TRUE(make_buffer_tcp_pair(fds));
        buffer_fd_owner peer(fds[1]);
        ace::net::connection connection(fds[0], false);
        const std::string payload(size, 'n');
        ASSERT_EQ(static_cast<ssize_t>(size), ::write(fds[1], payload.data(), size));
        ASSERT_EQ(0, ::shutdown(fds[1], SHUT_WR));
        buffer_read_result result;
        ace::schedule(receive_buffer(connection, result));
        run_dispatcher();
        if (size == 0) {
            EXPECT_FALSE(result.has_value);
            EXPECT_EQ(0, result.error);
        } else {
            ASSERT_TRUE(result.has_value);
            EXPECT_EQ(payload, result.content);
        }
        { auto close = connection.close(); }
        run_dispatcher();
    }
}

// Verifies a rejected second transport receive discards the first full chunk and returns positive EIO.
TEST_F(io_entity_fixture, recv_buf_error_after_data) {
    ASSERT_TRUE(ace::services::kernel_controller::available());
    int fds[2] = {-1, -1};
    ASSERT_TRUE(make_buffer_tcp_pair(fds));
    buffer_fd_owner peer(fds[1]);
    ace::net::connection connection(fds[0], false);
    const std::string payload(64, 'n');
    ASSERT_EQ(64, ::write(fds[1], payload.data(), payload.size()));
    buffer_read_result result;
    ace::schedule(receive_buffer_with_error(connection, result));
    run_dispatcher();
    EXPECT_EQ(2, buffer_recv_submissions); // A real first receive precedes the deterministic error.
    EXPECT_FALSE(result.has_value);
    EXPECT_EQ(EIO, result.error);
    { auto close = connection.close(); }
    run_dispatcher();
}

namespace {

ace::task read_file_sequentially(ace::fs::file_link& link,
    std::array<std::array<char, 64>, 3>& buffers, std::array<int, 3>& results) {
    for (std::size_t i = 0; i < results.size(); ++i)
        results[i] = co_await link.read(buffers[i].data(), buffers[i].size());
}

ace::task read_file_at_offsets(const int fd,
    std::array<std::array<char, 4>, 3>& buffers, std::array<int, 3>& results) {
    results[0] = co_await ace::io::read_query(fd, buffers[0].data(), buffers[0].size(), 64);
    results[1] = co_await ace::io::read_query(fd, buffers[1].data(), buffers[1].size(), 0);
    results[2] = co_await ace::io::read_query(fd, buffers[2].data(), buffers[2].size());
}

} // namespace

// Verifies sequential file_link reads advance through distinct full chunks and then reach EOF.
TEST_F(io_entity_fixture, file_link_read_advances_position) {
    ASSERT_TRUE(ace::services::kernel_controller::available());
    char path[] = "/tmp/ace-b86-sequential-XXXXXX";
    buffer_fd_owner descriptor(::mkstemp(path));
    ASSERT_NE(-1, descriptor.fd);
    ASSERT_EQ(0, ::unlink(path));
    const std::string payload = std::string(64, 'a') + std::string(64, 'b');
    ASSERT_EQ(128, ::write(descriptor.fd, payload.data(), payload.size()));
    ASSERT_EQ(0, ::lseek(descriptor.fd, 0, SEEK_SET));
    std::array<std::array<char, 64>, 3> buffers {};
    std::array<int, 3> results {INT_MIN, INT_MIN, INT_MIN};
    {
        ace::fs::file_link link(descriptor.release(), false);
        ace::schedule(read_file_sequentially(link, buffers, results));
        run_dispatcher();
        // The bounded three reads expose a repeated offset without risking an endless read_buf loop.
        EXPECT_EQ((std::array<int, 3>{64, 64, 0}), results);
        EXPECT_EQ(std::string(64, 'a'), std::string(buffers[0].data(), buffers[0].size()));
        EXPECT_EQ(std::string(64, 'b'), std::string(buffers[1].data(), buffers[1].size()));
    }
    run_dispatcher();
}

// Verifies low-level explicit and default offsets retain positional reads without moving the descriptor position.
TEST_F(io_entity_fixture, read_query_preserves_explicit_and_default_offsets) {
    ASSERT_TRUE(ace::services::kernel_controller::available());
    char path[] = "/tmp/ace-b86-offset-XXXXXX";
    buffer_fd_owner descriptor(::mkstemp(path));
    ASSERT_NE(-1, descriptor.fd);
    ASSERT_EQ(0, ::unlink(path));
    const std::string payload = std::string(64, 'a') + std::string(64, 'b');
    ASSERT_EQ(128, ::write(descriptor.fd, payload.data(), payload.size()));
    ASSERT_EQ(5, ::lseek(descriptor.fd, 5, SEEK_SET));
    std::array<std::array<char, 4>, 3> buffers {};
    std::array<int, 3> results {INT_MIN, INT_MIN, INT_MIN};
    ace::schedule(read_file_at_offsets(descriptor.fd, buffers, results));
    run_dispatcher();
    EXPECT_EQ((std::array<int, 3>{4, 4, 4}), results);
    EXPECT_EQ("bbbb", std::string(buffers[0].data(), buffers[0].size()));
    EXPECT_EQ("aaaa", std::string(buffers[1].data(), buffers[1].size()));
    EXPECT_EQ("aaaa", std::string(buffers[2].data(), buffers[2].size()));
    // Both explicit offsets and the existing default zero are independent of current position.
    EXPECT_EQ(5, ::lseek(descriptor.fd, 0, SEEK_CUR));
}

namespace {
struct ownership_payload {
    int* live;
    explicit ownership_payload(int& count) : live(&count) { ++*live; }
    ownership_payload(ownership_payload&& other) noexcept : live(other.live) { ++*live; }
    ~ownership_payload() { --*live; }
};
struct movable_test_link final : ace::io::link {
    using ace::io::link::link;
    movable_test_link& operator=(movable_test_link&& other) noexcept {
        ace::io::link::operator=(std::move(other));
        return *this;
    }
    void output_action(ace::io::buffer&&) override {}
    ace::promise<int> input_action(void*, std::size_t) override { co_return 0; }
};
}

// Verifies link assignment transfers its payload and binds cleanup to the destination.
TEST_F(io_entity_fixture, link_move_assignment_transfers_payload_and_guard) {
    const int old_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    const int new_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(old_fd, 0);
    ASSERT_GE(new_fd, 0);
    int live = 0;
    {
        movable_test_link source(new_fd, false, ace::io::any(ownership_payload(live)));
        {
            movable_test_link destination(old_fd, false, ace::io::any(ownership_payload(live)));
            ASSERT_EQ(2, live);
            destination = std::move(source);
            EXPECT_EQ(1, live);
            auto* self = &destination;
            destination = std::move(*self);
            EXPECT_EQ(1, live);
            run_dispatcher();
            expect_fd_closed(old_fd);
            expect_fd_open(new_fd);
        }
        run_dispatcher();
        EXPECT_EQ(0, live);
        expect_fd_closed(new_fd);
        // Force reuse of precisely the transferred FD before source destruction.
        // A stale source guard would close this unrelated replacement descriptor.
        const int replacement = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        ASSERT_GE(replacement, 0);
        ASSERT_EQ(new_fd, ::dup2(replacement, new_fd));
        if (replacement != new_fd) {
            EXPECT_EQ(0, ::close(replacement));
        }
        expect_fd_open(new_fd);
    }
    run_dispatcher();
    EXPECT_EQ(0, live);
    expect_fd_open(new_fd);
    EXPECT_EQ(0, ::close(new_fd));
}

// Verifies network move assignment preserves addresses and sole descriptor ownership.
TEST_F(io_entity_fixture, net_move_assignment_transfers_addresses_and_guard) {
    const int old_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    const int new_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(old_fd, 0);
    ASSERT_GE(new_fd, 0);
    {
        ace::net::connection source(new_fd, false);
        source._self_sin.sin_family = AF_INET;
        source._self_sin.sin_port = htons(1234);
        source._peer_sin.sin_family = AF_INET;
        source._peer_sin.sin_port = htons(5678);
        {
            ace::net::connection destination(old_fd, false);
            destination = std::move(source);
            EXPECT_TRUE(source.is_closed());
            EXPECT_EQ(htons(1234), destination._self_sin.sin_port);
            EXPECT_EQ(htons(5678), destination._peer_sin.sin_port);
            auto* self = &destination;
            destination = std::move(*self);
            EXPECT_EQ(htons(1234), destination._self_sin.sin_port);
            EXPECT_EQ(htons(5678), destination._peer_sin.sin_port);
            run_dispatcher();
            expect_fd_closed(old_fd);
            expect_fd_open(new_fd);
        }
        run_dispatcher();
        expect_fd_closed(new_fd);
        // Keep the moved-from source alive across exact descriptor reuse.
        const int replacement = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        ASSERT_GE(replacement, 0);
        ASSERT_EQ(new_fd, ::dup2(replacement, new_fd));
        if (replacement != new_fd) {
            EXPECT_EQ(0, ::close(replacement));
        }
        expect_fd_open(new_fd);
    }
    run_dispatcher();
    expect_fd_open(new_fd);
    EXPECT_EQ(0, ::close(new_fd));
}
