#include "allocation_failure.h"
#include "environment.h"
#include <ace/fs.h>
#include <ace/futures/spawn.h>
#include <ace/futures/timeout.h>
#include <ace/net.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <fcntl.h>
#include <poll.h>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace {
using controller = ace::services::kernel_controller;
thread_local int rejection_error = 0;
int reject_submission() { return rejection_error; }

struct reject_scope {
    explicit reject_scope(int error) : previous(controller::set_submit_rejection_for_testing(reject_submission)) {
        rejection_error = error;
    }
    ~reject_scope() { controller::set_submit_rejection_for_testing(previous); }
    int (*previous)();
};

struct fd_pair {
    int fds[2] {-1, -1};
    ~fd_pair() { for (int fd : fds) if (fd >= 0) ::close(fd); }
};

bool make_tcp_pair(fd_pair& pair) {
    fd_pair listener;
    listener.fds[0] = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listener.fds[0] < 0) return false;
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    if (::bind(listener.fds[0], reinterpret_cast<const sockaddr*>(&address), length) < 0) return false;
    if (::listen(listener.fds[0], 1) < 0) return false;
    if (::getsockname(listener.fds[0], reinterpret_cast<sockaddr*>(&address), &length) < 0) return false;
    pair.fds[1] = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (pair.fds[1] < 0) return false;
    if (::connect(pair.fds[1], reinterpret_cast<const sockaddr*>(&address), length) < 0) return false;
    pair.fds[0] = ::accept4(listener.fds[0], nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    return pair.fds[0] >= 0;
}

thread_local int failure_calls = 0;
thread_local int last_error = INT_MIN;
void record_failure(int error, const std::span<const char>&) { ++failure_calls; last_error = error; }

struct handler_scope {
    handler_scope() : previous(ace::io::outcast::fail_cb_handler) {
        failure_calls = 0;
        last_error = INT_MIN;
        ace::io::outcast::fail_cb_handler = record_failure;
    }
    ~handler_scope() { ace::io::outcast::fail_cb_handler = previous; }
    decltype(ace::io::outcast::fail_cb_handler) previous;
};

ace::task reject_writes(ace::io::link& link, int error) {
    const reject_scope reject(error);
    const auto bytes_before = ace::core::arena::get_instance().stats().in_use_bytes;
    link.write(std::string_view {"discarded payload"});
    // Warm the pool once: subsequent rejection must reuse its command node.
    const auto nodes_after_warmup = ace::core::nukes_node_arena::outstanding_bytes();
    for (int index = 0; index < 8; ++index)
        link.write(std::string_view {"discarded payload"});
    EXPECT_EQ(nodes_after_warmup, ace::core::nukes_node_arena::outstanding_bytes());
    EXPECT_EQ(bytes_before, ace::core::arena::get_instance().stats().in_use_bytes);
    co_return;
}

ace::task write_payload(ace::io::link& link) {
    ace::io::buffer buffer;
    EXPECT_TRUE(buffer.append("after "));
    EXPECT_TRUE(buffer.append("rejection"));
    link.write(std::move(buffer));
    co_return;
}

struct observer final : ace::services::kernel_observer {
    int calls = 0;
    void on_result(int) override { ++calls; }
};

ace::task setup_socket_with_allocation_failure(observer& watched, bool& accepted) {
    const service_failure_scope<controller> failure;
    ace::net::socket_tcp query;
    accepted = query.setup_query(&watched);
    co_return;
}

ace::task await_socket(bool& completed, bool& valid, std::string& error) {
    auto socket = co_await ace::net::socket_tcp {};
    valid = static_cast<bool>(socket);
    if (valid)
        EXPECT_EQ(0, co_await socket.close());
    else
        error = socket.error();
    completed = true;
}

int reject_initialization(unsigned, io_uring*, io_uring_params*) { return -EPERM; }
struct init_scope {
    init_scope() { controller::set_queue_init_for_testing(reject_initialization); }
    ~init_scope() { controller::set_queue_init_for_testing(nullptr); }
};
}

