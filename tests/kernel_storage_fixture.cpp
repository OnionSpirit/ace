#include "environment.h"
#include <ace/services/kernelic.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <climits>
#include <cstdlib>
#include <thread>
#include <unistd.h>

namespace {
using controller = ace::services::kernel_controller;

struct completion_observer final : ace::services::kernel_observer {
    int calls = 0;
    int result = -1;
    void on_result(int value) override { ++calls; result = value; }
};

struct lifetime_state {
    int live = 0;
    int prepared = 0;
    bool valid = true;
};

// A bytewise relocation cannot preserve this object's self pointer.
struct tracked_parameter {
    lifetime_state* state;
    const tracked_parameter* self = this;
    explicit tracked_parameter(lifetime_state& value) noexcept : state(&value) { ++state->live; }
    tracked_parameter(const tracked_parameter& other) noexcept : state(other.state) { ++state->live; }
    tracked_parameter(tracked_parameter&& other) noexcept : state(other.state) { ++state->live; }
    ~tracked_parameter() noexcept { --state->live; }
};

void prepare_tracked(io_uring_sqe* sqe, const tracked_parameter& parameter,
                     const std::uint64_t value, const void* pointer) noexcept {
    ++parameter.state->prepared;
    parameter.state->valid = parameter.state->valid and parameter.self == &parameter;
    parameter.state->valid = parameter.state->valid and value == 0xfedcba9876543210ULL;
    parameter.state->valid = parameter.state->valid and pointer == parameter.state;
    io_uring_prep_nop(sqe);
}

ace::task submit_deferred(std::array<completion_observer, controller::max_entries + 1>& observers,
                          lifetime_state& state) {
    for (unsigned index = 0; index < controller::max_entries; ++index)
        EXPECT_TRUE(controller::nop(&observers[index]));
    {
        tracked_parameter parameter(state);
        EXPECT_TRUE(controller::submit(prepare_tracked, &observers.back(), parameter,
                                       std::uint64_t {0xfedcba9876543210ULL}, &state));
    }
    // Every submission precedes the first ping, so this object must be owned
    // exclusively by the overflow queue until preparation becomes possible.
    EXPECT_EQ(0, state.prepared);
    EXPECT_EQ(1, state.live);
    co_return;
}

ace::task submit_signatures(std::array<completion_observer, controller::max_entries + 3>& observers,
                            const int fd, char* output, const char* input) {
    for (unsigned index = 0; index < controller::max_entries; ++index)
        EXPECT_TRUE(controller::nop(&observers[index]));
    EXPECT_TRUE(controller::write(&observers[controller::max_entries], fd, input, 4, 4));
    EXPECT_TRUE(controller::read(&observers[controller::max_entries + 1], fd, output, 4, 0));
    EXPECT_TRUE(controller::nop(&observers.back()));
    co_return;
}
} // namespace

struct kernel_storage_fixture : base_fixture {};

// Verifies deferred tuples are moved as typed objects and destroyed exactly once.
TEST_F(kernel_storage_fixture, deferred_parameters_preserve_lifetime_and_values) {
    ASSERT_TRUE(controller::available());
    std::array<completion_observer, controller::max_entries + 1> observers;
    lifetime_state state;
    ace::schedule(submit_deferred(observers, state));
    ace::run();
    EXPECT_TRUE(ace::empty());
    EXPECT_EQ(1, state.prepared);
    EXPECT_TRUE(state.valid);
    EXPECT_EQ(0, state.live);
    for (const auto& observer : observers) {
        EXPECT_EQ(1, observer.calls);
        EXPECT_EQ(0, observer.result);
    }
}

