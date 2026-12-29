/**
 * @file timer_wait_contract.cpp
 * @brief Exercise timed-wait failures and publication races through the public runtime API.
 * @details Linker wrappers control Linux waits without adding production test hooks.
 * Each case rebuilds its runner so descriptor ownership cannot leak into the next case.
 */
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <thread>
#include <unistd.h>

#include <ace/ace.h>
#include <ace/futures/timeout.h>

namespace {
using namespace std::chrono_literals;

/// @brief Select one deterministic failure or publication window for a complete runtime run.
enum class scenario { normal, create_failure, arm_failure, poll_failure, interrupted, before_wait, after_check, invalid_event };

/// @brief Keep wrapper observations independent between successive runner lifetimes.
struct observations {
    scenario mode;
    const char* name;
    std::atomic_int creates {};
    std::atomic_int arms {};
    std::atomic_int polls {};
    int descriptor = -1; ///< Written by the event-loop thread when creating its timer.
    bool posted = false; ///< Event-loop thread alone requests the helper publication.
    bool delivered = false; ///< Coroutine continuations execute only on the event-loop thread.
    bool completed = false;
};

observations* active = nullptr; ///< Borrowed until the run drains and every helper has joined.

/** @brief Stop immediately with the case name so a failed contract remains useful outside GTest. */
void require(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "%s failed: %s\n", active ? active->name : "timer slack", message);
    std::abort();
}

/// @brief Detect duplicate external delivery without depending on an elapsed-time threshold.
ace::task delivery() {
    require(not active->delivered, "external task delivered twice");
    active->delivered = true;
    co_return;
}

/// @brief Finish publication before returning to the controlled wait-registration window.
void submit() {
    active->posted = true;
    std::jthread sender([] { ace::schedule(delivery()); });
    sender.join();
}

/// @brief Verify repeated waits use the same runner timer and never complete before their requests.
ace::task wait_timer() {
    for (int i = 0; i < 4; ++i) {
        const auto start = std::chrono::steady_clock::now();
        co_await ace::timeout(3ms);
        require(std::chrono::steady_clock::now() - start >= 3ms, "timer delivered early");
    }
    active->completed = true;
}

/** @brief Drain one controlled run and verify that rebuilding its runner closes the borrowed descriptor. */
void check(scenario mode, const char* name) {
    observations result{mode, name};
    active = &result;
    ace::cfg::g_config._runners_amount = 1;
    require(ace::reload(), "single-runner configuration rejected");
    ace::reset_signal();
    ace::schedule(wait_timer());
    ace::run();
    require(ace::empty() and result.completed, "timer run did not drain");
    require(result.creates.load() > 0, "timed-wait path was not exercised");
    if (mode == scenario::before_wait or mode == scenario::after_check)
        require(result.posted and result.delivered, "external publication was not delivered");
    if (mode == scenario::create_failure)
        require(result.arms.load() == 0 and result.polls.load() == 0, "failed creation reached descriptor operations");
    if (mode == scenario::arm_failure)
        require(result.polls.load() == 0, "failed arming reached poll");
    if (mode != scenario::create_failure) {
        require(result.creates.load() == 1, "runner did not reuse its timer descriptor");
        require(result.descriptor >= 0, "timer descriptor creation failed");
        const int flags = ::fcntl(result.descriptor, F_GETFD);
        require(flags >= 0, "timer descriptor is not open");
        require((flags & FD_CLOEXEC) != 0, "timer descriptor lacks close-on-exec");
        require(result.arms.load() > 0, "timer was not armed");
        if (mode != scenario::arm_failure)
            require(result.polls.load() > 0, "timer was not polled");
    }
    // Rebuilding through the public API destroys the owner while observation storage is still live.
    ace::cfg::g_config._runners_amount = 2;
    require(ace::reload(), "runner rebuild rejected");
    if (result.descriptor >= 0) {
        errno = 0;
        require(::fcntl(result.descriptor, F_GETFD) == -1 and errno == EBADF,
                "retired runner left its timer descriptor open");
    }
    ace::reset_signal();
    std::printf("%s passed\n", name);
    active = nullptr;
}
}

