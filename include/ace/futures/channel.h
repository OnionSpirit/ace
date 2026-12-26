/**
 * @file channel.h
 * @brief Concurrent MPMC channel for async message passing between coroutines.
 *
 * @details The @c ace::futures::channel<T> is a multi-producer/multi-consumer
 * message-passing primitive.  Producers push data via @c push() or
 * @c operator<<; consumers pull via @c pull() (returns an awaitable) or
 * @c operator>>.  Blocking producers can use @c pending_push() which
 * suspends until capacity is available.
 *
 * ### Allocation policies
 *
 * | Policy | Data queue | Waiters queue |
 * |---|---|---|
 * | @c e_dynamic (default) | Dynamic (heap-allocating) | Awaitable frame |
 * | @c e_static | Bounded, fixed at compile time | Awaitable frame |
 *
 * ### Variants
 *
 * | Alias | Description |
 * |---|---|
 * | @c bus<T,N> | Multiple producers and consumers |
 * | @c funnel<T,N> | Multiple producers, one consumer |
 * | @c bridge<T,N> | One producer and one consumer |
 * | @c local<T> | Single-threaded queue |
 *
 * @see ace::futures::cutex
 */
#ifndef ACE_FUTURE_CHANNEL_H
#define ACE_FUTURE_CHANNEL_H

#include <nukes/dynamic/mpmc_queue.h>
#include <nukes/dynamic/mpsc_queue.h>
#include <nukes/dynamic/regular_queue.h>
#include <nukes/bounded/mpsc_queue.h>
#include <nukes/bounded/mpmc_queue.h>
#include <nukes/bounded/spsc_queue.h>

#include <atomic>
#include <thread>

#include <ace/core/traits/future.h>
#include <ace/core/runner.h>
#include <ace/core/async.h>


namespace ace::futures {

    /**
     * @brief Channel buffer allocation policy.
     */
    enum class allocation_type {
        e_static,   ///< Fixed-size buffer allocated statically (compile-time size).
        e_on_init,  ///< Fixed-size buffer allocated on channel construction.
        e_dynamic   ///< Fully dynamic buffer (heap-allocating).
    };

    /**
     * @brief Channel access mode — determines producer/consumer topology.
     */
    enum class access_mode {
        e_regular,  ///< Single-threaded usage.
        e_spsc,     ///< Single producer, single consumer.
        e_mpsc,     ///< Many producers, single consumer.
        e_mpmc,     ///< Many producers, many consumers.
    };

namespace detail {
    /**
     * @brief Create an observable, already finished promise for an unbounded send.
     * @details Share one frame type across payloads and topologies. Allocate it
     * before publication so a failed allocation never commits a message.
     */
    inline promise<> delivered() { co_return; }
}

/**
 * @brief Exchange messages through a queue matching the producer and consumer topology.
 *
 * @details Supports async @c pull() (returns awaitable) and non-suspending
 * @c push().  Blocking producers should use @c pending_push() which
 * suspends until a slot is available. Dynamic MPMC consumers and per-channel
 * waiter publication use short channel-local critical sections; unrelated
 * channel instances never contend on a global lock.
 *
 * @warning The channel must outlive all pending operations, including cancellation.
 * @tparam access_mode_v        Producer and consumer topology.
 * @tparam data_t               Storable data type.
 * @tparam data_buffer_size_v   Bounded data buffer size (for static policy).
 * @tparam data_allocation_v    Allocation policy: @c e_dynamic, @c e_static, or @c e_on_init.
 */
template
<
    typename data_t,

    allocation_type data_allocation_v = allocation_type::e_dynamic,

    access_mode access_mode_v = access_mode::e_mpmc,

    size_t data_buffer_size_v = 1ul
>
class channel {

