#include <fcntl.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <unistd.h>

#include "environment.h"
#include "kernel_ring_fixture.h"

#include <ace/console.h>
#include <ace/fs.h>
#include <ace/futures/spawn.h>

namespace {

struct fs_fixture : base_fixture {
    static constexpr const char* rewrite_path = "test_open_rewrite_truncates.txt";
    static constexpr const char* self_move_path = "test_file_self_move.txt";

    static ace::task fs_testing(std::string path, bool& completed) {
        auto file = co_await ace::fs::file(path).open(O_CREAT | O_WRONLY | O_TRUNC);
        EXPECT_TRUE(static_cast<bool>(file));
        if (not file) co_return;
        file.writeln("testing flex {}", 1);
        completed = true;
    }

    static ace::task file_write_and_read_task(std::string path, bool& completed) {
        {
            auto file = co_await ace::fs::file(path).open(O_CREAT | O_WRONLY | O_TRUNC);
            EXPECT_TRUE(static_cast<bool>(file));
            if (not file) co_return;
            file.writeln("hello fs");
        }
        // Drain queued writes before reopening the file for the exact readback.
        while (ace::services::kernel_controller::inspect().ping())
            co_await ace::suspend();
        auto file = co_await ace::fs::file(path).open(O_RDONLY);
        EXPECT_TRUE(static_cast<bool>(file));
        if (not file) co_return;
        auto result = co_await file.read_buf();
        EXPECT_TRUE(static_cast<bool>(result));
        if (not result) co_return;
        EXPECT_EQ("hello fs\n", result.value().as<std::string>());
        completed = true;
    }

    static ace::task file_open_fail_task(ace::bus<bool>& result) {
        auto f = ace::fs::file("nonexistent_file_12345.txt");
        if (auto f_entity = co_await f.open(O_RDONLY))
            result << false;
        else
            result << true;
        co_return;
    }

    static ace::task open_rewrite_task(const char* path, ace::bus<bool>& result) {
        auto f = ace::fs::file(path);
        auto f_entity = co_await f.open_rewrite();
        result << static_cast<bool>(f_entity);
        co_return;
    }

    static ace::task self_move_open_task(std::filesystem::path path,
                                         bool& io_available, bool& opened) {
        ace::fs::file file(path);
        auto* self = &file;
        file = std::move(*self);
        io_available = ace::services::kernel_controller::available();
        if (not io_available)
            co_return;
        auto link = co_await file.open_rdonly();
        opened = static_cast<bool>(link);
        co_return;
    }