extern "C" int __real_timerfd_create(int, int);
extern "C" int __real_timerfd_settime(int, int, const itimerspec*, itimerspec*);
extern "C" int __real_ppoll(pollfd*, nfds_t, const timespec*, const sigset_t*);

/// @brief Force descriptor exhaustion while leaving the dispatcher's sleep fallback available.
extern "C" int __wrap_timerfd_create(int clock, int flags) {
    ++active->creates;
    if (active->mode == scenario::create_failure) {
        errno = EMFILE;
        return -1;
    }
    active->descriptor = __real_timerfd_create(clock, flags);
    return active->descriptor;
}

/// @brief Inject arming failure or publish before the waiter registers its descriptor.
extern "C" int __wrap_timerfd_settime(int fd, int flags, const itimerspec* request, itimerspec* previous) {
    ++active->arms;
    if (active->mode == scenario::arm_failure) {
        errno = ENOSYS;
        return -1;
    }
    const int result = __real_timerfd_settime(fd, flags, request, previous);
    if (active->mode == scenario::before_wait and not active->posted) submit();
    return result;
}

/// @brief Verify bounded sleeps and control failures or publication after the final load check.
extern "C" int __wrap_ppoll(pollfd* events, nfds_t count, const timespec* limit, const sigset_t* signals) {
    const int polls = ++active->polls;
    require(count == 1, "unexpected timed-wait descriptor count");
    require(limit != nullptr, "timed wait has no independent timeout");
    require(limit->tv_sec == 0 and limit->tv_nsec > 0 and limit->tv_nsec <= 1024000,
            "timed wait exceeds its 1024 microsecond bound");
    if (active->mode == scenario::poll_failure) {
        errno = ENOSYS;
        return -1;
    }
    if (active->mode == scenario::invalid_event) {
        events[0].revents = POLLNVAL;
        return 1;
    }
    if (active->mode == scenario::interrupted and polls == 1) {
        errno = EINTR;
        return -1;
    }
    if (active->mode == scenario::before_wait)
        require(not active->posted or active->delivered, "runner slept despite completed publication");
    if (active->mode == scenario::after_check and not active->posted) {
        // A distant expiration ensures that readiness comes from publication, not the original deadline.
        const itimerspec distant{{}, {3600, 0}};
        require(__real_timerfd_settime(events[0].fd, 0, &distant, nullptr) == 0, "test timer arming failed");
        submit();
        const timespec watchdog{1, 0};
        const int ready = __real_ppoll(events, 1, &watchdog, nullptr);
        require(ready == 1 and (events[0].revents & POLLIN) != 0, "publication did not interrupt the registered wait");
        return ready;
    }
    return __real_ppoll(events, count, limit, signals);
}

/// @brief Exercise every fallback and both publication windows in independent runner lifetimes.
int main() {
    check(scenario::normal, "normal timed wait");
    check(scenario::create_failure, "timer descriptor exhaustion");
    check(scenario::arm_failure, "timer arming failure");
    check(scenario::poll_failure, "poll failure");
    check(scenario::interrupted, "interrupted poll");
    check(scenario::before_wait, "publication before wait registration");
    check(scenario::after_check, "publication after final load check");
    check(scenario::invalid_event, "invalid poll event");
    // A long inherited timer slack must not coalesce the entire 3 ms wait.
    // Require the precise descriptor path without imposing a wall-time threshold.
    // The libc prctl wrapper returns int, but the inherited value can be wider.
    const long saved = ::syscall(SYS_prctl, PR_GET_TIMERSLACK, 0, 0, 0, 0);
    require(saved >= 0, "could not read timer slack");
    constexpr unsigned long slack = 50'000'000;
    require(::prctl(PR_SET_TIMERSLACK, slack) == 0, "could not set timer slack");
    check(scenario::normal, "large timer slack");
    require(::prctl(PR_GET_TIMERSLACK) == slack, "dispatcher changed timer slack");
    require(::prctl(PR_SET_TIMERSLACK, static_cast<unsigned long>(saved)) == 0, "could not restore timer slack");
}
