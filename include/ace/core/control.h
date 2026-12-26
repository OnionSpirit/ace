/**
 * @file control.h
 * @brief Intrusive control block and its external handle for ACE coroutines.
 *
 * @details Every ACE coroutine frame is allocated with a @c control_block
 * immediately *before* the compiler-owned frame memory (see
 * @c promise_traits::operator new).
 * This provides a zero-cost way to attach external observers without an
 * additional heap allocation.
 *
 * ### Reference counting
 *
 * The control block uses one intrusive reference count. Its initial reference
 * belongs to the owning @c async; every @c control_block_handle adds another
 * reference. The allocation is freed only when the final reference is released.
 *
 * ### Lifecycle
 *
 * @code
 * create coroutine           → control_block { _refcount=1, _frame_size=N }
 * async.observe()            → control_block_handle (track → _refcount=2)
 * coroutine reaches terminal state → frame remains owned and observable
 * handle destructs / cancel  → untrack()
 * owning async destructs     → untrack(); final release destroys the frame
 * @endcode
 */
#ifndef ACE_CONTROL_H
#define ACE_CONTROL_H

#include <atomic>
#include <cstddef>
#include <cstring>
#include <utility>

#include "ace/core/traits/routing.h"
#include "ace/core/tools/macro.h"

namespace ace::core {


    /**
     * @brief Lifecycle state of a coroutine promise.
     *
     * @details The runner inspects this value after each call to @c awake() to
     * decide what to do with the coroutine frame next.
     */
    enum promise_lifecycle : uint8_t  {
        e_failed,               ///< Coroutine terminated via unhandled exception.
        e_inited,               ///< Coroutine was just created; runner pool not yet assigned.
        e_executed,             ///< Coroutine is suspended normally (awaiting a future).
        e_executed_with_value,  ///< Coroutine yielded a value and is suspended.
        e_finished,             ///< Coroutine reached @c co_return successfully.
        e_canceled,             ///< Coroutine was canceled and should be dropped.
    };

    /**
     * @brief Intrusive reference-counted prefix for a coroutine frame.
     *
     * @details Allocated immediately before the coroutine frame by
     * @c promise_traits::operator new. Stores the reference count, immutable
     * block-and-frame allocation size, and an
     * optional pointer to the operations shared by a concrete promise type.
     * Each operation receives the prefix so it can resolve the owning frame.
     *
     * Reference-counting methods accept the block address. The
     * @c get_block_from_address helper accepts the coroutine frame address
     * returned by the allocation function and recovers its prefix block.
     */
    struct control_block {

        struct {
            uint32_t          _refcount   : 24 { 1 };                ///< Owner and observer references. Initial value: 1 for the owning coroutine.
            promise_lifecycle _status     : 8  { e_inited };         ///< Current lifecycle state of the coroutine (see @c promise_lifecycle).
            uint32_t          _frame_size : 32 { 0 };                ///< Immutable contiguous block-and-frame allocation size.
        };

        /**
         * @brief Type-erased observer operations, shared by all frames of one promise type.
         * @details The first argument is the live prefix of the observed coroutine.
         * The caller owns a reference except during final destruction. The remaining
         * arguments and results follow @c traits::promise_router_handle.
         */
        struct router_ops {
            void (*destroy)(control_block*) noexcept;
            void (*cancel)(control_block*) noexcept;
            bool (*return_value)(control_block*, void*) noexcept;
            bool (*yield_value)(control_block*, void*) noexcept;
            bool (*has_yield)(control_block*) noexcept;
            bool (*set_yield_waiter)(control_block*, void*) noexcept;
            bool (*cancel_yield)(control_block*) noexcept;
            bool (*redirect)(control_block*, void*) noexcept;
        };
        const router_ops* _operations { nullptr }; ///< Static dispatch table installed when binding the promise.

        /// @brief Recover the compiler frame following this allocation prefix.
        [[nodiscard]] void* frame_address() noexcept {
            return reinterpret_cast<std::byte*>(this) + sizeof(control_block);
        }

        /// @brief Initialize the frame prefix with its owning reference before promise binding.
        control_block() = default;

        /// @brief End prefix lifetime after all frame references have been released.
        ~control_block() = default;

        /**
         * @brief Determine whether frame storage can be returned to its arena.
         * @param v_block  Pointer to the control block.
         * @return @c true if @c _refcount is 0.
         */
        static bool is_untracked(void* v_block);