    void TearDown() override {
        std::error_code error;
        std::filesystem::remove(rewrite_path, error);
        std::filesystem::remove(self_move_path, error);
    }
};

// Verifies that an open query takes its pathname when created.
TEST_F(fs_fixture, open_query_owns_path_before_await) {
    ace::fs::file source("ace-open-original.txt");
    auto request = source.open_rdonly();
    auto moved = std::move(source);
    // Moving the source cannot transfer the pathname already owned by request.
    EXPECT_TRUE(moved._path.empty());
    (void)request;
}

ace::task open_after_source_destruction(std::filesystem::path path) {
    auto request = ace::fs::file(std::move(path)).open_rdonly();
    auto file = co_await request;
    EXPECT_TRUE(static_cast<bool>(file));
    if (not file) co_return;
    char byte = 0;
    EXPECT_EQ(1, co_await file.read(&byte, 1));
    EXPECT_EQ('x', byte);
}

ace::promise<void> eager_open_until_canceled(bool& destroyed, bool& resumed) {
    struct lifetime {
        bool& destroyed;
        ~lifetime() { destroyed = true; }
    } marker{destroyed};
    (void)co_await ace::fs::file("/dev/null").open_rdonly();
    resumed = true;
}

ace::task discard_pending_eager_open(bool& destroyed, bool& resumed) {
    {
        auto pending = eager_open_until_canceled(destroyed, resumed);
        EXPECT_FALSE(resumed);
        (void)pending;
    }
    // The eager result is gone, but the kernel still borrows its pathname
    // and observer until both completion events have been processed.
    EXPECT_FALSE(destroyed);
    co_return;
}

ace::promise<bool> eager_open_for_late_waiter() {
    auto opened = co_await ace::fs::file("/dev/null").open_rdonly();
    co_return static_cast<bool>(opened);
}

ace::task await_completed_eager_open(bool& completed) {
    auto pending = eager_open_for_late_waiter();
    // Drive the owning ring until the original CQE arrives, before installing
    // a waiter for the eager coroutine.
    while (ace::services::kernel_controller::inspect().ping())
        co_await ace::suspend();
    completed = co_await pending;
}

ace::task drop_completed_open(ace::fs::file& file, int fd, bool& ran) {
    auto request = file.open_rdonly();
    // A real FD models a successful CQE followed by cancellation before resume.
    request.on_result(fd);
    ran = true;
    co_await std::suspend_always{};
}

ace::task cancel_completed_open(ace::fs::file& file, int fd, bool& ran) {
    auto handle = co_await ace::spawn(drop_completed_open(file, fd, ran));
    while (not ran)
        co_await ace::suspend();
    handle.cancel();
    (void)co_await handle.join();
}
// Verifies cancellation after the successful open CQE releases the unclaimed FD.
TEST_F(fs_fixture, open_query_closes_unclaimed_completion_after_cancellation) {
    const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    ace::fs::file source("/dev/null");
    bool ran = false;
    ace::schedule(cancel_completed_open(source, fd, ran));
    ace::run();
    ASSERT_TRUE(ran);
    ASSERT_TRUE(ace::empty());
    // A successful CQE owns the FD even when await_resume never returned it.
    const auto result = ::fcntl(fd, F_GETFD);
    EXPECT_EQ(-1, result);
    if (result != -1)
        (void)::close(fd);
}

// Verifies a query created from a temporary can open and read the original path.
TEST_F(fs_fixture, open_query_survives_source_destruction) {
    const int error = -ace::services::kernel_controller::initialization_error();
    if (error == EPERM or error == EACCES or error == ENOSYS or error == EOPNOTSUPP)
        GTEST_SKIP() << "io_uring unavailable: " << std::strerror(error);
    ASSERT_EQ(0, error);

    std::string path = (std::filesystem::temp_directory_path() / "ace-open-XXXXXX").string();
    const int fd = ::mkstemp(path.data());
    ASSERT_GE(fd, 0);
    struct temporary_file {
        const std::string& path;
        ~temporary_file() { (void)::unlink(path.c_str()); }
    } cleanup{path};
    const auto written = ::write(fd, "x", 1);
    ASSERT_EQ(0, ::close(fd));
    ASSERT_EQ(1, written);
    ace::schedule(open_after_source_destruction(path));
    ace::run();
    EXPECT_TRUE(ace::empty());
}

// Verifies dropping a pending eager open defers frame destruction until its CQEs.
TEST_F(fs_fixture, open_query_pins_discarded_eager_frame) {
    const int error = -ace::services::kernel_controller::initialization_error();
    if (error == EPERM or error == EACCES or error == ENOSYS or error == EOPNOTSUPP)
        GTEST_SKIP() << "io_uring unavailable: " << std::strerror(error);
    ASSERT_EQ(0, error);
    bool destroyed = false;
    bool resumed = false;
    ace::schedule(discard_pending_eager_open(destroyed, resumed));
    ace::run();
    EXPECT_TRUE(ace::empty());
    EXPECT_TRUE(destroyed);
    EXPECT_FALSE(resumed);
}

// Verifies that a waiter can attach after an eager open's CQE has been drained.
TEST_F(fs_fixture, open_query_resumes_late_eager_waiter) {
    const int error = -ace::services::kernel_controller::initialization_error();
    if (error == EPERM or error == EACCES or error == ENOSYS or error == EOPNOTSUPP)
        GTEST_SKIP() << "io_uring unavailable: " << std::strerror(error);
    ASSERT_EQ(0, error);
    bool completed = false;
    ace::schedule(await_completed_eager_open(completed));
    ace::run();
    EXPECT_TRUE(ace::empty());
    EXPECT_TRUE(completed);
}

struct temporary_fs_path {
    std::string path = (std::filesystem::temp_directory_path() / "ace-fs-XXXXXX").string();
    temporary_fs_path() {
        const int fd = ::mkstemp(path.data());
        EXPECT_GE(fd, 0);
        if (fd >= 0) { EXPECT_EQ(0, ::close(fd)); }
    }
    ~temporary_fs_path() { (void)::unlink(path.c_str()); }
};

void run_file_task(ace::task operation, const bool& completed) {
    const int error = -ace::services::kernel_controller::initialization_error();
    if (error == EPERM or error == EACCES or error == ENOSYS or error == EOPNOTSUPP)
        GTEST_SKIP() << "io_uring unavailable: " << std::strerror(error);
    ASSERT_EQ(0, error);
    ace::schedule(std::move(operation));
    ace::run();
    EXPECT_TRUE(ace::empty());
    EXPECT_TRUE(completed);
}

thread_local int write_error = 0;

ace::task read_only_file(const std::string& path, bool& completed) {
    auto file = co_await ace::fs::file(path).open_rdonly();
    EXPECT_TRUE(static_cast<bool>(file));
    if (not file) co_return;
    std::string bytes(4, '\0');
    EXPECT_EQ(4, co_await file.read(bytes));
    EXPECT_EQ("seed", bytes);
    // A readable O_RDWR link would also pass the first two checks.
    file.write("bad");
    completed = true;
}

// Verifies open_rdonly permits reads and rejects writes through the outcast handler.
TEST_F(fs_fixture, file_open_rdonly) {
    temporary_fs_path temporary;
    ASSERT_TRUE(std::ofstream(temporary.path) << "seed");
    write_error = 0;
    const auto previous = ace::io::outcast::fail_cb_handler;
    ace::io::outcast::fail_cb_handler = [](int error, const std::span<const char>&) {
        write_error = error;
    };
    bool completed = false;
    run_file_task(read_only_file(temporary.path, completed), completed);
    ace::io::outcast::fail_cb_handler = previous;
    if (IsSkipped() or HasFatalFailure()) return;
    EXPECT_EQ(-EBADF, write_error);
}

ace::task append_only_file(const std::string& path, bool& completed) {
    for (const auto text : {"first", "second"}) {
        auto file = co_await ace::fs::file(path).open_wronly();
        EXPECT_TRUE(static_cast<bool>(file));
        if (not file) co_return;
        char byte = 0;
        EXPECT_EQ(-EBADF, co_await file.read(&byte, 1));
        file.write(std::string_view{text});
        // The second open must see the first write, even on a busy runner.
        while (ace::services::kernel_controller::ping())
            co_await ace::suspend();
    }
    completed = true;
}

// Verifies open_wronly creates a missing file and appends without enabling reads.
TEST_F(fs_fixture, file_open_wronly) {
    temporary_fs_path temporary;
    ASSERT_TRUE(std::filesystem::remove(temporary.path));
    bool completed = false;
    run_file_task(append_only_file(temporary.path, completed), completed);
    if (IsSkipped() or HasFatalFailure()) return;
    std::ifstream input(temporary.path);
    EXPECT_EQ("firstsecond", std::string(std::istreambuf_iterator<char>(input), {}));
}

ace::task rewrite_new_file(const std::string& path, bool& completed) {
    auto file = co_await ace::fs::file(path).open_rewrite();
    EXPECT_TRUE(static_cast<bool>(file));
    if (not file) co_return;
    char byte = 0;
    // EOF on an empty file distinguishes read/write access from O_WRONLY.
    EXPECT_EQ(0, co_await file.read(&byte, 1));
    file.write("new");
    completed = true;
}

// Verifies open_rewrite creates a missing file with a readable and writable link.
TEST_F(fs_fixture, file_open_rewrite) {
    temporary_fs_path temporary;
    ASSERT_TRUE(std::filesystem::remove(temporary.path));
    bool completed = false;
    run_file_task(rewrite_new_file(temporary.path, completed), completed);
    if (IsSkipped() or HasFatalFailure()) return;
    std::ifstream input(temporary.path);
    EXPECT_EQ("new", std::string(std::istreambuf_iterator<char>(input), {}));
}

ace::task read_file_string(const std::string& path, const std::string& expected, bool& completed) {
    auto file = co_await ace::fs::file(path).open_rdonly();
    EXPECT_TRUE(static_cast<bool>(file));
    if (not file) co_return;
    std::string actual(expected.size() + 1, '#');
    EXPECT_EQ(static_cast<int>(expected.size()), co_await file.read(actual));
    // The string overload may only overwrite bytes returned by the kernel.
    EXPECT_EQ(expected + '#', actual);
    EXPECT_EQ(0, co_await file.read(actual));
    EXPECT_EQ(expected + '#', actual);

    auto reopened = co_await ace::fs::file(path).open_rdonly();
    EXPECT_TRUE(static_cast<bool>(reopened));
    if (not reopened) co_return;
    auto result = co_await reopened.read_buf();
    EXPECT_TRUE(result.has_value());
    if (result) { EXPECT_EQ(expected, result->as<std::string>()); }
    completed = true;
}

// Verifies both string read paths preserve embedded NULs and the full payload.
TEST_F(fs_fixture, file_read_str) {
    temporary_fs_path temporary;
    std::string expected(128, 'x');
    expected[1] = '\0';
    expected.back() = 'z';
    ASSERT_TRUE(std::ofstream(temporary.path, std::ios::binary) << expected);
    bool completed = false;
    run_file_task(read_file_string(temporary.path, expected, completed), completed);
}

ace::task controlled_file_output() {
    ace::fs::file_link file{42, true};
    file.writeln("body");
    const auto operation = kernel_ring_fixture::submitted(0);
    EXPECT_EQ(IORING_OP_WRITEV, operation.opcode);
    EXPECT_EQ(42, operation.fd);
    EXPECT_EQ(UINT64_MAX, operation.off);
    EXPECT_EQ(2u, operation.len);
    // Inspect the borrowed iovecs before completion releases the outcast command.
    if (operation.opcode == IORING_OP_WRITEV and operation.len == 2) {
        const auto* parts = reinterpret_cast<const iovec*>(operation.addr);
        EXPECT_EQ("body", std::string_view(static_cast<const char*>(parts[0].iov_base), parts[0].iov_len));
        EXPECT_EQ("\n", std::string_view(static_cast<const char*>(parts[1].iov_base), parts[1].iov_len));
    }
    kernel_ring_fixture::consume();
    kernel_ring_fixture::complete(operation, 5);
    EXPECT_FALSE(ace::services::kernel_controller::ping());
    co_return;
}

// Verifies file_link::writeln submits the payload and newline in one writev request.
TEST_F(fs_fixture, file_output_action) {
    kernel_ring_fixture ring;
    ace::schedule(controlled_file_output());
    ace::run();
    EXPECT_TRUE(ace::empty());
}

ace::task controlled_file_input(ace::fs::file_link& file, std::string& bytes) {
    EXPECT_EQ(2, co_await file.read(bytes));
}

ace::task complete_file_input(std::string& bytes) {
    ace::fs::file_link file{42, true};
    auto reader = co_await ace::spawn(controlled_file_input(file, bytes));
    while (not reader.done() and kernel_ring_fixture::active->sq.sqe_tail == 0)
        co_await ace::suspend();
    if (reader.done()) {
        ADD_FAILURE() << "read completed without a submission";
        co_return;
    }
    const auto operation = kernel_ring_fixture::submitted(0);
    EXPECT_EQ(IORING_OP_READ, operation.opcode);
    EXPECT_EQ(42, operation.fd);
    EXPECT_EQ(bytes.size(), operation.len);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(bytes.data()), operation.addr);
    // The sentinel offset is what advances the shared file position on a read.
    EXPECT_EQ(UINT64_MAX, operation.off);
    std::memcpy(bytes.data(), "ok", 2);
    kernel_ring_fixture::consume();
    kernel_ring_fixture::complete(operation, 2);
    EXPECT_TRUE(co_await reader.join());
}