struct io_submission_fixture : base_fixture {
    void check_rejection(ace::io::link& link, int peer, int error) {
        const handler_scope handler;
        ace::schedule(reject_writes(link, error));
        ace::run();
        EXPECT_TRUE(ace::empty());
        EXPECT_EQ(9, failure_calls);
        EXPECT_EQ(error == 0 ? -EIO : error, last_error);
        char byte;
        EXPECT_EQ(-1, ::read(peer, &byte, 1));
        EXPECT_EQ(EAGAIN, errno); // No blocking fallback may emit bytes after rejection.
        ace::schedule(write_payload(link));
        ace::run();
        std::array<char, 15> received {};
        std::size_t offset = 0;
        while (offset < received.size()) {
            pollfd ready {peer, POLLIN, 0};
            ASSERT_EQ(1, ::poll(&ready, 1, 1000));
            const auto size = ::read(peer, received.data() + offset, received.size() - offset);
            ASSERT_GT(size, 0);
            offset += static_cast<std::size_t>(size);
        }
        EXPECT_EQ("after rejection", std::string(received.data(), offset));
        EXPECT_EQ(-1, ::read(peer, &byte, 1));
        EXPECT_EQ(EAGAIN, errno);
        EXPECT_EQ(9, failure_calls);
        EXPECT_TRUE(ace::empty());
    }
};

// Verifies rejected file writes report errors, release payloads and reuse commands.
TEST_F(io_submission_fixture, file_rejection_releases_command_and_payload) {
    ASSERT_TRUE(controller::available());
    fd_pair pipe;
    ASSERT_EQ(0, ::pipe2(pipe.fds, O_NONBLOCK | O_CLOEXEC));
    ace::fs::file_link link {pipe.fds[1], true};
    check_rejection(link, pipe.fds[0], 0);
    check_rejection(link, pipe.fds[0], -ENOMEM);
}

// Verifies rejected socket writes never fall back and the next async send still works.
TEST_F(io_submission_fixture, socket_rejection_releases_command_and_payload) {
    ASSERT_TRUE(controller::available());
    fd_pair pair;
    ASSERT_TRUE(make_tcp_pair(pair));
    ace::net::connection_link link {pair.fds[1], true};
    check_rejection(link, pair.fds[0], 0);
    check_rejection(link, pair.fds[0], -ENOMEM);
}

// Verifies socket setup returns the controller's rejected-submission result.
TEST_F(io_submission_fixture, socket_setup_reports_allocation_failure) {
    ASSERT_TRUE(controller::available());
    observer watched;
    bool accepted = true;
    ace::schedule(setup_socket_with_allocation_failure(watched, accepted));
    ace::run();
    EXPECT_FALSE(accepted);
    EXPECT_EQ(-ENOMEM, watched._submission_error);
    EXPECT_EQ(0, watched.calls);
    EXPECT_TRUE(ace::empty());
}

// Verifies rejected awaited socket creation finishes with the existing errno contract.
TEST_F(io_submission_fixture, socket_await_reports_allocation_failure) {
    ASSERT_TRUE(controller::available());
    bool completed = false, valid = true;
    std::string error;
    {
        const service_failure_scope<controller> failure;
        ace::schedule(await_socket(completed, valid, error));
        ace::run();
    }
    EXPECT_TRUE(completed);
    EXPECT_FALSE(valid);
    EXPECT_EQ(std::string(strerror(ENOMEM)), error);
    EXPECT_TRUE(ace::empty());
}

// Verifies initialization failure does not suspend a socket query or hide its errno.
TEST_F(io_submission_fixture, socket_await_reports_initialization_failure) {
    const init_scope failure;
    bool completed = false, valid = true;
    std::string error;
    ace::schedule(await_socket(completed, valid, error));
    ace::run();
    EXPECT_TRUE(completed);
    EXPECT_FALSE(valid);
    EXPECT_EQ(std::string(strerror(EPERM)), error);
    EXPECT_TRUE(ace::empty());
}

// Verifies successful socket creation still produces an owning entity that closes once.
TEST_F(io_submission_fixture, socket_await_success) {
    ASSERT_TRUE(controller::available());
    bool completed = false, valid = false;
    std::string error;
    ace::schedule(await_socket(completed, valid, error));
    ace::run();
    EXPECT_TRUE(completed);
    EXPECT_TRUE(valid);
    EXPECT_TRUE(error.empty());
    EXPECT_TRUE(ace::empty());
}