        /**
         * @brief Pin the frame while another external observer refers to it.
         * @details Called when a new @c control_block_handle is constructed.
         * @param v_block  Pointer to the control block.
         * @return @c true if the block became untracked after the operation
         *         (only possible if @c refcount was already 0).
         */
        static bool track(void* v_block);

        /**
         * @brief Release a frame pin and report whether destruction may proceed.
         * @details Called from @c control_block_handle's destructor or @c cancel().
         * @param v_block  Pointer to the control block.
         * @return @c true if the block became untracked and can be freed.
         */
        static bool untrack(void* v_block);

        /**
         * @brief Convert a coroutine frame address to its prefix @c control_block.
         * @param address  Frame address returned by @c promise_traits::operator new.
         * @return Pointer to the control block.
         */
        static control_block* get_block_from_address(void* address);

    };

    /// @brief Byte size of @c control_block.  Used as an allocation prefix offset.
    inline constexpr std::size_t control_block_size = sizeof(control_block);

    /**
     * @brief Concept that checks whether a promise type carries a @c control_block*.
     * @tparam promise_t  Promise type to inspect.
     */
    template <typename promise_t>
    concept is_controled_promise = requires (promise_t p) {
        { std::remove_reference_t<decltype(p._block)>{} } -> std::same_as<control_block*>;
    };

    /**
     * @brief Copyable external handle to a coroutine's control block.
     *
     * @details Provides safe @c cancel(), @c done(), and @c forward() operations
     * from outside the scheduler — for example from @c ace::futures::async_handle
     * or user code that calls @c async::observe().
     *
     * Copies share the intrusive count with the owning async. The final
     * release destroys the coroutine frame and its control block.
     *
     * @warning <b>Not thread-safe.</b>  Do not share a single handle across threads
     * without external synchronization.
     */
    class control_block_handle {

        control_block* _block { nullptr }; ///< Referenced control block; @c nullptr when idle.

        /**
         * @brief Releases the held reference.
         * @details The last reference dispatches frame destruction through
         * the promise operations. The block is invalid after that call.
         */
        void release() {
            if (control_block::untrack(_block))
                _block->_operations->destroy(_block);
            _block = nullptr;
        }

    public:

        /// @brief Represent an absent observer without pinning a coroutine frame.
        control_block_handle() = default;

        /**
         * @brief Exchange two references without touching either reference count.
         * @param other Handle taking this reference, possibly idle or this handle itself.
         */
        void swap(control_block_handle& other) noexcept {
            std::swap(_block, other._block);
        }

        /**
         * @brief Copy constructor. Increments the intrusive reference count.
         * @param h  Handle to copy.
         */
        control_block_handle(const control_block_handle& h) {
            this->_block = h._block;
            control_block::track(_block);
        }

        /**
         * @brief Copy assignment. Releases the previously held reference and
         *        tracks the new one.
         * @details The compiler-generated copy assignment would just copy the
         *        pointer, silently leaking the old reference and borrowing the
         *        new block without tracking it.
         * @param h  Handle to copy.
         * @return Reference to this handle.
         */
        control_block_handle& operator=(const control_block_handle& h) {
            if (this != &h) {
                release();
                _block = h._block;
                control_block::track(_block);
            }
            return *this;
        }

        /**
         * @brief Construct from a coroutine handle whose promise satisfies
         *        @c is_controled_promise.
         * @tparam promise_t  Promise type (must have @c _block member).
         * @param promise  Coroutine handle to observe.
         */
        template <is_controled_promise promise_t>
        explicit control_block_handle(const std::coroutine_handle<promise_t>& promise) {
            _block = promise.promise()._block;
            control_block::track(_block);
        }

        /// @brief Drop this reference and destroy the frame if it was the last.
        ~control_block_handle() { release(); }

        /**
         * @brief Request cancellation of the associated coroutine.
         * @details Dispatches cancellation through the promise's table, then releases this handle.
         * No-op if the handle is idle or the coroutine has already finished.
         */
        void cancel() {
            if (is_idle() or not _block->_operations or done()) [[unlikely]]
                return;
            _block->_operations->cancel(_block);
            release();
        }

        /// @brief @c true if this handle does not reference any control block.
        [[nodiscard]] bool is_idle() const { return not _block; }

