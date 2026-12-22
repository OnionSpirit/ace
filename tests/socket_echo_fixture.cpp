#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <type_traits>
#include <unistd.h>
#include <utility>

#include "environment.h"

#include <ace/console.h>
#include <ace/futures/timeout.h>
#include <ace/io.h>
#include <ace/net.h>

namespace {

using ace::net::listener_entity;
using ace::net::socket_entity;
using ace::net::stream_mode_entity;
using ace::net::transport_entity;

struct native_fd {
    int fd;
    ~native_fd() { if (fd >= 0) ::close(fd); }
};

template <typename Entity>
void expect_error(const Entity& entity, int error) {
    EXPECT_FALSE(static_cast<bool>(entity));
    EXPECT_TRUE(entity.is_closed());
    if (not entity) {
        EXPECT_EQ(std::string_view(std::strerror(error)), entity.error());
    }
}

void expect_closed_fd(int fd) {
    const int result = ::fcntl(fd, F_GETFD);
    const int error = errno;
    EXPECT_EQ(-1, result);
    if (result == -1)
        EXPECT_EQ(EBADF, error);
    else
        ::close(fd);
}

template <int Family>
ace::task reject_text_addresses(int fd, std::string_view embedded_nul) {
    // A pipe owns a real FD without requiring network or io_uring access. Each
    // overload must reject the text before the FD reaches the kernel.
    socket_entity<Family, SOCK_STREAM> socket{fd};
    const auto initial_local = socket._self_sin;
    const auto initial_peer = socket._peer_sin;
    for (const auto bad : {std::string_view{""}, std::string_view{"bad-address"}, embedded_nul}) {
        SCOPED_TRACE(bad.size());
        expect_error(co_await socket.bind(bad, 0), EINVAL);
        if (socket.is_closed()) {
            ADD_FAILURE() << "Invalid bind text consumed the source";
            co_return;
        }
        EXPECT_EQ(0, std::memcmp(&initial_local, &socket._self_sin, sizeof(initial_local)));
        expect_error(co_await socket.connect(bad, 42), EINVAL);
        if (socket.is_closed()) {
            ADD_FAILURE() << "Invalid connect text consumed the source";
            co_return;
        }
        EXPECT_EQ(0, std::memcmp(&initial_peer, &socket._peer_sin, sizeof(initial_peer)));
    }

    auto [socket_fd, socket_closed] = socket.extract();
    EXPECT_EQ(fd, socket_fd);
    EXPECT_FALSE(socket_closed);
    stream_mode_entity<Family, SOCK_STREAM> stream{socket_fd, socket_closed};
    expect_error(co_await stream.connect(embedded_nul, 42), EINVAL);
    auto [stream_fd, stream_closed] = stream.extract();
    EXPECT_EQ(fd, stream_fd);
    EXPECT_FALSE(stream_closed);
    if (stream_closed) co_return;

    transport_entity<Family> datagram{stream_fd, stream_closed};
    expect_error(co_await datagram.connect(embedded_nul, 42), EINVAL);
    auto [datagram_fd, datagram_closed] = datagram.extract();
    EXPECT_EQ(fd, datagram_fd);
    EXPECT_FALSE(datagram_closed);
    if (datagram_closed) co_return;

    listener_entity<Family> listener{datagram_fd, datagram_closed};
    const auto listener_local = listener._self_sin;
    expect_error(co_await listener.accept("bad-address", 42), EINVAL);
    expect_error(co_await listener.accept(embedded_nul, 42), EINVAL);
    EXPECT_EQ(0, std::memcmp(&listener_local, &listener._self_sin, sizeof(listener_local)));
    auto [listener_fd, listener_closed] = listener.extract();
    // The same live FD survives every rejected operation, including repeated accept.
    const native_fd owner{listener_fd};
    EXPECT_EQ(fd, listener_fd);
    EXPECT_FALSE(listener_closed);
    EXPECT_NE(-1, ::fcntl(listener_fd, F_GETFD));
}

ace::task resume_bind_failure(int fd, int error) {
    socket_entity<AF_INET, SOCK_STREAM> socket{fd};
    auto query = socket.bind("127.0.0.1", 0);
    EXPECT_TRUE(socket.is_closed());
    // Deliver the native bind error at the query's completion boundary.
    query.on_result(-error);
    expect_error(co_await query, error);
    EXPECT_TRUE(socket.is_closed());
}

ace::task resume_listen_failure(int fd, int error) {
    stream_mode_entity<AF_INET, SOCK_STREAM> stream{fd, false};
    auto query = stream.listen();
    EXPECT_TRUE(stream.is_closed());
    query.on_result(-error);
    expect_error(co_await query, error);
    EXPECT_TRUE(stream.is_closed());
}

template <typename Entity>
bool expect_open(const Entity& entity, std::string_view stage) {
    if (not entity) {
        ADD_FAILURE() << stage << ": " << entity.error();
        return false;
    }
    EXPECT_FALSE(entity.is_closed()) << stage;
    return true;
}

template <int Family>
using ip_address = std::conditional_t<Family == AF_INET6, sockaddr_in6, sockaddr_in>;

template <int Family>
ip_address<Family> loopback_address() {
    ip_address<Family> address{};
    if constexpr (Family == AF_INET6) {
        address.sin6_family = AF_INET6;
        address.sin6_addr = in6addr_loopback;
    } else {
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    }
    return address;
}

template <typename Address>
bool read_local_address(int fd, Address& address) {
    socklen_t length = sizeof(address);
    const int result = ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length);
    const int error = errno;
    EXPECT_EQ(0, result) << std::strerror(error);
    EXPECT_EQ(sizeof(address), length);
    return result == 0 and length == sizeof(address);
}