namespace {
struct close_lifetime {
    bool& destroyed;
    ~close_lifetime() { destroyed = true; }
};
ace::promise<void> pending_owned_close(ace::fs::file& file, bool& destroyed, bool& resumed) {
    close_lifetime lifetime{destroyed};
    (void)co_await file.close();
    resumed = true;
}
ace::promise<void> pending_direct_close(int fd, bool& destroyed, bool& resumed) {
    close_lifetime lifetime{destroyed};
    (void)co_await ace::io::close_query(fd);
    resumed = true;
}
ace::task cancel_close_with_full_ring(int fd, bool owning,
    std::array<observer, controller::max_entries>& observers, bool& destroyed, bool& resumed) {
    for (auto& watched : observers) EXPECT_TRUE(controller::nop(&watched));
    if (owning) {
        ace::fs::file file("unused");
        static_cast<ace::io::entity<ace::fs::file>&>(file) = ace::io::entity<ace::fs::file>(fd, false);
        { auto pending = pending_owned_close(file, destroyed, resumed); }
        EXPECT_TRUE(file.is_closed());
    } else {
        { auto pending = pending_direct_close(fd, destroyed, resumed); }
    }
    // Neither completion nor deferred cancellation may resume a canceled waiter.
    EXPECT_FALSE(resumed);
    co_return;
}
}

// Verifies canceling a deferred owning close still closes its sole FD and releases the frame.
TEST_F(io_submission_fixture, canceled_deferred_owned_close_retains_cleanup) {
    ASSERT_TRUE(controller::available());
    const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    std::array<observer, controller::max_entries> observers;
    bool destroyed = false;
    bool resumed = false;
    ace::schedule(cancel_close_with_full_ring(fd, true, observers, destroyed, resumed));
    ace::run();
    EXPECT_TRUE(destroyed);
    EXPECT_FALSE(resumed);
    EXPECT_EQ(-1, ::fcntl(fd, F_GETFD));
    EXPECT_EQ(EBADF, errno);
    EXPECT_TRUE(ace::empty());
}

// Verifies canceling a deferred non-owning close leaves the borrowed FD open.
TEST_F(io_submission_fixture, canceled_deferred_direct_close_preserves_borrowed_fd) {
    ASSERT_TRUE(controller::available());
    const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    std::array<observer, controller::max_entries> observers;
    bool destroyed = false;
    bool resumed = false;
    ace::schedule(cancel_close_with_full_ring(fd, false, observers, destroyed, resumed));
    ace::run();
    EXPECT_TRUE(destroyed);
    EXPECT_FALSE(resumed);
    EXPECT_GE(::fcntl(fd, F_GETFD), 0);
    EXPECT_EQ(0, ::close(fd));
    EXPECT_TRUE(ace::empty());
}

#include "kernel_ring_fixture.h"
namespace {
struct router_allocation_limit {
    std::size_t saved_limit = ace::cfg::g_config._max_allocation_size;
    bool saved_breach = ace::cfg::g_config._breach_memory_limit;

