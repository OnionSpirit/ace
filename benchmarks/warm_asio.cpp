/**
 * @file warm_asio.cpp
 * @brief Measure enqueue and drain on reusable, warmed Asio worker threads.
 *
 * Every batch queues the same 16384 coroutine bodies before any run() begins.
 * N-1 workers and the benchmark thread drain it, then rendezvous before restart().
 * Timed work includes coroutine creation, enqueue, drain, rendezvous and exact-once
 * validation; thread creation/join and completion-storage allocation are setup.
 * The shared io_context retains Asio's scheduling policy; only Asio and standard
 * C++ synchronization are used. No work guard keeps an exhausted batch running.
 */
#define BOOST_ERROR_CODE_HEADER_ONLY
#include "paired.h"
#include <boost/asio.hpp>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace {
namespace asio = boost::asio;

/// @brief Give each queued coroutine its own completion slot without atomic contention.
asio::awaitable<void> empty_task(int& completed) { ++completed; co_return; }

/**
 * @brief Reuse workers while keeping restart and enqueue outside all active run calls.
 *
 * A generation wakes each worker once per batch. The caller waits for every run
 * to return before reusing storage or restarting the context. Shutdown also wakes
 * a partially constructed worker group. Completion storage outlives the context,
 * so exceptions during enqueue can safely destroy unexecuted coroutine frames.
 */
class worker_pool {
    std::vector<int> _completed;
    asio::io_context _context;
    std::atomic<bool> _coroutine_failed {false};
    std::mutex _mutex;
    std::condition_variable _start;
    std::condition_variable _done;
    std::size_t _generation = 0;
    std::size_t _pending = 0;
    bool _stopping = false;
    std::exception_ptr _failure;
    std::vector<std::jthread> _workers;

public:
    /**
     * @brief Create parked workers whose first generation performs the warmup.
     * @param count Total runners, including the benchmark thread.
     * @throws Allocation or thread-start failures after joining all started workers.
     */
    explicit worker_pool(int count)
        : _completed(paired::queued_tasks, 0), _context(count) {
        try {
            _workers.reserve(count - 1);
            for (int i = 1; i < count; ++i)
                _workers.emplace_back([this] { worker(); });
        } catch (...) {
            shutdown();
            throw;
        }
    }

    worker_pool(const worker_pool&) = delete;
    worker_pool& operator=(const worker_pool&) = delete;

    ~worker_pool() { shutdown(); }

    /// @brief Queue the whole batch before releasing any thread into io_context::run().
    void batch() {
        // Previous batch() joined all run calls; restart() cannot race a runner.
        _context.restart();
        _coroutine_failed.store(false, std::memory_order_relaxed);
        std::fill(_completed.begin(), _completed.end(), 0);
        for (int& value : _completed) {
            asio::co_spawn(_context, empty_task(value), [this](std::exception_ptr error) {
                if (error) _coroutine_failed.store(true, std::memory_order_relaxed);
            });
        }
        {
            std::lock_guard lock(_mutex);
            _pending = _workers.size();
            ++_generation;
        }
        _start.notify_all();
        run();
        std::unique_lock lock(_mutex);
        _done.wait(lock, [this] { return _pending == 0; });
        if (_failure) std::rethrow_exception(_failure);
    }

    /// @brief Require each identifier exactly once and preserve coroutine failures.
    bool checked() const {
        if (_coroutine_failed.load(std::memory_order_relaxed)) return false;
        for (int value : _completed) if (value != 1) return false;
        return true;
    }

private:
    /// @brief Convert a run failure into a batch error and let every participant exit.
    void run() noexcept {
        try {
            _context.run();
        } catch (...) {
            std::lock_guard lock(_mutex);
            if (not _failure) _failure = std::current_exception();
            _context.stop();
        }
    }

    /// @brief Wait between batches without creating a thread inside the timed interval.
    void worker() {
        std::size_t seen = 0;
        std::unique_lock lock(_mutex);
        while (true) {
            _start.wait(lock, [this, &seen] { return _stopping or _generation != seen; });
            if (_stopping) return;
            seen = _generation;
            lock.unlock();
            run();
            lock.lock();
            if (--_pending == 0) _done.notify_one();
        }
    }

    /// @brief Release parked workers before joining, including on partial startup.
    void shutdown() noexcept {
        {
            std::lock_guard lock(_mutex);
            _stopping = true;
        }
        _start.notify_all();
        _workers.clear();
    }
};

static void bm_pair_warm_queue(benchmark::State& state) {
    try {
        worker_pool workers(static_cast<int>(state.range(0)));
        workers.batch();
        if (not workers.checked()) {
            state.SkipWithError("Asio warmup task loss/duplication");
            return;
        }
        for (auto _ : state) {
            workers.batch();
            if (not workers.checked()) {
                state.SkipWithError("Asio task loss/duplication");
                break;
            }
        }
    } catch (const std::exception& error) {
        state.SkipWithError(error.what());
    } catch (...) {
        state.SkipWithError("Unknown Asio warm queue failure");
    }
    paired::items(state, paired::queued_tasks);
}

BENCHMARK(bm_pair_warm_queue)->Arg(1)->Arg(4)->Arg(8)->Arg(16)->Arg(64)->UseRealTime();
}