// Verifies file_link::read submits a current-position read and propagates a short CQE.
TEST_F(fs_fixture, file_input_action) {
    kernel_ring_fixture ring;
    ASSERT_TRUE(ace::services::kernel_controller::available());
    std::string bytes(3, '#');
    ace::schedule(complete_file_input(bytes));
    ace::run();
    EXPECT_TRUE(ace::empty());
    EXPECT_EQ("ok#", bytes);
}

// Verifies an asynchronous write creates the exact expected file contents.
TEST_F(fs_fixture, do_fs_tests) {
    const int error = -ace::services::kernel_controller::initialization_error();
    if (error == EPERM or error == EACCES or error == ENOSYS or error == EOPNOTSUPP)
        GTEST_SKIP() << "io_uring unavailable: " << std::strerror(error);
    ASSERT_EQ(0, error);
    temporary_fs_path temporary;
    bool completed = false;
    ace::schedule(fs_testing(temporary.path, completed));
    ace::run();
    ASSERT_TRUE(completed);
    ASSERT_TRUE(ace::empty());
    std::ifstream input(temporary.path, std::ios::binary);
    ASSERT_TRUE(input.is_open());
    const std::string bytes((std::istreambuf_iterator<char>(input)), {});
    EXPECT_EQ("testing flex 1\n", bytes);
}