    template <typename storage_entity_t, allocation_type allocation_v, size_t buff_len_v>
    /**
     * @brief Compile-time selection of the storage queue type.
     * @tparam storage_entity_t Element type stored in the queue.
     * @tparam allocation_v     Allocation policy.
     * @tparam buff_len_v       Static buffer size (for @c e_static policy).
     * @return A representative value whose type becomes the storage type.
     */
    static auto consteval define_storage() {
        if constexpr (allocation_v == allocation_type::e_dynamic) {
            if constexpr (access_mode_v == access_mode::e_mpmc)
                return nukes::dynamic::mpmc_queue<storage_entity_t>{};
            if constexpr (access_mode_v == access_mode::e_mpsc or access_mode_v == access_mode::e_spsc)
                return nukes::dynamic::mpsc_queue<storage_entity_t>{};
            if constexpr (access_mode_v == access_mode::e_regular)
                return nukes::dynamic::reg_queue<storage_entity_t>{};
        } else if constexpr (allocation_v == allocation_type::e_static) {
            if constexpr (access_mode_v == access_mode::e_mpmc)
                return nukes::bounded::mpmc_queue<storage_entity_t, buff_len_v>{};
            if constexpr (access_mode_v == access_mode::e_mpsc)
                return nukes::bounded::mpsc_queue<storage_entity_t, buff_len_v>{};
            if constexpr (access_mode_v == access_mode::e_spsc)
                return nukes::bounded::spsc_queue<storage_entity_t, buff_len_v>{};
            if constexpr (access_mode_v == access_mode::e_regular)
                return nukes::bounded::spsc_queue<storage_entity_t, buff_len_v>{};
        } else if constexpr (allocation_v == allocation_type::e_on_init) {
            if constexpr (access_mode_v == access_mode::e_mpmc)
                return nukes::bounded::mpmc_queue<storage_entity_t>{};
            if constexpr (access_mode_v == access_mode::e_mpsc)
                return nukes::bounded::mpsc_queue<storage_entity_t>{};
            if constexpr (access_mode_v == access_mode::e_spsc)
                return nukes::bounded::spsc_queue<storage_entity_t>{};
            if constexpr (access_mode_v == access_mode::e_regular)
                return nukes::bounded::spsc_queue<storage_entity_t>{};
        }
    }

    /**
     * @brief Storage type for the transmitted data.
     * @return Representative value whose type becomes @c data_storage_t.
     */
    static auto consteval define_data_storage() {
        return define_storage<data_t, data_allocation_v, data_buffer_size_v>();
    }

    using data_storage_t = std::decay_t<decltype(define_data_storage())>;

    /// @brief Keep cancellation and wakeup tied to one awaitable without an extra queue allocation.
    struct wait_state {
        core::traits::router_slot<runner_router>* slot {};
        wait_state* prev {};
        wait_state* next {};
        omni_node node {};
        bool linked = false;
        bool notified = false;
        bool producer = false;
        bool allocation_failed = false; ///< Router allocation error deferred to await_resume.
    };
    wait_state* _heads[2] {};
    wait_state* _tails[2] {};

    /// @brief Detach the exact registration under the waiter gate without scanning unrelated peers.
    void unlink(wait_state& state) noexcept {
        const auto side = state.producer ? 1 : 0;
        if (state.prev) state.prev->next = state.next;
        else _heads[side] = state.next;
        if (state.next) state.next->prev = state.prev;
        else _tails[side] = state.prev;
        state.linked = false;
    }

    class push_impl;
    class pull_impl;
    friend pull_impl;

    struct channel_router;
    friend channel_router;

    /**
     * @brief Installs a router while deferring allocation failure to the coroutine.
     * @param state Awaitable-owned registration with its promise slot selected.
     * @return @c false when allocation failed and @c await_resume must throw.
     */
    bool install_router(wait_state& state);

    mutable std::atomic_flag _waiter_gate = ATOMIC_FLAG_INIT; ///< Couples waiter registration with notification.

    /// @brief Serialize the readiness recheck with notification to avoid a lost wakeup.
    void lock_waiters() const noexcept {
        while (_waiter_gate.test_and_set(std::memory_order_acquire))
            std::this_thread::yield();
    }

    /// @brief Publish list edits before any selected coroutine can run again.
    void unlock_waiters() const noexcept {
        _waiter_gate.clear(std::memory_order_release);
    }

    /**
     * @brief Wakes up one waiter, if any.
     */
    void notify(bool producer = false);