    void reject() const {
        ace::cfg::g_config._max_allocation_size = 1;
        ace::cfg::g_config._breach_memory_limit = false;
    }
    void restore() const {
        ace::cfg::g_config._max_allocation_size = saved_limit;
        ace::cfg::g_config._breach_memory_limit = saved_breach;
    }
    ~router_allocation_limit() { restore(); }
};

ace::promise<void> read_with_router_allocation_failure(ace::io::read_query& query,
    const router_allocation_limit& limit, int& result, bool& threw, bool& completed) {
    // The eager coroutine frame already exists before the router allocation is rejected.
    limit.reject();
    try {
        result = co_await query;
    } catch (const std::bad_alloc&) {
        threw = true;
    }
    completed = true;
}

ace::task controlled_router_allocation_failure(bool silent) {
    // Keep service startup outside the fault window: the refused allocation
    // must belong to the query router, rather than the kernel polling frame.
    controller::touch(nullptr);
    char byte = 0;
    ace::io::read_query query(42, &byte, 1);
    query._is_silent = silent;
    int result = 0;
    bool threw = false, completed = false;
    const auto bytes_before = ace::core::arena::get_instance().stats().in_use_bytes;
    {
        const router_allocation_limit limit;
        auto pending = read_with_router_allocation_failure(query, limit, result, threw, completed);
        // Restore before awaiting the eager result, which may need its own router.
        limit.restore();
        EXPECT_TRUE(completed);
        EXPECT_FALSE(threw);
        if (silent) {
            EXPECT_EQ(INT_MIN, result);
            EXPECT_EQ(1u, kernel_ring_fixture::active->sq.sqe_tail);
        } else {
            EXPECT_EQ(-ENOMEM, result);
            EXPECT_EQ(0u, kernel_ring_fixture::active->sq.sqe_tail);
        }
        // Drain an unexpected submission as well, so a failing regression never
        // leaves a kernel observer pointing into a destroyed coroutine frame.
        if (kernel_ring_fixture::active->sq.sqe_tail != 0) {
            const auto operation = kernel_ring_fixture::submitted(0);
            EXPECT_EQ(IORING_OP_READ, operation.opcode);
            kernel_ring_fixture::consume();
            kernel_ring_fixture::complete(operation, 1);
            EXPECT_FALSE(controller::inspect().ping());
        }
        co_await pending;
    }
    EXPECT_EQ(bytes_before, ace::core::arena::get_instance().stats().in_use_bytes);
    if (silent) {
        EXPECT_EQ(1, query.await_resume());
    }
}

ace::task controlled_router_submission_rejection() {
    char byte = 0;
    const reject_scope reject(-EAGAIN);
    const auto bytes_before = ace::core::arena::get_instance().stats().in_use_bytes;
    for (int attempt = 0; attempt < 8; ++attempt)
        EXPECT_EQ(-EAGAIN, co_await ace::io::read_query(42, &byte, 1));
    // Every prepared router must be destroyed when setup rejects publication.
    EXPECT_EQ(bytes_before, ace::core::arena::get_instance().stats().in_use_bytes);
    EXPECT_EQ(0u, kernel_ring_fixture::active->sq.sqe_tail);
}

ace::task complete_guard_close_with_reused_fd(int fd, int& replacement) {
    while (kernel_ring_fixture::active->sq.sqe_tail == 0)
        co_await ace::suspend();
    const auto operation = kernel_ring_fixture::submitted(0);
    EXPECT_EQ(IORING_OP_CLOSE, operation.opcode);
    EXPECT_EQ(fd, operation.fd);
    kernel_ring_fixture::consume();
    // Linux releases the descriptor even when close reports an error. Reuse
    // that exact number before CQE delivery to expose an unsafe close retry.
    EXPECT_EQ(0, ::close(fd));
    replacement = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    EXPECT_EQ(fd, replacement);
    kernel_ring_fixture::complete(operation, -EINTR);
    EXPECT_FALSE(controller::inspect().ping());
}

ace::task wait_for_recv(ace::net::recv_query& receive, bool composed, bool& destroyed, bool& resumed) {
    close_lifetime lifetime{destroyed};
    if (composed)
        (void)co_await (ace::timeout(std::chrono::seconds(30)) or receive);
    else
        (void)co_await receive;
    resumed = true;
}

ace::task cancel_pending_recv(bool composed, bool& destroyed, bool& resumed) {
    ace::net::connection socket{42, true};
    char byte = 0;
    // Both the borrowed byte and the query must outlive the canceled observers.
    auto receive = socket.recv(&byte, 1);
    auto handle = co_await ace::spawn(wait_for_recv(receive, composed, destroyed, resumed));
    while (not handle.done()) {
        if (kernel_ring_fixture::active->sq.sqe_tail != 0) {
            if (not composed or ace::services::clock::ping()) break;
        }
        co_await ace::suspend();
    }
    if (handle.done()) {
        ADD_FAILURE() << "receive completed before cancellation";
        co_return;
    }
    const auto operation = kernel_ring_fixture::submitted(0);
    EXPECT_EQ(IORING_OP_RECV, operation.opcode);
    EXPECT_EQ(42, operation.fd);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(&byte), operation.addr);
    kernel_ring_fixture::consume();
    handle.cancel();
    // The timer must be detached immediately, without advancing to its deadline.
    if (composed) { EXPECT_FALSE(ace::services::clock::ping()); }
    EXPECT_EQ(2u, kernel_ring_fixture::active->sq.sqe_tail);
    if (kernel_ring_fixture::active->sq.sqe_tail == 2) {
        const auto cancellation = kernel_ring_fixture::submitted(1);
        EXPECT_EQ(IORING_OP_ASYNC_CANCEL, cancellation.opcode);
        EXPECT_EQ(operation.user_data, cancellation.addr);
        kernel_ring_fixture::consume();
        kernel_ring_fixture::complete(cancellation, 0);
        // An acknowledgement alone cannot retire the original receive.
        EXPECT_TRUE(controller::ping());
        EXPECT_FALSE(resumed);
    }
    kernel_ring_fixture::complete(operation, -ECANCELED);
    EXPECT_FALSE(controller::ping());
    EXPECT_FALSE(co_await handle.join());
}