std::uint16_t address_port(const sockaddr_in& address) { return ntohs(address.sin_port); }
std::uint16_t address_port(const sockaddr_in6& address) { return ntohs(address.sin6_port); }

bool same_address(const sockaddr_in& first, const sockaddr_in& second) {
    return first.sin_family == second.sin_family
        and first.sin_addr.s_addr == second.sin_addr.s_addr;
}

bool same_address(const sockaddr_in6& first, const sockaddr_in6& second) {
    return first.sin6_family == second.sin6_family
        and IN6_ARE_ADDR_EQUAL(&first.sin6_addr, &second.sin6_addr);
}

template <int Family>
void run_loopback(ace::task operation, int type) {
    const native_fd test_socket{::socket(Family, type | SOCK_CLOEXEC, 0)};
    int error = errno;
    auto address = loopback_address<Family>();
    const int bound = test_socket.fd < 0 ? -1
        : ::bind(test_socket.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    if (test_socket.fd >= 0)
        error = errno;
    if (bound == -1 and (error == EPERM or error == EACCES or error == EAFNOSUPPORT
                        or error == EPROTONOSUPPORT or error == EADDRNOTAVAIL or error == ENOSYS))
        GTEST_SKIP() << "Loopback unavailable: " << std::strerror(error);
    ASSERT_EQ(0, bound) << std::strerror(error);
    error = -ace::services::kernel_controller::initialization_error();
    if (error == EPERM or error == EACCES or error == ENOSYS or error == EOPNOTSUPP)
        GTEST_SKIP() << "io_uring unavailable: " << std::strerror(error);
    ASSERT_EQ(0, error) << std::strerror(error);

    ace::schedule(std::move(operation));
    ace::run();
    EXPECT_TRUE(ace::empty());
}

template <int Family, typename Socket>
ace::task tcp_loopback_text(std::string_view bind_text, std::string_view connect_text,
                            std::string_view accept_text) {
    auto server = co_await Socket{};
    if (not expect_open(server, "create server")) co_return;
    const auto [server_fd, server_closed] = server.extract();
    server = socket_entity<Family, SOCK_STREAM>{server_fd, server_closed};

    // Retry the same source after validation fails, then move it before the
    // valid query runs to verify the query is already the descriptor owner.
    auto rejected_bind = co_await server.bind("bad-address", 0);
    expect_error(rejected_bind, EINVAL);
    if (rejected_bind) co_return;
    if (not expect_open(server, "server after invalid bind")) co_return;
    auto bind = server.bind(bind_text, 0);
    auto moved_server = std::move(server);
    EXPECT_TRUE(moved_server.is_closed());
    if (not moved_server.is_closed()) co_return;
    auto stream = co_await bind;
    if (not expect_open(stream, "bind server")) co_return;

    ip_address<Family> server_endpoint{};
    if (not read_local_address(server_fd, server_endpoint)) co_return;
    EXPECT_TRUE(same_address(server_endpoint, loopback_address<Family>()));
    EXPECT_NE(0, address_port(server_endpoint));
    auto listen = stream.listen(2);
    auto moved_stream = std::move(stream);
    EXPECT_TRUE(moved_stream.is_closed());
    if (not moved_stream.is_closed()) co_return;
    auto listener = co_await listen;
    if (not expect_open(listener, "listen")) co_return;

    auto client = co_await Socket{};
    if (not expect_open(client, "create client")) co_return;
    const auto [client_fd, client_closed] = client.extract();
    client = socket_entity<Family, SOCK_STREAM>{client_fd, client_closed};
    auto rejected_connect = co_await client.connect("bad-address", address_port(server_endpoint));
    expect_error(rejected_connect, EINVAL);
    if (rejected_connect) co_return;
    if (not expect_open(client, "client after invalid connect")) co_return;
    auto connect = client.connect(connect_text, address_port(server_endpoint));
    auto moved_client = std::move(client);
    EXPECT_TRUE(moved_client.is_closed());
    if (not moved_client.is_closed()) co_return;
    auto connected = co_await connect;
    if (not expect_open(connected, "connect client")) co_return;

    ip_address<Family> client_endpoint{};
    if (not read_local_address(client_fd, client_endpoint)) co_return;
    const int sent = co_await connected.send(std::string_view{"x"}, MSG_NOSIGNAL);
    EXPECT_EQ(1, sent);
    if (sent != 1) co_return;

    auto rejected_accept = co_await listener.accept("bad-address", 0);
    expect_error(rejected_accept, EINVAL);
    // Stop if the invalid query already dequeued our only client.
    if (rejected_accept) co_return;
    if (not expect_open(listener, "listener after invalid accept")) co_return;
    // Port zero can never be the connected client's source port. The address
    // overload validates its text and accepts the queued client regardless.
    auto accepted = co_await listener.accept(accept_text, 0);
    if (not expect_open(accepted, "accept queued client")) co_return;
    EXPECT_EQ(sizeof(client_endpoint), sizeof(accepted._peer_sin));
    EXPECT_EQ(0, std::memcmp(&client_endpoint, &accepted._peer_sin,
                             std::min(sizeof(client_endpoint), sizeof(accepted._peer_sin))));
    char byte = 0;
    EXPECT_EQ(1, co_await accepted.recv(&byte, 1, MSG_DONTWAIT));
    EXPECT_EQ('x', byte);
    EXPECT_EQ(0, co_await accepted.close());
    EXPECT_EQ(0, co_await connected.close());
    EXPECT_EQ(0, co_await listener.close());
    expect_closed_fd(server_fd);
    expect_closed_fd(client_fd);
}

ace::task udp_ipv6_loopback() {
    auto socket = co_await ace::net::socket_udp_v6{};
    if (not expect_open(socket, "create UDP receiver")) co_return;
    const auto [receiver_fd, receiver_closed] = socket.extract();
    socket = socket_entity<AF_INET6, SOCK_DGRAM>{receiver_fd, receiver_closed};

    auto address = loopback_address<AF_INET6>();
    auto receiver = co_await socket.bind(reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    if (not expect_open(receiver, "bind UDP receiver")) co_return;
    if (not read_local_address(receiver_fd, address)) co_return;
    EXPECT_TRUE(same_address(address, loopback_address<AF_INET6>()));
    EXPECT_NE(0, address_port(address));

    auto sender_socket = co_await ace::net::socket_udp_v6{};
    if (not expect_open(sender_socket, "create UDP sender")) co_return;
    auto sender = co_await sender_socket.bind("::1", 0);
    if (not expect_open(sender, "bind UDP sender")) co_return;
    auto sent = co_await sender.sendto(std::string_view{"a"}, 0,
                                      reinterpret_cast<sockaddr*>(&address), sizeof(address));
    EXPECT_EQ(1, sent);
    if (sent != 1) co_return;
    char byte = 0;
    EXPECT_EQ(1, co_await receiver.recv(&byte, 1, MSG_DONTWAIT));
    EXPECT_EQ('a', byte);

    // An already-bound datagram entity has its own text connect overload.
    auto connected = co_await sender.connect("::1", address_port(address));
    if (not expect_open(connected, "connect bound UDP sender")) co_return;
    sent = co_await connected.send(std::string_view{"b"});
    EXPECT_EQ(1, sent);
    if (sent != 1) co_return;
    EXPECT_EQ(1, co_await receiver.recv(&byte, 1, MSG_DONTWAIT));
    EXPECT_EQ('b', byte);
    EXPECT_EQ(0, co_await connected.close());
    EXPECT_EQ(0, co_await receiver.close());
}

ace::task accept_ipv6_external_storage(socklen_t capacity) {
    const int server_fd = ::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
    EXPECT_GE(server_fd, 0);
    if (server_fd < 0) co_return;
    listener_entity<AF_INET6> listener{server_fd, false};
    auto address = loopback_address<AF_INET6>();
    const int bound = ::bind(server_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    EXPECT_EQ(0, bound) << std::strerror(errno);
    if (bound != 0) co_return;
    const int listening = ::listen(server_fd, 1);
    EXPECT_EQ(0, listening) << std::strerror(errno);
    if (listening != 0) co_return;
    if (not read_local_address(server_fd, address)) co_return;

    const native_fd client{::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    EXPECT_GE(client.fd, 0);
    if (client.fd < 0) co_return;
    const int connected = ::connect(client.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    EXPECT_EQ(0, connected) << std::strerror(errno);
    if (connected != 0) co_return;
    sockaddr_in6 client_endpoint{};
    if (not read_local_address(client.fd, client_endpoint)) co_return;

    // Allocate exactly the caller's capacity so an overread at completion is
    // visible to ASan when the kernel expands the reported length.
    auto storage = std::make_unique<unsigned char[]>(capacity);
    std::memset(storage.get(), 0xA5, capacity);
    socklen_t length = capacity;
    auto accepted = co_await listener.accept(reinterpret_cast<sockaddr*>(storage.get()), &length, SOCK_CLOEXEC);
    if (not expect_open(accepted, "accept IPv6 into caller storage")) co_return;
    EXPECT_EQ(sizeof(sockaddr_in6), length);
    EXPECT_EQ(0, std::memcmp(storage.get(), &client_endpoint, capacity));
    sockaddr_in6 expected_metadata{};
    std::memcpy(&expected_metadata, &client_endpoint, capacity);
    EXPECT_EQ(sizeof(expected_metadata), sizeof(accepted._peer_sin));
    EXPECT_EQ(0, std::memcmp(&expected_metadata, &accepted._peer_sin,
                             std::min(sizeof(expected_metadata), sizeof(accepted._peer_sin))));
    EXPECT_EQ(0, co_await accepted.close());
    EXPECT_EQ(0, co_await listener.close());
}

ace::task tcp_bind_occupied_port(int& competing_fd) {
    const native_fd owner{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    EXPECT_GE(owner.fd, 0);
    if (owner.fd < 0) co_return;
    auto address = loopback_address<AF_INET>();
    const int bound = ::bind(owner.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    EXPECT_EQ(0, bound) << std::strerror(errno);
    if (bound != 0) co_return;
    if (not read_local_address(owner.fd, address)) co_return;

    auto socket = co_await ace::net::socket_tcp{};
    if (not expect_open(socket, "create competing socket")) co_return;
    const auto [fd, closed] = socket.extract();
    competing_fd = fd;
    socket = socket_entity<AF_INET, SOCK_STREAM>{fd, closed};
    // Only the kernel knows this ephemeral port is occupied.
    expect_error(co_await socket.bind(INADDR_LOOPBACK, address_port(address)), EADDRINUSE);
    EXPECT_TRUE(socket.is_closed());
    if (not socket.is_closed())
        (void)co_await socket.close();
}

ace::task tcp_listen_pipe(int fd) {
    stream_mode_entity<AF_INET, SOCK_STREAM> stream{fd, false};
    expect_error(co_await stream.listen(), ENOTSOCK);
    EXPECT_TRUE(stream.is_closed());
}

[[maybe_unused]] ace::task compile_raw_ipv6_socket_path() {
    auto socket = co_await ace::net::socket_raw_v6{};
    if (socket) {
        auto interface = co_await socket.bind("::1", 0);
        if (interface)
            (void)co_await interface.close();
    }
}

struct socket_echo_fixture : base_fixture {
    void TearDown() override {
        ace::reset_signal();
    }

    static ace::task exchange(bool buffered, bool& completed) {
        auto socket = co_await ace::net::socket_tcp();
        if (not expect_open(socket, "create listener")) co_return;
        auto bound = co_await socket.bind("127.0.0.1", 0);
        if (not expect_open(bound, "bind ephemeral listener")) co_return;
        auto listener = co_await bound.listen();
        if (not expect_open(listener, "listen")) co_return;
        // Observe the assigned port through the public extraction/constructor path.
        const auto [listener_fd, closed] = listener.extract();
        listener = ace::net::listener(listener_fd, closed);
        sockaddr_in address{};
        if (not read_local_address(listener_fd, address)) co_return;
        native_fd client{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
        EXPECT_GE(client.fd, 0);
        if (client.fd < 0) co_return;
        const int connected = ::connect(client.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address));
        EXPECT_EQ(0, connected);
        if (connected != 0) co_return;
        auto server = co_await listener.accept();
        if (not expect_open(server, "accept")) co_return;
        ace::net::connection peer(client.fd, false);
        client.fd = -1;
        for (int message = 1; message <= 5; ++message) {
            // Fixed-size frames preserve message boundaries across partial TCP reads.
            std::array<char, 32> expected{};
            const std::string text = "Echo message " + std::to_string(message);
            std::copy(text.begin(), text.end(), expected.begin());
            for (int direction = 0; direction < 2; ++direction) {
                auto& sender = direction == 0 ? peer : server;
                auto& receiver = direction == 0 ? server : peer;
                std::size_t sent = 0;
                while (sent < expected.size()) {
                    int count;
                    if (buffered) {
                        ace::io::buffer buffer;
                        buffer.append(std::string_view(expected.data() + sent, expected.size() - sent));
                        count = co_await sender.send(buffer);
                    } else {
                        count = co_await sender.send(std::string_view(expected.data() + sent, expected.size() - sent));
                    }
                    EXPECT_GT(count, 0);
                    if (count <= 0) co_return;
                    sent += static_cast<std::size_t>(count);
                }
                std::array<char, 32> actual{};
                std::size_t received = 0;
                while (received < actual.size()) {
                    // Small reads deliberately exercise framing across several completions.
                    const int count = co_await receiver.recv(actual.data() + received,
                        std::min(std::size_t{7}, actual.size() - received));
                    EXPECT_GT(count, 0);
                    if (count <= 0) co_return;
                    received += static_cast<std::size_t>(count);
                }
                EXPECT_EQ(expected, actual);
            }
        }
        completed = true;
    }
};

struct loopback_pair {
    ace::net::connection client;
    ace::net::connection server;
};

ace::async<bool> connect_clients(std::span<loopback_pair> connections) {
    auto socket = co_await ace::net::socket_tcp{};
    if (not expect_open(socket, "create server")) co_return false;
    auto bound = co_await socket.bind("127.0.0.1", 0);
    if (not expect_open(bound, "bind server")) co_return false;
    auto listener = co_await bound.listen(static_cast<int>(connections.size()));
    if (not expect_open(listener, "listen")) co_return false;
    const auto [fd, closed] = listener.extract();
    listener = ace::net::listener{fd, closed};
    sockaddr_in endpoint{};
    if (not read_local_address(fd, endpoint)) co_return false;

    // Queue every connection before accepting any of them on the one listener.
    for (auto& pair : connections) {
        auto client = co_await ace::net::socket_tcp{};
        if (not expect_open(client, "create client")) co_return false;
        pair.client = co_await client.connect("127.0.0.1", address_port(endpoint));
        if (not expect_open(pair.client, "connect")) co_return false;
    }
    for (auto& pair : connections) {
        pair.server = co_await listener.accept();
        if (not expect_open(pair.server, "accept")) co_return false;
    }
    EXPECT_EQ(0, co_await listener.close());
    co_return true;
}

ace::task multi_client_echo(bool& completed) {
    std::array<loopback_pair, 2> connections;
    if (not co_await connect_clients(connections)) co_return;
    constexpr std::array<std::string_view, 2> messages{"a", "b"};
    for (std::size_t i = 0; i < connections.size(); ++i) {
        const auto sent = co_await connections[i].client.send(messages[i], MSG_NOSIGNAL);
        EXPECT_EQ(1, sent);
        if (sent != 1) co_return;
    }
    // Reverse the service order while both clients have data in flight.
    for (std::size_t i = connections.size(); i-- > 0;) {
        auto& server = connections[i].server;
        char byte = 0;
        const auto received = co_await server.recv(&byte, 1);
        EXPECT_EQ(1, received);
        if (received != 1) co_return;
        EXPECT_EQ(messages[i].front(), byte);
        const auto sent = co_await server.send(std::string_view{&byte, 1}, MSG_NOSIGNAL);
        EXPECT_EQ(1, sent);
        if (sent != 1) co_return;
    }
    for (std::size_t i = 0; i < connections.size(); ++i) {
        char echo = 0;
        EXPECT_EQ(1, co_await connections[i].client.recv(&echo, 1));
        EXPECT_EQ(messages[i].front(), echo);
    }
    completed = true;
}

// Verifies two simultaneously connected TCP clients get their own echoes.
TEST_F(socket_echo_fixture, socket_echo_multi_client) {
    bool completed = false;
    run_loopback<AF_INET>(multi_client_echo(completed), SOCK_STREAM);
    if (IsSkipped() or HasFatalFailure()) return;
    EXPECT_TRUE(completed);
}

ace::task echo_after_timeout(bool& completed) {
    std::array<loopback_pair, 1> connections;
    if (not co_await connect_clients(connections)) co_return;
    auto& [client, server] = connections.front();
    char first = '#';
    auto idle = server.recv(&first, 1);
    auto timed_out = co_await (idle or ace::timeout(std::chrono::milliseconds(5)));
    EXPECT_FALSE(timed_out.has_value());
    // The losing observer borrows idle and first until both CQEs have drained.
    while (ace::services::kernel_controller::ping())
        co_await ace::suspend();
    EXPECT_EQ('#', first);
    const auto sent = co_await client.send(std::string_view{"x"}, MSG_NOSIGNAL);
    EXPECT_EQ(1, sent);
    if (sent != 1) co_return;

    char byte = 0;
    auto next = server.recv(&byte, 1);
    auto received = co_await (next or ace::timeout(std::chrono::seconds(10)));
    while (ace::services::kernel_controller::ping())
        co_await ace::suspend();
    EXPECT_FALSE(ace::services::clock::ping());
    EXPECT_EQ(1, received);
    if (received != 1) co_return;
    // The canceled receive must not consume any part of the next message.
    EXPECT_EQ('#', first);
    EXPECT_EQ('x', byte);
    const auto echoed = co_await server.send(std::string_view{&byte, 1}, MSG_NOSIGNAL);
    EXPECT_EQ(1, echoed);
    if (echoed != 1) co_return;
    char reply = 0;
    EXPECT_EQ(1, co_await client.recv(&reply, 1));
    EXPECT_EQ('x', reply);
    completed = true;
}

// Verifies both timeout and recv can win a race and cancel the other observer.
TEST_F(socket_echo_fixture, socket_echo_with_cancel) {
    bool completed = false;
    run_loopback<AF_INET>(echo_after_timeout(completed), SOCK_STREAM);
    if (IsSkipped() or HasFatalFailure()) return;
    EXPECT_TRUE(completed);
}

// Verifies five fixed-size TCP frames arrive intact in both directions.
TEST_F(socket_echo_fixture, do_io_socket_echo) {
    bool completed = false;
    run_loopback<AF_INET>(exchange(false, completed), SOCK_STREAM);
    if (IsSkipped() or HasFatalFailure()) return;
    EXPECT_TRUE(completed);
    EXPECT_TRUE(ace::empty());
}

// Verifies buffer sends preserve five framed TCP messages in both directions.
TEST_F(socket_echo_fixture, do_io_socket_echo_zc) {
    bool completed = false;
    run_loopback<AF_INET>(exchange(true, completed), SOCK_STREAM);
    if (IsSkipped() or HasFatalFailure()) return;
    EXPECT_TRUE(completed);
    EXPECT_TRUE(ace::empty());
}

// Verifies invalid or NUL-containing IPv4 text returns EINVAL before consuming any source.
TEST_F(socket_echo_fixture, ipv4_invalid_text_preserves_source) {
    int pipe_fds[2];
    ASSERT_EQ(0, ::pipe(pipe_fds));
    const native_fd peer{pipe_fds[1]};
    constexpr char embedded_nul[] = "127.0.0.1\0ignored";
    ace::schedule(reject_text_addresses<AF_INET>(pipe_fds[0], {embedded_nul, sizeof(embedded_nul) - 1}));
    ace::run();
    EXPECT_TRUE(ace::empty());
    expect_closed_fd(pipe_fds[0]);
}

// Verifies invalid or NUL-containing IPv6 text returns EINVAL before consuming any source.
TEST_F(socket_echo_fixture, ipv6_invalid_text_preserves_source) {
    int pipe_fds[2];
    ASSERT_EQ(0, ::pipe(pipe_fds));
    const native_fd peer{pipe_fds[1]};
    constexpr char embedded_nul[] = "::1\0ignored";
    ace::schedule(reject_text_addresses<AF_INET6>(pipe_fds[0], {embedded_nul, sizeof(embedded_nul) - 1}));
    ace::run();
    EXPECT_TRUE(ace::empty());
    expect_closed_fd(pipe_fds[0]);
}

// Verifies a failed bind completion returns the kernel errno and releases the consumed FD.
TEST_F(socket_echo_fixture, tcp_bind_failure_consumes_descriptor) {
    int pipe_fds[2];
    ASSERT_EQ(0, ::pipe(pipe_fds));
    const native_fd peer{pipe_fds[1]};
    // ENOTSOCK is the kernel result for an actual bind on a pipe. Inject the
    // completion so the same path runs where bind and io_uring are restricted.
    ace::schedule(resume_bind_failure(pipe_fds[0], ENOTSOCK));
    ace::run();
    EXPECT_TRUE(ace::empty());
    expect_closed_fd(pipe_fds[0]);
}

// Verifies a failed listen completion returns the kernel errno and releases the consumed FD.
TEST_F(socket_echo_fixture, tcp_listen_failure_consumes_descriptor) {
    int pipe_fds[2];
    ASSERT_EQ(0, ::pipe(pipe_fds));
    const native_fd peer{pipe_fds[1]};
    ace::schedule(resume_listen_failure(pipe_fds[0], ENOTSOCK));
    ace::run();
    EXPECT_TRUE(ace::empty());
    expect_closed_fd(pipe_fds[0]);
}

// Verifies bounded IPv4 text for bind, connect and accept with actual data transfer.
TEST_F(socket_echo_fixture, ipv4_tcp_loopback_bounded_addresses) {
    constexpr std::string_view substring{"127.0.0.1!"};
    constexpr std::array text{'1', '2', '7', '.', '0', '.', '0', '.', '1'};
    const std::string_view bounded{ text.data(), text.size() };
    run_loopback<AF_INET>(tcp_loopback_text<AF_INET, ace::net::socket_tcp>(
        substring.substr(0, 9), bounded, substring.substr(0, 9)), SOCK_STREAM);
}

// Verifies bounded IPv6 text for bind, connect and accept with actual data transfer.
TEST_F(socket_echo_fixture, ipv6_tcp_loopback_bounded_addresses) {
    constexpr std::string_view substring{"::1!"};
    constexpr std::array text{':', ':', '1'};
    const std::string_view bounded{ text.data(), text.size() };
    run_loopback<AF_INET6>(tcp_loopback_text<AF_INET6, ace::net::socket_tcp_v6>(
        bounded, substring.substr(0, 3), bounded), SOCK_STREAM);
}

// Verifies an IPv6 UDP interface supports explicit destinations and connection to a peer.
TEST_F(socket_echo_fixture, ipv6_udp_loopback) {
    run_loopback<AF_INET6>(udp_ipv6_loopback(), SOCK_DGRAM);
}

// Verifies IPv6 accept reports the full peer length and retains only the returned prefix.
TEST_F(socket_echo_fixture, ipv6_accept_external_address_length) {
    run_loopback<AF_INET6>(accept_ipv6_external_storage(sizeof(sockaddr_in6)), SOCK_STREAM);
    if (IsSkipped() or HasFatalFailure()) return;
    run_loopback<AF_INET6>(accept_ipv6_external_storage(13), SOCK_STREAM);
}

// Verifies a real TCP bind collision exposes EADDRINUSE and consumes the socket.
TEST_F(socket_echo_fixture, tcp_bind_loopback_collision) {
    int fd = -1;
    run_loopback<AF_INET>(tcp_bind_occupied_port(fd), SOCK_STREAM);
    if (IsSkipped() or HasFatalFailure()) return;
    ASSERT_GE(fd, 0);
    expect_closed_fd(fd);
}

// Verifies the kernel listen completion exposes ENOTSOCK and consumes the descriptor.
TEST_F(socket_echo_fixture, tcp_listen_on_pipe) {
    const int error = -ace::services::kernel_controller::initialization_error();
    if (error == EPERM or error == EACCES or error == ENOSYS or error == EOPNOTSUPP)
        GTEST_SKIP() << "io_uring unavailable: " << std::strerror(error);
    ASSERT_EQ(0, error) << std::strerror(error);
    int pipe_fds[2];
    ASSERT_EQ(0, ::pipe(pipe_fds));
    const native_fd peer{pipe_fds[1]};
    ace::schedule(tcp_listen_pipe(pipe_fds[0]));
    ace::run();
    EXPECT_TRUE(ace::empty());
    expect_closed_fd(pipe_fds[0]);
}

} // namespace