    /// @brief Remove one registration under the gate, retaining the router until dequeue.
    omni_node take_waiter(bool producer) noexcept {
        auto* state = _heads[producer ? 1 : 0];
        if (not state) return {};
        state->notified = true;
        unlink(*state);
        return state->node;
    }

    /// @brief Wake at most one task on each newly accessible side of a bounded FIFO.
    void notify_bounded(bool producer) {
        lock_waiters();
        auto primary = take_waiter(producer);
        omni_node secondary {};
        // A delayed earlier reservation can hide another published or freed
        // slot. Check only when someone is actually waiting for that slot.
        if (_heads[producer ? 0 : 1]) {
            if (producer ? not _container.empty() : not _container.full())
                secondary = take_waiter(not producer);
        }
        unlock_waiters();
        if (primary) core::runner::resume_operation(primary);
        if (secondary) core::runner::resume_operation(secondary);
    }

public:

    data_storage_t _container  {}; ///< Payload queue kept separate from producer and consumer registrations.

    /// @brief Start with the selected storage policy and no registered producers or consumers.
    channel() = default;

    /**
     * @brief Preserve the channel convention that a true result means an empty queue.
     * @return @c true when no data is buffered.
     */
    explicit operator bool() const { return empty(); };

    /**
     * @brief Try to publish immediately and wake a reader without suspending the sender.
     * @param data data to push
     * @return False if inner buffer overflowed
     */
    bool push(data_t& data);

    /**
     * @brief Try to publish immediately and wake a reader without suspending the sender.
     * @param data data to push
     * @return False if inner buffer overflowed
     */
    ACE_INLINE bool push(data_t&& data);

    /**
     * @brief Owns the payload while waiting for capacity.
     * @details Failure to allocate a waiting router terminates the operation
     * with failed coroutine status before delivery.
     * @param data Value transferred into the coroutine frame before suspension.
     * @return Eager operation that completes after delivery.
     * @throws std::bad_alloc If the coroutine frame cannot be allocated.
     * @warning The channel must outlive the operation and its cancellation.
     */
    promise<> pending_push(data_t data) requires (data_allocation_v != allocation_type::e_dynamic);

    /**
     * @brief Publish immediately on an unbounded channel.
     * @param data Payload to move into the queue.
     * @return An already completed operation.
     * @throws std::bad_alloc Before delivery if frame or queue allocation fails.
     */
    promise<> pending_push(data_t data) requires (data_allocation_v == allocation_type::e_dynamic) {
        // Allocate the completion before committing. A throw inside a coroutine
        // would be handled by unhandled_exception rather than reaching the caller.
        auto completed = detail::delivered();
        if (not push(std::move(data))) throw std::bad_alloc();
        return completed;
    }

    /**
     * @brief Inspect current occupancy without reserving or removing a message.
     * @return @b True if channel is empty, @b False otherwise
     */
    [[nodiscard]] bool empty() const { return _container.empty(); }

    /**
     * @brief Wait for one message without blocking the runner when the queue is empty.
     * @return Returns instance of future pull object,
     * that can be processed with @b co_await
     */
    ACE_AWAIT_NODISCARD pull_impl pull();

    /**
     * @brief Offer a message when the caller can discard a full-queue result.
     * @param data Data to push
     */
    void operator << (data_t& data) { push(std::forward<data_t&>(data)); }

    /**
     * @brief Offer a message when the caller can discard a full-queue result.
     * @param data Data to push
     */
    void operator << (data_t&& data) { push(std::move(data)); }

    /**
     * @brief Assign the next received message to caller-owned storage.
     * @warning The destination must outlive the returned lazy task.
     * @param data Data to pull
     */
    ACE_AWAIT_NODISCARD task operator >> (data_t& data) { data = co_await pull(); }

    /**
     * @brief Assign the next received message to caller-owned storage.
     * @warning The destination must outlive the returned lazy task.
     * @param data Data to pull
     */
    ACE_AWAIT_NODISCARD task operator >> (data_t&& data) { data = std::move(co_await pull()); }
};

} // namespace ace::futures

