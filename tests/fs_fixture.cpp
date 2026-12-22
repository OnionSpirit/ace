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