void check_recv_cancellation(bool composed) {
    kernel_ring_fixture ring;
    ASSERT_TRUE(controller::available());
    bool destroyed = false, resumed = false;
    ace::schedule(cancel_pending_recv(composed, destroyed, resumed));
    ace::run();
    EXPECT_TRUE(ace::empty());
    EXPECT_TRUE(destroyed);
    EXPECT_FALSE(resumed);
}

ace::promise<void> controlled_read(int fd, bool& destroyed, bool& resumed) {
    close_lifetime lifetime{destroyed};
    char byte = 0;
    (void)co_await ace::io::read_query(fd, &byte, 1);
    resumed = true;
}
ace::task controlled_read_cancellation(int fd, bool cancel_first, bool reject) {
    bool destroyed = false, resumed = false;
    auto pending = std::make_optional(controlled_read(fd, destroyed, resumed));
    const auto operation = kernel_ring_fixture::submitted(0);
    kernel_ring_fixture::consume();
    if (reject) {
        const reject_scope rejection(-ENOMEM);
        pending.reset();
    } else pending.reset();
    EXPECT_FALSE(destroyed);
    EXPECT_FALSE(resumed);
    if (reject) {
        kernel_ring_fixture::complete(operation, 1);
        EXPECT_FALSE(controller::inspect().ping());
    } else {
        const auto cancellation = kernel_ring_fixture::submitted(1);
        EXPECT_EQ(IORING_OP_ASYNC_CANCEL, cancellation.opcode);
        kernel_ring_fixture::consume();
        kernel_ring_fixture::complete(cancel_first ? cancellation : operation,
            cancel_first ? 0 : -ECANCELED);
        EXPECT_TRUE(controller::inspect().ping());
        EXPECT_FALSE(destroyed);
        kernel_ring_fixture::complete(cancel_first ? operation : cancellation,
            cancel_first ? -ECANCELED : 0);
        EXPECT_FALSE(controller::inspect().ping());
    }
    EXPECT_TRUE(destroyed);
    EXPECT_FALSE(resumed);
    co_return;
}
ace::promise<int> controlled_value(int fd, bool& destroyed) {
    close_lifetime lifetime{destroyed};
    char byte = 0;
    co_return co_await ace::io::read_query(fd, &byte, 1);
}
ace::task controlled_late_waiter(int fd) {
    bool destroyed = false;
    {
        auto pending = controlled_value(fd, destroyed);
        const auto operation = kernel_ring_fixture::submitted(0);
        kernel_ring_fixture::consume();
        kernel_ring_fixture::complete(operation, 1);
        EXPECT_FALSE(controller::inspect().ping());
        EXPECT_EQ(1, co_await pending);
    }
    EXPECT_TRUE(destroyed);
    co_return;
}
ace::task controlled_socket_cancellation(int returned_fd, bool early) {
    bool destroyed = false, resumed = false;
    auto create = [](bool& destroyed, bool& resumed) -> ace::promise<void> {
        close_lifetime lifetime{destroyed};
        auto socket = co_await ace::net::socket_tcp{};
        resumed = true;
    };
    auto pending = std::make_optional(create(destroyed, resumed));
    const auto operation = kernel_ring_fixture::submitted(0);
    kernel_ring_fixture::consume();
    if (early) {
        kernel_ring_fixture::complete(operation, returned_fd);
        (void)controller::inspect().ping();
        pending.reset();
    } else {
        pending.reset();
        const auto cancellation = kernel_ring_fixture::submitted(1);
        kernel_ring_fixture::consume();
        kernel_ring_fixture::complete(operation, returned_fd);
        kernel_ring_fixture::complete(cancellation, -ENOENT);
        (void)controller::inspect().ping();
    }
    EXPECT_TRUE(destroyed);
    EXPECT_FALSE(resumed);
    EXPECT_EQ(-1, ::fcntl(returned_fd, F_GETFD));
    EXPECT_EQ(EBADF, errno);
    co_return;
}
}