// NOTE: The short aliases ace::channel / ace::allocation_type / ace::access_mode
// and the ace::tunnel namespace are only exposed when ace/ace.h (quick-start
// header) was included before this file — its ACE_H guard switches aliases on.
#ifdef ACE_H
namespace ace {
    /// @brief Select when the channel acquires payload storage through the umbrella header.
    using allocation_type = futures::allocation_type;
    /// @brief Select producer and consumer concurrency through the umbrella header.
    using access_mode = futures::access_mode;
    /**
     * @brief Configure storage and concurrency explicitly when the common channel aliases do not fit.
     * @tparam data_t               Storable data type.
     * @tparam data_allocation_v    Allocation policy: @c e_dynamic, @c e_static, or @c e_on_init.
     * @tparam access_mode_v        Producer/consumer topology.
     * @tparam data_buffer_size_v   Bounded data buffer size (for static policy).
     */
    template <typename data_t,
              futures::allocation_type data_allocation_v = futures::allocation_type::e_dynamic,
              futures::access_mode access_mode_v = futures::access_mode::e_mpmc,
              size_t data_buffer_size_v = 1ul>
    using channel = futures::channel<data_t, data_allocation_v, access_mode_v, data_buffer_size_v>;

    /**
     * @brief Channel alias for thread local usage
     */
    template <typename Type, size_t DataBufferSize = 0ul>
    using local = channel<
        Type,
        (DataBufferSize == 0ul) ? allocation_type::e_dynamic : allocation_type::e_static,
        access_mode::e_regular,
        DataBufferSize
    >;

    /**
     * @brief Channel alias for one thread to another thread usage
     */
    template <typename Type, size_t DataBufferSize = 0ul>
    using bridge = channel<
        Type,
        (DataBufferSize == 0ul) ? allocation_type::e_dynamic : allocation_type::e_static,
        access_mode::e_spsc,
        DataBufferSize
    >;

    /**
     * @brief Channel alias for many threads to single thread usage
     */
    template <typename Type, size_t DataBufferSize = 0ul>
    using funnel = channel<
        Type,
        (DataBufferSize == 0ul) ? allocation_type::e_dynamic : allocation_type::e_static,
        access_mode::e_mpsc,
        DataBufferSize
    >;

    /**
     * @brief Channel alias for many to many threads usage
     */
    template <typename Type, size_t DataBufferSize = 0ul>
    using bus = channel<
        Type,
        (DataBufferSize == 0ul) ? allocation_type::e_dynamic : allocation_type::e_static,
        access_mode::e_mpmc,
        DataBufferSize
    >;

}
#endif

//==============================DEFINITIONS==================================

#define ACE_FUTURE_CHANNEL_META                        \
template<                                              \
    typename data_t,                                   \
    ace::futures::allocation_type data_allocation_v,   \
    ace::futures::access_mode access_mode_v,           \
    size_t data_buffer_size_v                          \
>

#define ACE_FUTURE_CHANNEL_SPACE \
ace::futures::channel<data_t, data_allocation_v, access_mode_v, data_buffer_size_v>::

#define ACE_FUTURE_CHANNEL_MEMBER(returnT) \
ACE_FUTURE_CHANNEL_META returnT ACE_FUTURE_CHANNEL_SPACE


ACE_FUTURE_CHANNEL_META
/**
 * @brief Awaitable pull operation — pops data from the channel on await.
 *
 * @details Returns immediately when data is available; otherwise registers
 * the caller in the channel's waiter queue and resumes on the next push.
 */
class ACE_FUTURE_CHANNEL_SPACE pull_impl : public core::traits::busy_future_traits<pull_impl> {

    wait_state _state {};
    bool _done = false;
    data_t _output_data{}; ///< Storage for the pulled value.

public:

    IMPORT_BUSY_FUTURE_ENV(pull_impl)

    /// @brief Default construction is forbidden — queues are required.
    pull_impl() =delete;

    /**
     * @brief Binds the pull to its owning channel and queues.
     * @param owner Owning channel.
     */
    explicit pull_impl(channel* owner)
        : _owner(owner), _container(&owner->_container) {};

    channel* _owner; ///< Owning channel coordinating waiter registration.
    data_storage_t* _container;   ///< Data queue of the owning channel.