// Verifies deferred scalar/pointer wrapper signatures prepare real SQEs correctly.
TEST_F(kernel_storage_fixture, deferred_read_write_and_nop_preserve_parameters) {
    ASSERT_TRUE(controller::available());
    // Separate offsets avoid relying on execution order of independent SQEs:
    // the read uses initialized bytes at offset 0, and the write targets offset 4.
    char path[] = "/tmp/ace-kernel-storage-XXXXXX";
    const int fd = ::mkstemp(path);
    ASSERT_GE(fd, 0);
    ::unlink(path);
    constexpr char input[] = "ACE!";
    ASSERT_EQ(4, ::pwrite(fd, input, 4, 0));
    std::array<char, 4> output {};
    std::array<completion_observer, controller::max_entries + 3> observers;
    ace::schedule(submit_signatures(observers, fd, output.data(), input));
    ace::run();
    EXPECT_TRUE(ace::empty());
    for (unsigned index = 0; index < controller::max_entries; ++index) {
        EXPECT_EQ(1, observers[index].calls);
        EXPECT_EQ(0, observers[index].result);
    }
    EXPECT_EQ(4, observers[controller::max_entries].result);
    EXPECT_EQ(4, observers[controller::max_entries + 1].result);
    EXPECT_EQ(1, observers[controller::max_entries].calls);
    EXPECT_EQ(1, observers[controller::max_entries + 1].calls);
    EXPECT_EQ(1, observers.back().calls);
    EXPECT_EQ(0, observers.back().result);
    EXPECT_EQ((std::array<char, 4> {'A', 'C', 'E', '!'}), output);
    std::array<char, 4> written {};
    EXPECT_EQ(4, ::pread(fd, written.data(), written.size(), 4));
    EXPECT_EQ(output, written);
    EXPECT_EQ(0, ::close(fd));
}

// Verifies typed tuple relocation and destruction without requiring a usable ring.
TEST_F(kernel_storage_fixture, queued_parameters_destroy_all_typed_instances) {
    using entity_t = decltype(controller::_submission_buffer.dequeue());
    ace::core::tools::slab_mempool<entity_t> pool;
    lifetime_state state;
    completion_observer observer;
    {
        ace::core::tools::queue<entity_t> queue(pool);
        {
            tracked_parameter parameter(state);
            queue.enqueue(entity_t {prepare_tracked, &observer, parameter,
                                   std::uint64_t {0xfedcba9876543210ULL}, &state});
        }
        EXPECT_EQ(1, state.live);
        {
            auto entity = queue.dequeue();
            EXPECT_TRUE(queue.empty());
            EXPECT_EQ(1, state.live);
            queue.enqueue(std::move(entity));
        }
        EXPECT_EQ(1, state.live);
        // Leaving one request queued covers queue teardown as well as the
        // temporary/moved-from objects destroyed by enqueue and dequeue.
    }
    EXPECT_EQ(0, state.live);
    EXPECT_EQ(0, observer.calls);
}

#include "kernel_ring_fixture.h"
namespace {
struct ring_setup {
    static inline thread_local unsigned attempts;
    static inline thread_local int failure;
    static inline thread_local int fallback;
    static inline thread_local int last;

    static int initialize(unsigned entries, io_uring* ring, io_uring_params* params) {
        ++attempts;
        EXPECT_EQ(controller::max_entries, entries);
        constexpr unsigned cooperative = IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
        EXPECT_LE(attempts, 3u);
        EXPECT_EQ(attempts == 1 ? cooperative | IORING_SETUP_SINGLE_ISSUER :
                  attempts == 2 ? cooperative : 0u, params->flags);
        EXPECT_EQ(0u, params->sq_entries);
        EXPECT_EQ(0u, ring->flags);
        const int error = attempts == 1 ? failure : attempts == 2 ? fallback : last;
        if (error != 0) {
            // A failed setup may already have populated output fields.
            params->sq_entries = 17;
            ring->flags = 42;
            return error;
        }
        return kernel_ring_fixture::initialize(entries, ring, params);
    }

    explicit ring_setup(int first = 0, int second = 0, int third = 0) {
        attempts = 0;
        failure = first;
        fallback = second;
        last = third;
        controller::set_queue_init_for_testing(initialize);
    }
    ~ring_setup() {
        controller::set_queue_init_for_testing(nullptr);
        kernel_ring_fixture::active = nullptr;
    }
};
}

// Cooperative completion processing needs a task-work signal for nonblocking CQ polling.
TEST_F(kernel_storage_fixture, cooperative_ring_uses_taskrun_signal) {
    ring_setup setup;
    EXPECT_TRUE(controller::available());
    EXPECT_EQ(0, controller::initialization_error());
    EXPECT_EQ(1u, setup.attempts);
}

// Kernels predating SINGLE_ISSUER may still support cooperative task work.
TEST_F(kernel_storage_fixture, cooperative_ring_keeps_supported_flags) {
    ring_setup setup(-EINVAL);
    EXPECT_TRUE(controller::available());
    EXPECT_EQ(0, controller::initialization_error());
    EXPECT_EQ(2u, setup.attempts);
}