// Verifies an arena failure returns -ENOMEM before publishing an awaited read.
TEST_F(io_submission_fixture, router_allocation_failure_precedes_submission) {
    kernel_ring_fixture ring;
    ASSERT_TRUE(controller::available());
    ace::schedule(controlled_router_allocation_failure(false));
    ace::run();
    EXPECT_TRUE(ace::empty());
}

// Verifies a silent query still submits when the arena cannot allocate a router.
TEST_F(io_submission_fixture, silent_query_needs_no_router_allocation) {
    kernel_ring_fixture ring;
    ASSERT_TRUE(controller::available());
    ace::schedule(controlled_router_allocation_failure(true));
    ace::run();
    EXPECT_TRUE(ace::empty());
}

// Verifies rejected I/O releases every router prepared before submission.
TEST_F(io_submission_fixture, submission_rejection_releases_prepared_router) {
    kernel_ring_fixture ring;
    ASSERT_TRUE(controller::available());
    ace::schedule(controlled_router_submission_rejection());
    ace::run();
    EXPECT_TRUE(ace::empty());
}

// Verifies guard cleanup closes locally when its queued task cannot allocate a router.
TEST_F(io_submission_fixture, guard_close_router_allocation_failure_closes_fd) {
    kernel_ring_fixture ring;
    ASSERT_TRUE(controller::available());
    const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    {
        ace::fs::file_link file{fd, false};
    }
    {
        const router_allocation_limit limit;
        limit.reject();
        ace::run();
    }
    EXPECT_EQ(0u, kernel_ring_fixture::active->sq.sqe_tail);
    EXPECT_EQ(-1, ::fcntl(fd, F_GETFD));
    EXPECT_EQ(EBADF, errno);
    // Close only a leaked descriptor so the red regression leaves no OS resource behind.
    if (::fcntl(fd, F_GETFD) != -1) {
        EXPECT_EQ(0, ::close(fd));
    }
    EXPECT_TRUE(ace::empty());
}

// Verifies a guard closes without allocating when even its fallback frame is refused.
TEST_F(io_submission_fixture, guard_close_frame_allocation_failure_closes_fd) {
    kernel_ring_fixture ring;
    ASSERT_TRUE(controller::available());
    const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    {
        const router_allocation_limit limit;
        limit.reject();
        ace::fs::file_link file{fd, false};
    }
    EXPECT_EQ(0u, kernel_ring_fixture::active->sq.sqe_tail);
    EXPECT_EQ(-1, ::fcntl(fd, F_GETFD));
    EXPECT_EQ(EBADF, errno);
    EXPECT_TRUE(ace::empty());
}

// Verifies an unstarted fallback task owns its FD through move and discard.
TEST_F(io_submission_fixture, guard_close_unstarted_task_closes_fd_on_discard) {
    const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    {
        auto pending = ace::io::guard::pending_close(fd);
        auto moved = std::move(pending);
        EXPECT_FALSE(pending);
        EXPECT_GE(::fcntl(fd, F_GETFD), 0);
        // Failed scheduling destroys this same unstarted owning frame.
    }
    EXPECT_EQ(-1, ::fcntl(fd, F_GETFD));
    EXPECT_EQ(EBADF, errno);
    EXPECT_TRUE(ace::empty());
}

// Verifies an error CQE never retries close against a reused descriptor number.
TEST_F(io_submission_fixture, guard_close_error_does_not_close_reused_fd) {
    kernel_ring_fixture ring;
    ASSERT_TRUE(controller::available());
    fd_pair descriptors;
    const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    {
        ace::fs::file_link file{fd, false};
    }
    ace::schedule(complete_guard_close_with_reused_fd(fd, descriptors.fds[0]));
    ace::run();
    ASSERT_EQ(fd, descriptors.fds[0]);
    EXPECT_GE(::fcntl(descriptors.fds[0], F_GETFD), 0);
    EXPECT_EQ(1u, kernel_ring_fixture::active->sq.sqe_tail);
    EXPECT_TRUE(ace::empty());
}

// Verifies cancel targets the spawned task's exact recv SQE and drains both CQEs.
TEST_F(io_submission_fixture, cancel_spawned_with_recv) {
    check_recv_cancellation(false);
}

// Verifies canceling a pending timeout-or-recv race detaches both observers.
TEST_F(io_submission_fixture, or_compose_with_cancel) {
    check_recv_cancellation(true);
}