    /**
     * @brief Try to consume a value before parking the reader or reinstalling its router.
     * @return True when a value or registration error can be delivered.
     */
    ACE_INLINE bool await_ready() override;

    /**
     * @brief Registers the caller in the waiter queue when no data is available.
     * @param ctx Caller coroutine promise accessor.
     * @return @c true when suspended, @c false when data was available.
     */
    bool await_suspend(auto ctx);

    /**
     * @brief Returns the pulled value.
     * @return The value moved out of the pull storage.
     * @throws std::bad_alloc If registration could not allocate its router.
     */
    auto await_resume() {
        // A named pull can be awaited again, possibly by a different coroutine.
        _done = false;
        _state.notified = false;
        _state.slot = nullptr;
        if (std::exchange(_state.allocation_failed, false)) throw std::bad_alloc{};
        return std::move(_output_data);
    }

};


ACE_FUTURE_CHANNEL_META
/**
 * @brief Addressable registration for a suspended producer or consumer.
 * @details The channel gate protects list membership. A notification transfers
 * the task node out of the list before reattaching it, so cancellation never
 * touches another waiter's task. The owning channel must outlive all operations.
 */
struct ACE_FUTURE_CHANNEL_SPACE channel_router : runner_router {
    channel* _owner;
    wait_state* _state;

    /** @brief Binds a registration stored in the awaiting coroutine frame. */
    channel_router(channel* owner, wait_state* state) : _owner(owner), _state(state) {}

    /** @brief Publishes the task and rechecks readiness under the gate. */
    bool redirect(omni_node node) override {
        auto* owner = _owner;
        auto* state = _state;
        owner->lock_waiters();
        // A notification can race the gap between a failed attempt and
        // registration. Recheck the next FIFO slot while holding the gate.
        bool ready;
        if constexpr (data_allocation_v == allocation_type::e_dynamic)
            ready = not owner->_container.empty();
        else
            ready = state->producer ? not owner->_container.full() : not owner->_container.empty();
        core::runner::retain_operation(node);
        state->notified = ready;
        if (ready) {
            // Keep the router installed through dequeue even if registration
            // lost the race. Cancellation must still detach a borrowed pull.
            owner->unlock_waiters();
            core::runner::resume_operation(node);
            return true;
        }
        state->node = node;
        const auto side = state->producer ? 1 : 0;
        state->prev = owner->_tails[side];
        state->next = nullptr;
        if (state->prev) state->prev->next = state;
        else owner->_heads[side] = state;
        owner->_tails[side] = state;
        state->linked = true;
        owner->unlock_waiters();
        return true;
    }

    /** @brief Removes only this registration and reattaches its task. */
    void cancel() override {
        auto* owner = _owner;
        auto* state = _state;
        omni_node node {};
        owner->lock_waiters();
        state->slot = nullptr;
        const bool forward = std::exchange(state->notified, false);
        const bool producer = state->producer;
        if (state->linked) {
            node = state->node;
            owner->unlink(*state);
        }
        owner->unlock_waiters();
        if (node) [[unlikely]] core::runner::resume_operation(node);
        if (forward) owner->notify(producer);
    }
};

ACE_FUTURE_CHANNEL_MEMBER(bool)
install_router(wait_state& state) {
    try {
        *state.slot = channel_router{this, &state};
        return true;
    } catch (const std::bad_alloc&) {
        // await_ready can be called from the noexcept runner after a lost
        // notification race. Resume the coroutine to deliver the exception.
        state.slot = nullptr;
        state.notified = false;
        state.allocation_failed = true;
        return false;
    }
}

ACE_FUTURE_CHANNEL_MEMBER(void)
notify(bool producer) {
    // A single slot cannot hide a second ready ticket behind a reservation.
    // Its publication or reclamation only changes readiness on one side.
    constexpr bool single_slot = data_allocation_v == allocation_type::e_static and data_buffer_size_v == 1;
    if constexpr (data_allocation_v != allocation_type::e_dynamic and not single_slot) {
        notify_bounded(producer);
        return;
    }
    lock_waiters();
    auto node = take_waiter(producer);
    unlock_waiters();
    if (node) [[unlikely]] core::runner::resume_operation(node);
}