// Verifies asynchronous write and read return every expected byte.
TEST_F(fs_fixture, file_write_and_read) {
    const int error = -ace::services::kernel_controller::initialization_error();
    if (error == EPERM or error == EACCES or error == ENOSYS or error == EOPNOTSUPP)
        GTEST_SKIP() << "io_uring unavailable: " << std::strerror(error);
    ASSERT_EQ(0, error);
    temporary_fs_path temporary;
    bool completed = false;
    ace::schedule(file_write_and_read_task(temporary.path, completed));
    ace::run();
    EXPECT_TRUE(completed);
    EXPECT_TRUE(ace::empty());
}

// Verifies opening a nonexistent file read-only produces an invalid file link.
TEST_F(fs_fixture, file_open_fail) {
    ace::bus<bool> result;
    ace::schedule(file_open_fail_task(result));
    ace::run();
    EXPECT_TRUE(ace::empty());
    auto res = fetch(result);
    ASSERT_GE(res.size(), 1u);
    // true is published only by the expected failed-open branch.
    EXPECT_TRUE(res[0]);
}

// Verifies open_rewrite truncates an existing file before returning its link.
TEST_F(fs_fixture, open_rewrite_truncates_existing_file) {
    {
        std::ofstream existing(rewrite_path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(existing.is_open());
        existing << "content that must be removed";
    }
    ASSERT_GT(std::filesystem::file_size(rewrite_path), 0u);

    ace::bus<bool> result;
    ace::schedule(open_rewrite_task(rewrite_path, result));
    ace::run();
    ASSERT_TRUE(ace::empty());
    const auto res = fetch(result);
    ASSERT_EQ(res.size(), 1u);
    ASSERT_TRUE(res[0]);
    // File size directly observes O_TRUNC without relying on buffered write timing.
    EXPECT_EQ(std::filesystem::file_size(rewrite_path), 0u);
}

// Verifies that self-move leaves the file path and idle descriptor state unchanged.
TEST_F(fs_fixture, file_self_move_preserves_path) {
    const std::filesystem::path path(self_move_path);
    ace::fs::file file(path);
    auto* self = &file;
    file = std::move(*self);

    // The path is public state; checking it keeps this regression independent of io_uring.
    EXPECT_EQ(path, file._path);
    EXPECT_TRUE(file.is_closed());
}

// Verifies that self-move retains an owned descriptor in the file entity.
TEST_F(fs_fixture, file_self_move_preserves_descriptor_ownership) {
    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(0, ::pipe(pipe_fds));

    ace::fs::file file(self_move_path);
    // open() consumes the entity, so use the public base assignment to exercise
    // self-move while the file still owns a descriptor.
    auto& base = static_cast<ace::io::entity<ace::fs::file>&>(file);
    base = ace::io::entity<ace::fs::file>{pipe_fds[0], false};
    auto* self = &file;
    file = std::move(*self);

    EXPECT_FALSE(file.is_closed());
    auto [fd, closed] = file.extract();
    // Extracting the same live FD proves sole ownership survived without io_uring.
    EXPECT_EQ(pipe_fds[0], fd);
    EXPECT_FALSE(closed);
    EXPECT_NE(-1, ::fcntl(fd, F_GETFD));
    ::close(fd);
    ::close(pipe_fds[1]);
}

// Verifies ordinary move assignment still transfers the source file path.
TEST_F(fs_fixture, file_move_assignment_transfers_path) {
    ace::fs::file destination("previous.txt");
    ace::fs::file source("incoming.txt");
    auto& assigned = destination = std::move(source);

    // The destination must use the incoming pathname after its old state is replaced.
    EXPECT_EQ(std::filesystem::path("incoming.txt"), destination._path);
    EXPECT_EQ(&destination, &assigned);
    EXPECT_TRUE(destination.is_closed());
}

// Verifies that a self-moved file still opens its original path when io_uring is available.
TEST_F(fs_fixture, file_self_move_still_opens_original_path) {
    {
        std::ofstream existing(self_move_path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(existing.is_open());
        existing << "self-move target";
    }

    bool io_available = false;
    bool opened = false;
    ace::schedule(self_move_open_task(self_move_path, io_available, opened));
    ace::run();
    ASSERT_TRUE(ace::empty());
    if (not io_available)
        GTEST_SKIP() << "io_uring is unavailable in this environment";
    // Opening the original file checks the public behavior after self-move.
    EXPECT_TRUE(opened);
}

} // namespace

namespace {
ace::task write_one_file_byte(ace::fs::file_link& file, std::string_view byte) {
    file.write(std::move(byte));
    co_return;
}

// Verifies separately completed writes advance the shared regular-file position.
TEST_F(fs_fixture, sequential_output_advances_file_position) {
    const int error = -ace::services::kernel_controller::initialization_error();
    if (error == EPERM or error == EACCES or error == ENOSYS or error == EOPNOTSUPP)
        GTEST_SKIP() << "io_uring unavailable: " << std::strerror(error);
    ASSERT_EQ(0, error);
    temporary_fs_path temporary;
    const int fd = ::open(temporary.path.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0600);
    ASSERT_GE(fd, 0);
    ace::fs::file_link file{fd, true};
    ace::schedule(write_one_file_byte(file, "A"));
    ace::run();
    ace::schedule(write_one_file_byte(file, "B"));
    ace::run();
    EXPECT_EQ(2, ::lseek(fd, 0, SEEK_CUR));
    char bytes[2] {};
    EXPECT_EQ(2, ::pread(fd, bytes, 2, 0));
    EXPECT_EQ("AB", std::string_view(bytes, 2));
    EXPECT_EQ(0, ::close(fd));
}
}