// Verifies an eager read retains its frame until both possible CQE orders drain.
TEST_F(io_submission_fixture, eager_read_retains_frame_until_both_completions) {
    for (bool cancel_first : {false, true}) {
        kernel_ring_fixture ring;
        ace::schedule(controlled_read_cancellation(42, cancel_first, false));
        ace::run();
        EXPECT_TRUE(ace::empty());
    }
}

// Verifies rejected cancellation leaves the original request responsible for frame release.
TEST_F(io_submission_fixture, eager_read_rejected_cancel_waits_for_original) {
    kernel_ring_fixture ring;
    ace::schedule(controlled_read_cancellation(42, false, true));
    ace::run();
    EXPECT_TRUE(ace::empty());
}

// Verifies an eager result completed before its waiter remains awaitable.
TEST_F(io_submission_fixture, eager_read_resumes_after_early_completion) {
    kernel_ring_fixture ring;
    ace::schedule(controlled_late_waiter(42));
    ace::run();
    EXPECT_TRUE(ace::empty());
}

// Verifies socket success racing cancellation releases the unclaimed descriptor.
TEST_F(io_submission_fixture, eager_socket_closes_success_racing_cancellation) {
    const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    kernel_ring_fixture ring;
    ace::schedule(controlled_socket_cancellation(fd, false));
    ace::run();
    EXPECT_TRUE(ace::empty());
}

// Verifies a socket FD completed before discard is released without resuming user code.
TEST_F(io_submission_fixture, eager_socket_closes_unclaimed_fd_after_early_cqe) {
    const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    kernel_ring_fixture ring;
    ace::schedule(controlled_socket_cancellation(fd, true));
    ace::run();
    EXPECT_TRUE(ace::empty());
}

// Verifies an unclaimed successful socket query closes its returned FD on destruction.
TEST_F(io_submission_fixture, socket_query_closes_unclaimed_completion) {
    const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    { ace::net::socket_tcp query; query.on_result(fd); }
    EXPECT_EQ(-1, ::fcntl(fd, F_GETFD));
    EXPECT_EQ(EBADF, errno);
}

// Verifies await_resume transfers the completed socket FD out of the query.
TEST_F(io_submission_fixture, socket_query_transfers_completed_descriptor) {
    const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    {
        ace::net::socket_tcp query;
        query.on_result(fd);
        auto socket = query.await_resume();
        const auto [released, closed] = socket.extract();
        EXPECT_EQ(fd, released);
        EXPECT_FALSE(closed);
    }
    EXPECT_GE(::fcntl(fd, F_GETFD), 0);
    EXPECT_EQ(0, ::close(fd));
}

namespace {
ace::task controlled_owned_close(int fd) {
    bool destroyed = false, resumed = false;
    ace::fs::file file("unused");
    static_cast<ace::io::entity<ace::fs::file>&>(file) = ace::io::entity<ace::fs::file>(fd, false);
    { auto pending = pending_owned_close(file, destroyed, resumed); }
    EXPECT_FALSE(destroyed);
    EXPECT_FALSE(resumed);
    EXPECT_TRUE(file.is_closed());
    const auto operation = kernel_ring_fixture::submitted(0);
    EXPECT_EQ(IORING_OP_CLOSE, operation.opcode);
    EXPECT_EQ(1u, kernel_ring_fixture::active->sq.sqe_tail);
    kernel_ring_fixture::consume();
    // Model the kernel's close before making its successful CQE visible.
    EXPECT_EQ(0, ::close(fd));
    kernel_ring_fixture::complete(operation, 0);
    EXPECT_FALSE(controller::inspect().ping());
    EXPECT_TRUE(destroyed);
    EXPECT_FALSE(resumed);
    co_return;
}
ace::task controlled_deferred_eager() {
    std::array<observer, kernel_ring_fixture::capacity> blockers;
    for (auto& watched : blockers) EXPECT_TRUE(controller::nop(&watched));
    bool destroyed = false, resumed = false;
    { auto pending = controlled_read(42, destroyed, resumed); }
    EXPECT_FALSE(resumed);
    std::array<io_uring_sqe, kernel_ring_fixture::capacity> operations;
    for (unsigned index = 0; index < operations.size(); ++index)
        operations[index] = kernel_ring_fixture::submitted(index);
    kernel_ring_fixture::consume();
    for (const auto& operation : operations) kernel_ring_fixture::complete(operation, 0);
    EXPECT_FALSE(controller::inspect().ping());
    EXPECT_TRUE(destroyed);
    EXPECT_FALSE(resumed);
    EXPECT_EQ(kernel_ring_fixture::capacity, kernel_ring_fixture::active->sq.sqe_tail);
    co_return;
}
}