/*
 * @brief Pushes data to the channel (lvalue overload).
 * @param data Data to push.
 * @return @c false if the inner buffer overflowed.
 */
ACE_FUTURE_CHANNEL_MEMBER(bool)
push(data_t& data) {
    if (_container.push(std::forward<data_t>(data))) [[likely]] {
        notify();
        return true;
    }
    return false;
}


/*
 * @brief Pushes data to the channel (rvalue overload).
 * @param data Data to push.
 * @return @c false if the inner buffer overflowed.
 */
ACE_FUTURE_CHANNEL_MEMBER(bool)
push(data_t&& data) {
    if (_container.push(std::forward<data_t>(data))) [[likely]] {
        notify();
        return true;
    }
    return false;
}

ACE_FUTURE_CHANNEL_META
/** @brief Waits for capacity with a frame-owned payload and no scheduler polling. */
class ACE_FUTURE_CHANNEL_SPACE push_impl : public core::traits::busy_future_traits<push_impl> {
    channel* _owner;
    data_t* _data;
    bool _done = false;
    wait_state _state {};
public:
    IMPORT_BUSY_FUTURE_ENV(push_impl)
    /** @brief Binds the payload owned by pending_push. */
    push_impl(channel* owner, data_t* data) : _owner(owner), _data(data) { _state.producer = true; }
    bool await_ready() override {
        if (_state.allocation_failed) return true;
        if (_done) return true;
        // The eager entry already attempted delivery. Retry only after
        // await_suspend has installed a slot for a possible second wait.
        if (not _state.slot) return false;
        _done = _owner->push(std::move(*_data));
        if (not _done) {
            // Reattachment clears the previous router. A failed retry must
            // register again instead of remaining on the runner's polling path.
            if (not *_state.slot) {
                if (not _owner->install_router(_state)) return true;
            }
        }
        return _done;
    }
    bool await_suspend(auto ctx) {
        _state.slot = &ctx.promise()._runner_router;
        return _owner->install_router(_state);
    }
    /**
     * @brief Completes the send or reports failure inside the pending_push coroutine.
     * @throws std::bad_alloc If registration could not allocate its router.
     */
    void await_resume() {
        if (_state.allocation_failed) throw std::bad_alloc{};
    }

};

ACE_FUTURE_CHANNEL_MEMBER(ace::promise<>)
pending_push(data_t data) requires (data_allocation_v != allocation_type::e_dynamic) {
    // Keep a real, observable promise even for immediate delivery. Construct
    // the intrusive waiter only if the queue cannot accept the payload.
    if (push(std::move(data))) co_return;
    co_await push_impl{this, &data};
}

ACE_FUTURE_CHANNEL_META
ACE_FUTURE_CHANNEL_SPACE pull_impl
/**
 * @brief Constructs a pull operation bound to this channel.
 * @return The awaitable pull implementation.
 */
ACE_FUTURE_CHANNEL_SPACE pull() {
    return pull_impl{this};
}


ACE_FUTURE_CHANNEL_MEMBER(bool)
pull_impl::await_ready() {
    if (_state.allocation_failed) return true;
    if (_done) return true;
    if (not _container->pop(_output_data)) {
        if (_state.slot) {
            if (not *_state.slot) {
                if (not _owner->install_router(_state)) return true;
            }
        }
        return false;
    }
    _done = true;
    if constexpr (data_allocation_v != allocation_type::e_dynamic) {
        _owner->notify(true);
    }
    return true;
}

ACE_FUTURE_CHANNEL_MEMBER(bool)
/**
 * @brief Pops data or registers the caller as a waiter.
 * @param ctx Caller coroutine promise accessor.
 * @return @c true when suspended, @c false when data was popped.
 */
pull_impl::await_suspend(auto ctx) {
    _state.slot = &ctx.promise()._runner_router;
    if (not await_ready()) return true;
    return false;
}

#undef ACE_FUTURE_CHANNEL_META
#undef ACE_FUTURE_CHANNEL_SPACE
#endif // ACE_FUTURE_CHANNEL_H