        /**
         * @brief Checks if the associated coroutine has terminated.
         * @details @c true when the status is @c e_failed, @c e_canceled or
         * @c e_finished (i.e. the frame is no longer resumable).
         * @return @c false if @c is_idle(), otherwise the termination state.
         */
        [[nodiscard]] bool done() const {
            if (is_idle()) [[unlikely]] return false;
            return _block->_status == e_failed or
                   _block->_status == e_canceled or
                   _block->_status == e_finished;
        }

        /**
         * @brief Checks if the associated coroutine finished successfully.
         * @return @c true if the status is @c e_finished, @c false otherwise
         *         (including when the handle is idle).
         */
        [[nodiscard]] bool finished() const {
            if (is_idle()) [[unlikely]] return false;
            return _block->_status == e_finished;
        }

        /**
         * @brief Retrieve the completed result through the coroutine rule's observer protocol.
         * @param mem_ptr  Pointer to store the return value.
         * @return True if the coroutine finished and its router supplied a result.
         */
        [[nodiscard]] bool return_value(void* mem_ptr) const {
            if (not finished() or not _block->_operations) [[unlikely]] return false;
            return _block->_operations->return_value(_block, mem_ptr);
        }

        /**
         * @brief Consume an automaton value through its bound observer protocol.
         * @details Only succeeds when coroutine is in e_executed_with_value state.
         * @param mem_ptr  Pointer to store the yielded value.
         * @return @c true if value was captured, @c false if not yielded.
         */
        [[nodiscard]] bool yield_value(void* mem_ptr) const {
            if (not _block or not _block->_operations) [[unlikely]] return false;
            return _block->_operations->yield_value(_block, mem_ptr);
        }

        /**
         * @brief Check if automaton has a yielded value ready.
         * @details Returns @c true when coroutine is in e_executed_with_value state.
         * @return @c true if a yielded value is available.
         */
        [[nodiscard]] bool has_yield() const {
            if (not _block or not _block->_operations) [[unlikely]] return false;
            return _block->_operations->has_yield(_block);
        }

        /**
         * @brief Register the consumer node to wake when the automaton next yields.
         * @param node_ptr  Pointer to the waiter task node.
         * @return @c true if the waiter was accepted by the router.
         */
        bool set_yield_waiter(void* node_ptr) const {
            if (not _block or not _block->_operations) [[unlikely]] return false;
            return _block->_operations->set_yield_waiter(_block, node_ptr);
        }

        /**
         * @brief Cancels a previously registered yield waiter.
         * @details Returns its node to the owning runner for cancellation cleanup,
         * without consuming a yield or canceling the automaton. No effect when
         * the bound automaton has no registered waiter.
         * @return @c true if accepted by the router, @c false if unbound.
         */
        bool cancel_yield() const {
            if (not _block or not _block->_operations) [[unlikely]] return false;
            return _block->_operations->cancel_yield(_block);
        }

        /**
         * @brief Register a waiter async to be notified when the coroutine finishes.
         * @param waiter  Pointer to the @c ace::task async to register.
         * @return @c true if the waiter was accepted by the router.
         */
        bool forward(void* waiter) const {
            if (not _block) [[unlikely]] return false;
            if (done() or not _block->_operations or waiter == nullptr) [[unlikely]]
                return false;
            return _block->_operations->redirect(_block, waiter);
        }
    };


    // NOTE: Checks if there are no watchers or owners at the control block
    inline bool control_block::is_untracked(void* v_block) {
        if (v_block == nullptr) [[unlikely]] return false;
        const auto block = static_cast<control_block*>(v_block);
        return  block->_refcount == 0;
    }

    // NOTE: Attaches spectator to the control block
    inline bool control_block::track(void* v_block) {
        if (v_block == nullptr) [[unlikely]] return false;
        const auto block = static_cast<control_block*>(v_block);
        if (block->_refcount == 0) [[unlikely]] goto end;
        ++block->_refcount;
        end: return is_untracked(block);
    }

    // NOTE: Detaches spectator from the control block
    inline bool control_block::untrack(void* v_block) {
        if (v_block == nullptr) [[unlikely]] return false;
        const auto block = static_cast<control_block*>(v_block);
        if (block->_refcount == 0) [[unlikely]] goto end;
        --block->_refcount;
        end: return is_untracked(block);
    }

    // NOTE: Gets control block pointer from the raw coroutine frame address.
    inline control_block* control_block::get_block_from_address(void* address) {
        return reinterpret_cast<control_block*>(static_cast<uint8_t*>(address) - control_block_size);
    }

} // end namespace ace::core

#endif //ACE_CONTROL_H