// Kernels without either feature must still get a clean default ring.
TEST_F(kernel_storage_fixture, cooperative_ring_retries_unsupported_flags) {
    ring_setup setup(-EINVAL, -EINVAL);
    EXPECT_TRUE(controller::available());
    EXPECT_EQ(0, controller::initialization_error());
    EXPECT_EQ(3u, setup.attempts);
}

// A policy refusal is final, and a failed fallback must expose its own errno.
TEST_F(kernel_storage_fixture, cooperative_ring_preserves_setup_errors) {
    {
        ring_setup setup(-EPERM);
        EXPECT_FALSE(controller::available());
        EXPECT_EQ(-EPERM, controller::initialization_error());
        EXPECT_EQ(1u, setup.attempts);
    }
    {
        ring_setup setup(-EINVAL, -EMFILE);
        EXPECT_FALSE(controller::available());
        EXPECT_EQ(-EMFILE, controller::initialization_error());
        EXPECT_EQ(2u, setup.attempts);
    }
    ring_setup setup(-EINVAL, -EINVAL, -EMFILE);
    EXPECT_FALSE(controller::available());
    EXPECT_EQ(-EMFILE, controller::initialization_error());
    EXPECT_EQ(3u, setup.attempts);
}

namespace {
ace::task delayed_pipe_read(int reader, int writer, char& byte, completion_observer& read) {
    std::atomic<bool> submitted{false}, sent{false};
    std::thread sender([writer, &submitted, &sent] {
        while (not submitted.load()) std::this_thread::yield();
        EXPECT_EQ(1, ::write(writer, "x", 1));
        EXPECT_EQ(0, ::close(writer));
        sent.store(true);
    });
    EXPECT_TRUE(controller::read(&read, reader, &byte, 1, std::uint64_t(-1)));
    EXPECT_TRUE(controller::inspect().ping());
    EXPECT_EQ(0, read.calls);
    submitted.store(true);
    // Joining or sleeping here could run cooperative task work on syscall
    // return, hiding a CQ probe that failed to notice the task-work flag.
    while (not sent.load()) {}
    for (unsigned attempt = 0; attempt < 10000 and read.calls == 0; ++attempt)
        (void)controller::inspect().ping();
    EXPECT_EQ(1, read.calls);
    sender.join();
    co_return;
}
}

// Delayed input from another thread must resume a reader even with an empty SQ.
TEST_F(kernel_storage_fixture, delayed_read_completes_without_new_submissions) {
    ASSERT_TRUE(controller::available());
    int descriptors[2];
    ASSERT_EQ(0, ::pipe(descriptors));
    completion_observer read;
    char byte{};
    ace::schedule(delayed_pipe_read(descriptors[0], descriptors[1], byte, read));
    ace::run();
    EXPECT_EQ(0, ::close(descriptors[0]));
    EXPECT_TRUE(ace::empty());
    EXPECT_EQ(1, read.calls);
    EXPECT_EQ(1, read.result);
    EXPECT_EQ('x', byte);
}

namespace {
ace::task controlled_deferred(kernel_ring_fixture&, bool cancel) {
    std::array<completion_observer, kernel_ring_fixture::capacity> original;
    completion_observer deferred, cancellation;
    for (auto& watched : original) EXPECT_TRUE(controller::nop(&watched));
    if (cancel) {
        EXPECT_TRUE(controller::nop(&deferred));
    } else {
        EXPECT_TRUE(controller::cancel_transition(&original.front(), &deferred));
    }
    if (cancel) { EXPECT_TRUE(controller::cancel_transition(&deferred, &cancellation)); }
    std::array<io_uring_sqe, kernel_ring_fixture::capacity> submissions;
    for (unsigned i = 0; i < submissions.size(); ++i)
        submissions[i] = kernel_ring_fixture::submitted(i);
    kernel_ring_fixture::consume();
    for (const auto& submission : submissions) kernel_ring_fixture::complete(submission, 0);
    (void)controller::inspect().ping();
    if (cancel) {
        EXPECT_EQ(1, cancellation.calls);
        EXPECT_EQ(1, deferred.calls);
        EXPECT_EQ(-ECANCELED, deferred.result);
    } else {
        const auto submission = kernel_ring_fixture::submitted(kernel_ring_fixture::capacity);
        EXPECT_EQ(IORING_OP_ASYNC_CANCEL, submission.opcode);
        kernel_ring_fixture::consume();
        kernel_ring_fixture::complete(submission, 0);
        EXPECT_FALSE(controller::inspect().ping());
        EXPECT_EQ(1, deferred.calls);
    }
    for (auto& watched : original) EXPECT_EQ(1, watched.calls);
    co_return;
}
}