// Verifies cancellation of an owning close keeps its original SQE and issues no cancel SQE.
TEST_F(io_submission_fixture, owning_close_cancellation_keeps_close_submitted) {
    const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    kernel_ring_fixture ring;
    ace::schedule(controlled_owned_close(fd));
    ace::run();
    EXPECT_TRUE(ace::empty());
}

// Verifies cancellation removes an eager deferred read without preparing any read SQE.
TEST_F(io_submission_fixture, deferred_eager_read_cancel_releases_frame_without_sqe) {
    kernel_ring_fixture ring;
    ace::schedule(controlled_deferred_eager());
    ace::run();
    EXPECT_TRUE(ace::empty());
}

namespace {
ace::task cancel_real_eager_read(int fd, int& writer, bool& destroyed, bool& resumed) {
    { auto pending = controlled_read(fd, destroyed, resumed); }
    for (unsigned attempt = 0; attempt < 10000 and not destroyed; ++attempt)
        (void)controller::inspect().ping();
    EXPECT_TRUE(destroyed);
    EXPECT_FALSE(resumed);
    // EOF provides bounded cleanup if cancellation regresses.
    EXPECT_EQ(0, ::close(std::exchange(writer, -1)));
    co_return;
}
}

// Verifies a real canceled eager read drains its cancellation and releases its frame.
TEST_F(io_submission_fixture, eager_read_cancel_drains_real_ring) {
    ASSERT_TRUE(controller::available());
    fd_pair pipe;
    ASSERT_EQ(0, ::pipe(pipe.fds));
    bool destroyed = false, resumed = false;
    ace::schedule(cancel_real_eager_read(pipe.fds[0], pipe.fds[1], destroyed, resumed));
    ace::run();
    EXPECT_TRUE(destroyed);
    EXPECT_FALSE(resumed);
    EXPECT_TRUE(ace::empty());
}

namespace {
ace::task fail_output_assembly(ace::io::link& link) {
    auto& arena = ace::core::arena::get_instance();
    const auto baseline = arena.stats().in_use_bytes;
    ace::io::outcast::command* warmed = nullptr;
    EXPECT_TRUE(ace::io::outcast::_command_pool.capture(warmed));
    ace::io::outcast::_command_pool.raw_release(warmed);
    {
        ace::io::buffer payload;
        EXPECT_TRUE(payload.append("owned payload"));
        const auto limit = ace::cfg::g_config._max_allocation_size;
        const auto breach = ace::cfg::g_config._breach_memory_limit;
        ace::cfg::g_config._max_allocation_size = 1;
        ace::cfg::g_config._breach_memory_limit = false;
        EXPECT_THROW(link.write(std::move(payload)), std::bad_alloc);
        ace::cfg::g_config._max_allocation_size = limit;
        ace::cfg::g_config._breach_memory_limit = breach;
    }
    // No command or CQE owns the payload after failed metadata allocation.
    EXPECT_EQ(baseline, arena.stats().in_use_bytes);
    co_return;
}
}

// Verifies allocation failure before submission releases file and socket output payloads.
TEST_F(io_submission_fixture, output_assembly_failure_retains_payload_ownership) {
    ace::fs::file_link file{-1, true};
    ace::net::connection_link socket{-1, true};
    ace::schedule(fail_output_assembly(file));
    ace::run();
    ace::schedule(fail_output_assembly(socket));
    ace::run();
    EXPECT_TRUE(ace::empty());
}

// Verifies blocking file and socket write failures use the asynchronous negative errno contract.
TEST_F(io_submission_fixture, blocking_output_reports_negative_errno) {
    handler_scope handler;
    ace::fs::file_link file{-1, true};
    ace::net::connection_link socket{-1, true};
    file.write("file");
    EXPECT_EQ(1, failure_calls);
    EXPECT_EQ(-EBADF, last_error);
    socket.write("socket");
    EXPECT_EQ(2, failure_calls);
    EXPECT_EQ(-EBADF, last_error);
}