// Verifies SQ space advances deferred work while original requests are still counted.
TEST_F(kernel_storage_fixture, saturated_cancellation_uses_available_sq_entries) {
    kernel_ring_fixture ring;
    ace::schedule(controlled_deferred(ring, false));
    ace::run();
    EXPECT_TRUE(ace::empty());
}

// Verifies local cancellation removes a deferred operation before SQE preparation.
TEST_F(kernel_storage_fixture, deferred_cancellation_removes_request_before_preparation) {
    kernel_ring_fixture ring;
    ace::schedule(controlled_deferred(ring, true));
    ace::run();
    EXPECT_TRUE(ace::empty());
}

namespace {
ace::task controlled_multishot() {
    completion_observer operation, cancellation;
    operation._multishot = true;
    EXPECT_TRUE(controller::nop(&operation));
    const auto submitted = kernel_ring_fixture::submitted(0);
    kernel_ring_fixture::consume();
    kernel_ring_fixture::complete(submitted, 7, IORING_CQE_F_MORE);
    EXPECT_TRUE(controller::inspect().ping());
    EXPECT_EQ(1, operation.calls);
    EXPECT_EQ(7, operation.result);
    EXPECT_TRUE(controller::cancel_transition(&operation, &cancellation));
    const auto canceled = kernel_ring_fixture::submitted(1);
    kernel_ring_fixture::consume();
    kernel_ring_fixture::complete(canceled, 0);
    EXPECT_TRUE(controller::inspect().ping());
    EXPECT_EQ(1, cancellation.calls);
    kernel_ring_fixture::complete(submitted, -ECANCELED);
    EXPECT_FALSE(controller::inspect().ping());
    EXPECT_EQ(2, operation.calls);
    EXPECT_EQ(-ECANCELED, operation.result);
    co_return;
}
}

// Verifies nonterminal multishot completions do not remove an operation from accounting.
TEST_F(kernel_storage_fixture, multishot_result_keeps_operation_outstanding_during_cancel) {
    kernel_ring_fixture ring;
    ace::schedule(controlled_multishot());
    ace::run();
    EXPECT_TRUE(ace::empty());
}

namespace {
ace::task saturated_pipe_cancel(int fd, int& writer,
    std::array<completion_observer, controller::max_entries>& reads,
    std::array<char, controller::max_entries>& bytes, completion_observer& cancellation) {
    for (unsigned index = 0; index < reads.size(); ++index)
        EXPECT_TRUE(controller::read(&reads[index], fd, &bytes[index], 1, std::uint64_t(-1)));
    EXPECT_TRUE(controller::cancel_transition(&reads.front(), &cancellation));
    // The writer remains open until cancellation has had a bounded chance to
    // progress. EOF cleanup after the bound prevents a regression hanging CI.
    for (unsigned attempt = 0; attempt < 10000 and cancellation.calls == 0; ++attempt)
        (void)controller::inspect().ping();
    EXPECT_EQ(1, cancellation.calls);
    EXPECT_EQ(0, ::close(std::exchange(writer, -1)));
    co_return;
}
}

// Verifies cancellation progresses on a saturated real ring without an external pipe event.
TEST_F(kernel_storage_fixture, saturated_real_ring_cancels_without_external_event) {
    ASSERT_TRUE(controller::available());
    int descriptors[2];
    ASSERT_EQ(0, ::pipe(descriptors));
    std::array<completion_observer, controller::max_entries> reads;
    std::array<char, controller::max_entries> bytes{};
    completion_observer cancellation;
    ace::schedule(saturated_pipe_cancel(descriptors[0], descriptors[1], reads, bytes, cancellation));
    ace::run();
    EXPECT_TRUE(ace::empty());
    EXPECT_EQ(1, cancellation.calls);
    EXPECT_EQ(1, reads.front().calls);
    EXPECT_EQ(-ECANCELED, reads.front().result);
    for (const auto& read : reads) EXPECT_EQ(1, read.calls);
    EXPECT_EQ(0, ::close(descriptors[0]));
}

namespace {
ace::task controlled_scatter(bool zero_copy, int result) {
    completion_observer operation;
    char header[2]{}, body[5]{};
    iovec segments[]{{header, sizeof(header)}, {body, sizeof(body)}};
    msghdr message{};
    message.msg_iov = segments;
    message.msg_iovlen = 2;
    const int flags = MSG_NOSIGNAL | (zero_copy ? MSG_ZEROCOPY : 0);
    EXPECT_TRUE(controller::sendmsg(&operation, 42, &message, flags));
    const auto request = kernel_ring_fixture::submitted(0);
    EXPECT_EQ(zero_copy ? IORING_OP_SENDMSG_ZC : IORING_OP_SENDMSG, request.opcode);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(&message), request.addr);
    EXPECT_NE(0u, request.msg_flags & MSG_NOSIGNAL);
    kernel_ring_fixture::consume();
    // A short write crosses the header boundary. Only an explicit zero-copy
    // request must wait for the notification before the caller can retry.
    const bool notify = zero_copy and result >= 0;
    kernel_ring_fixture::complete(request, result, notify ? IORING_CQE_F_MORE : 0);
    if (notify) {
        EXPECT_TRUE(controller::inspect().ping());
        EXPECT_EQ(0, operation.calls);
        kernel_ring_fixture::complete(request, 0, IORING_CQE_F_NOTIF);
    }
    EXPECT_FALSE(controller::inspect().ping());
    EXPECT_EQ(1, operation.calls);
    EXPECT_EQ(result, operation.result);
    co_return;
}

ace::task controlled_zero_copy(int notification_result, bool cancel_between, bool fail_immediately) {
    completion_observer operation, cancellation;
    std::array<char, 7> bytes{};
    EXPECT_TRUE(controller::send_zc(&operation, 42, bytes.data(), bytes.size(), 0, 0));
    const auto submitted = kernel_ring_fixture::submitted(0);
    kernel_ring_fixture::consume();
    if (fail_immediately) {
        kernel_ring_fixture::complete(submitted, -EINVAL);
        EXPECT_FALSE(controller::inspect().ping());
        EXPECT_EQ(1, operation.calls);
        EXPECT_EQ(-EINVAL, operation.result);
        co_return;
    }
    kernel_ring_fixture::complete(submitted, 7, IORING_CQE_F_MORE);
    EXPECT_TRUE(controller::inspect().ping());
    EXPECT_EQ(0, operation.calls);
    if (cancel_between) {
        EXPECT_TRUE(controller::cancel_transition(&operation, &cancellation));
        const auto canceled = kernel_ring_fixture::submitted(1);
        kernel_ring_fixture::consume();
        kernel_ring_fixture::complete(canceled, -ENOENT);
        EXPECT_TRUE(controller::inspect().ping());
        EXPECT_EQ(1, cancellation.calls);
        EXPECT_EQ(-ENOENT, cancellation.result);
        EXPECT_EQ(0, operation.calls);
    }
    kernel_ring_fixture::complete(submitted, notification_result, IORING_CQE_F_NOTIF);
    EXPECT_FALSE(controller::inspect().ping());
    EXPECT_EQ(1, operation.calls);
    EXPECT_EQ(7, operation.result);
    co_return;
}
}

// Ordinary scatter sends complete on the send CQE. Explicit zero-copy still protects both segments.
TEST_F(kernel_storage_fixture, scatter_send_respects_zero_copy_request) {
    for (bool zero_copy : {false, true}) {
        // A terminal error has no release notification even for a zero-copy request.
        for (int result : {3, -EPIPE}) {
            kernel_ring_fixture ring;
            ace::schedule(controlled_scatter(zero_copy, result));
            ace::run();
            EXPECT_TRUE(ace::empty());
        }
    }
}

// Verifies zero-copy notification payloads cannot replace the original sent byte count.
TEST_F(kernel_storage_fixture, zero_copy_reports_bytes_only_after_notification) {
    for (const int result : {0, INT_MIN, static_cast<int>(IORING_NOTIF_USAGE_ZC_COPIED)}) {
        for (const bool cancel_between : {false, true}) {
            kernel_ring_fixture ring;
            ace::schedule(controlled_zero_copy(result, cancel_between, false));
            ace::run();
            EXPECT_TRUE(ace::empty());
        }
    }
}

// Verifies an immediate zero-copy submission error completes without a notification.
TEST_F(kernel_storage_fixture, zero_copy_terminal_error_requires_no_notification) {
    kernel_ring_fixture ring;
    ace::schedule(controlled_zero_copy(0, false, true));
    ace::run();
    EXPECT_TRUE(ace::empty());
}
