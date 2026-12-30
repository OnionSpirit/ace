/**
 * @file kernelic.h
 * @brief Thread-local @c io_uring controller service and observer interface.
 *
 * @details This header defines the integration layer between ACE and the
 * Linux @c io_uring subsystem:
 *
 *  - <b>@c kernel_observer </b>— polymorphic callback interface invoked when
 *    a completion queue entry (CQE) arrives.  Used as the @c user_data
 *    payload in SQE submissions.
 *  - <b>@c kernel_controller </b>— thread-local service that owns the
 *    @c io_uring ring.  Its @c ping() method dequeues and submits buffered
 *    SQEs, then processes incoming CQEs by calling @c on_result() on the
 *    associated observer.
 *  - <b>@c kernel_entity </b> — deferred SQE storage.  When the submission
 *    queue is full (4096 entries), new operations are buffered in a
 *    thread-local queue and submitted by @c ping() when an SQE becomes free.
 *
 * ### How it fits into ACE
 *
 * @c kernel_controller is a service (background polling service).  The
 * dispatcher calls @c yank_service() periodically, which invokes @c ping().
 * @c ping() submits pending SQEs, drains CQEs, and notifies waiting
 * coroutines via @c kernel_observer::on_result().
 *
 * @see ace::io::query, ace::io::entity, ace::core::traits::service_traits
 */
#ifndef ACE_SERVICES_KERNELIC_H
#define ACE_SERVICES_KERNELIC_H

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <tuple>
#include <type_traits>
#include <utility>
#include <liburing.h>
#include <sys/socket.h>

#include "ace/core/tools/testing_toolkit.h"
#include "ace/core/arena.h"
#include "ace/core/traits/service.h"
#include "ace/core/tools/queue.h"

namespace ace::services {

    /** @brief Debug-only replacement of the calling thread's io_uring initializer. */
    struct kernel_controller_testing
        : core::tools::testing_mixin<kernel_controller_testing> {
        using ring_init_fn = int (*)(unsigned, io_uring*, io_uring_params*);
        using submit_rejection_fn = int (*)(void);
        /**
         * @brief Replaces the calling thread's submission rejection callback.
         * @param callback Callback returning INT_MIN to accept, or a nonpositive
         * submission error to reject before ring initialization; nullptr disables it.
         * @return Previous callback, suitable for scoped restoration.
         * @warning Debug-only, thread-local instrumentation. The callback must not
         * throw and must remain valid until restored on the same thread. It is
         * invoked only for nonnull observers and must not submit recursively.
         */
        static submit_rejection_fn set_submit_rejection_for_testing(submit_rejection_fn callback) noexcept {
            return std::exchange(_submit_rejection_cb, callback);
        }
        /**
         * @brief Replaces the queue initializer for deterministic tests.
         * @warning This test-only hook destroys any successfully initialized
         * current-thread ring and must be called only when no I/O is in flight.
         * Passing @c nullptr restores @c io_uring_queue_init_params().
         * @param initializer Replacement initializer, or @c nullptr to restore liburing.
         */
        static void set_queue_init_for_testing(ring_init_fn initializer) noexcept;

    protected:
        inline static thread_local ring_init_fn _ring_init_cb = io_uring_queue_init_params;
        inline static thread_local submit_rejection_fn _submit_rejection_cb = nullptr;
    };

    /**
     * @brief Polymorphic completion handler for @c io_uring operations.
     *
     * @details An instance of @c kernel_observer is passed as @c user_data
     * in each SQE. @c kernel_controller::ping() calls @c on_result(res) for
     * a kernel completion or a locally canceled deferred request. The
     * observer typically stores the result and re-attaches the waiting coroutine.
     *
     * Derived types include @c io_query (coroutine awaitable) and
     * @c io::outcast::command (fire-and-forget).
     */
    struct kernel_observer {

        kernel_observer() = default;

        explicit kernel_observer(runner_pool_t* identity)
            : _runner_identity(identity) {}

        /**
         * @brief Deliver a completed operation to its result owner.
         * @param res CQE result value
         */
        virtual void on_result(int res) = 0;

        runner_pool_t* _runner_identity = nullptr;
        int _submission_error = 0; ///< Last submit failure, negative errno; no CQE follows rejection.
        bool _on_cancel = false; ///< Legacy flag recording whether a shared-observer cancellation was accepted.
        bool _multishot = false; ///< Retain the observer while multishot completions can still arrive.
        /// @brief One outstanding single-shot zero-copy send per observer.
        /// Keep the observer and immutable payload alive through the release notification.
        int _notification_result = 0;

        virtual ~kernel_observer() = default;

    private:
        friend struct kernel_controller;
        void* _deferred_node = nullptr; ///< Request in the controller's software queue, if any.
    };

    /**
     * @brief Thread-local @c io_uring controller service.
     *
     * @details Each runner thread gets its own @c kernel_controller instance
     * (via @c service_traits with @c e_thread_local).  It:
     *  1. Initialises the @c io_uring ring on construction.
     *  2. Exposes static convenience methods (@c read(), @c write(),
     *     @c send(), @c accept(), etc.) that wrap @c submit().
     *  3. Runs @c ping() from the service polling loop — submits buffered
     *     SQEs, drains CQEs, and calls @c observer->on_result() for each
     *     completion.
     *
     * The submission ring has 4096 entries. When all SQEs are reserved,
     * further operations wait in @c _submission_buffer. The kernel can
     * free SQEs by consuming submissions while those operations are still active.
     */
    struct kernel_controller : core::traits::service_traits<kernel_controller, core::service_spawn_mode::e_thread_local>,
                               kernel_controller_testing::debug_tools {

    private:

        friend class core::traits::service_traits<kernel_controller, core::service_spawn_mode::e_thread_local>;

        friend kernel_controller_testing;

        struct kernel_entity;

        static thread_local io_uring_params _ring_params; ///< io_uring ring parameters.
        static thread_local io_uring _ring;               ///< The io_uring ring itself.
        static thread_local bool _init_attempted;         ///< Whether this thread attempted ring initialization.
        static thread_local int _init_error;              ///< Zero on success, otherwise the negative liburing init error.
        static thread_local std::size_t _queries;         ///< Accepted operations awaiting terminal completion.
        static thread_local core::tools::queue<kernel_entity> _local_completions; ///< Locally canceled deferred operations.

        /**
         * @brief Let the submitting thread process pending completions on kernel entry.
         *
         * Each thread submits only to its own ring, so the kernel can assume a
         * single issuer even when a coroutine migrates between requests.
         * TASKRUN_FLAG lets a nonblocking CQ probe notice outstanding work without
         * new submissions. On EINVAL drop SINGLE_ISSUER first to retain cooperative
         * completions on older kernels, then try the default flags.
         */
        static void initialize() noexcept;

        /// @brief Create the calling thread's ring before accepting I/O.
        kernel_controller();

        /// @brief Release the calling thread's kernel ring resources at service teardown.
        ~kernel_controller();

    public:

        /// @brief Number of entries requested for the submission ring.
        static constexpr unsigned max_entries = 4096;

        /**
         * @brief Reports whether the current thread has a usable @c io_uring ring.
         * @details Creates the thread-local controller on first use without
         * scheduling its polling coroutine. The result is cached for that
         * controller lifetime, so a failed
         * initialization never permits liburing operations on an uninitialized
         * ring.
         * @return @c true when ring initialization succeeded.
         */
        [[nodiscard]] static bool available() noexcept;

        /**
         * @brief Returns the current thread's @c io_uring initialization result.
         * @details Creates the thread-local controller on first use without
         * scheduling its polling coroutine. A zero result means
         * @c available() is @c true; otherwise the return
         * value is the exact negative error from
         * @c io_uring_queue_init_params().
         * @return Zero on success, otherwise a negative @c errno value.
         */
        [[nodiscard]] static int initialization_error() noexcept;

        /**
         * @brief Largest byte count representable by one io_uring SQE.
         *
         * @details liburing stores read/write/send/receive lengths in a
         * 32-bit SQE field.  ACE accepts @c size_t at its public boundaries,
         * but lengths above this value must be rejected before calling
         * liburing so they cannot be silently truncated.
         */
        static constexpr std::size_t max_io_length = std::numeric_limits<unsigned>::max();

        /**
         * @brief Checks whether a length fits in one io_uring SQE.
         * @param length Byte count or iovec count supplied to a kernel wrapper.
         * @return @c true when @p length can be represented without narrowing.
         */
        [[nodiscard]] static constexpr bool is_io_length_supported(const std::size_t length) noexcept {
            return length <= max_io_length;
        }

        /// @brief Overflow buffer for requests submitted while the ring is full.
        static thread_local core::tools::queue<kernel_entity> _submission_buffer;
        /**
         * @brief Service ping — submits pending SQEs and drains CQEs.
         * @return @c true while operations remain in flight.
         */
        static bool ping();

        /**
         * @brief Creates a controller observer for the current runner.
         * @return Pointer to the new observer.
         */
        static auto create_observer() noexcept;

        /**
         * @brief Retain a request until an SQE is available, then deliver its completion.
         * @param [in] io_uring_foo IO function ptr.
         * @param [in] observer pointer to an external object that waits
         * for the operation result of the requested operation.
         * @param [in, out] params IO function params (without sqe).
         * @return true if accepted; false on rejection. Allocation failure sets
         * observer->_submission_error to -ENOMEM; initialization failure preserves
         * the exact negative errno. Rejection publishes no request or callback.
         * @warning IO function params shall be passed without SQE ptr and preparation
         * functions must not throw. Parameter tuples must fit eight uintptr_t words,
         * require no stronger alignment than uintptr_t, and support noexcept
         * construction from parameter lvalues, move construction and destruction.
         * Parameter copying during preparation must not throw. Pointer arguments
         * remain non-owning; their pointees must outlive completion or cancellation.
         * The observer remains caller-owned on rejection.
         *
         * Same order but observer ptr required instead of the SQE ptr:
         *
         * @c io_uring_prep_open(sqe, path, flags, mode) - @b liburing @b interface.
         *
         * @c submit(io_uring_prep_open, observer, path, flags, mode) - @b submit @b interface.
         */
        template <typename foo_t, typename ... Params>
        static bool submit(foo_t io_uring_foo, kernel_observer* observer, Params... params) noexcept;

        /**
         * @brief Registers a set of file descriptors with io_uring for fixed-file
         * operations (IORING_REGISTER_FILES). Once registered, FDs can be
         * referenced by their fixed index (iosqe_fixed_file) bypassing the
         * per-syscall FD table lookup.
         * @param fds array of file descriptors
         * @param nr_fds number of FDs
         * @return 0 on success, negative errno on failure
         */
        static int register_files(const int* fds, unsigned nr_fds) noexcept {
            const int error = initialization_error();
            if (error not_eq 0) return error;
            return io_uring_register_files(&_ring, fds, nr_fds);
        }

        /**
         * @brief Updates a single file descriptor in the registered files set.
         * @param index index in the registered files array
         * @param fd new file descriptor value
         * @return 0 on success, negative errno on failure
         */
        static int register_files_update(unsigned index, int fd) noexcept {
            const int error = initialization_error();
            if (error not_eq 0) return error;
            return io_uring_register_files_update(&_ring, index, &fd, 1);
        }

        /**
         * @brief Unregisters previously registered file descriptors.
         * @return 0 on success, negative errno on failure
         */
        static int unregister_files() noexcept {
            const int error = initialization_error();
            if (error not_eq 0) return error;
            return io_uring_unregister_files(&_ring);
        }

        /// @brief Request a completion without performing I/O.
        static bool nop(kernel_observer* observer) {
            return submit(io_uring_prep_nop, observer);
        }

        /// @brief Create a socket asynchronously and report its descriptor to the observer.
        static bool socket(kernel_observer* observer, const int domain, const int type,
            const int protocol, const unsigned int flags) {
            return submit(io_uring_prep_socket, observer, domain, type, protocol, flags);
        }

        /// @brief Cancel an observer's pending operation and record whether cancellation was accepted.
        static bool cancel(kernel_observer* observer, const int flags) {
            return observer->_on_cancel = submit(io_uring_prep_cancel, observer, observer, flags);
        }

        /**
         * @brief Requests cancellation with a distinct acknowledgement observer.
         * @details A request still in the software queue is removed immediately.
         * The next @c ping() delivers acknowledgement @c 0 followed by the
         * original result @c -ECANCELED, without submitting either operation.
         * For a request assigned an SQE, the kernel completes both operations.
         * @param target Observer identifying one outstanding original request.
         * @param completion Distinct observer for the cancellation acknowledgement.
         * @return Whether cancellation was accepted. A rejected cancellation publishes no acknowledgement.
         * @warning Call on the thread owning the original request's ring. Each
         * observer must remain alive until its own completion, and the
         * acknowledgement must not destroy the original observer while it is pending.
         */
        static bool cancel_transition(kernel_observer* target, kernel_observer* completion);

        /// @brief Cancel operations on a descriptor and record whether cancellation was accepted.
        static bool cancel_fd(kernel_observer* observer, const int fd, const int flags) {
            return observer->_on_cancel = submit(io_uring_prep_cancel_fd, observer, fd, flags);
        }

        /// @brief Open a pathname asynchronously and report its descriptor to the observer.
        static bool open(kernel_observer* observer, const char* path, const int flags, const mode_t mode) {
            return submit(io_uring_prep_open, observer, path, flags, mode);
        }

        /// @brief Close a descriptor asynchronously and report the close result.
        static bool close(kernel_observer* observer, const int fd) noexcept {
            return submit(io_uring_prep_close, observer, fd);
        }

        /// @brief Assign a local socket address through the kernel submission queue.
        static bool bind(kernel_observer* observer, const int fd, const sockaddr *addr, const socklen_t addrlen) {
            return submit(io_uring_prep_bind, observer, fd, addr, addrlen);
        }

        /// @brief Connect a socket to its peer without blocking the runner.
        static bool connect(kernel_observer* observer, const int fd, const sockaddr *addr, const socklen_t addrlen) {
            return submit(io_uring_prep_connect, observer, fd, addr, addrlen);
        }

        /// @brief Enable queued incoming connections on a bound socket.
        static bool listen(kernel_observer* observer, const int fd, const int backlog) {
            return submit(io_uring_prep_listen, observer, fd, backlog);
        }

        /// @brief Accept a queued connection and report its new descriptor.
        static bool accept(kernel_observer* observer, const int fd, sockaddr *addr, socklen_t *addrlen, const int flags) {
            return submit(io_uring_prep_accept, observer, fd, addr, addrlen, flags);
        }

        /// @brief Send borrowed socket bytes asynchronously; reject lengths that do not fit one SQE.
        static bool send(kernel_observer* observer, const int fd, const void *buf, const size_t len, const int flags) {
            return is_io_length_supported(len) and submit(io_uring_prep_send, observer, fd, buf, len, flags);
        }

        /// @brief Send borrowed bytes with zero-copy completion tracking; reject oversized input.
        static bool send_zc(kernel_observer* observer, const int fd, const void *buf, const size_t len,
                            const int flags, const unsigned int zc_flags) {
            return is_io_length_supported(len) and submit(io_uring_prep_send_zc, observer, fd, buf, len, flags, zc_flags);
        }

        /// @brief Send a registered buffer with zero-copy completion tracking; reject oversized input.
        static bool send_zc_fixed(kernel_observer* observer, const int fd, const void *buf, const size_t len,
                            const int flags, const unsigned int zc_flags, const unsigned buf_index) {
            return is_io_length_supported(len) and submit(io_uring_prep_send_zc_fixed, observer, fd, buf, len, flags, zc_flags, buf_index);
        }

        /// @brief Send a datagram to the supplied destination; reject oversized input.
        static bool sendto(kernel_observer* observer, const int fd, const void *buf, const size_t len, const int flags,
            const sockaddr *addr, const socklen_t addrlen) {
            return is_io_length_supported(len) and submit(io_uring_prep_sendto, observer, fd, buf, len, flags, addr, addrlen);
        }

        /**
         * @brief Send discontiguous buffers without assembling a contiguous payload.
         * Ordinary sends release the borrowed segments at send completion.
         * Request @c MSG_ZEROCOPY explicitly to retain them through the kernel
         * release notification, which may arrive well after the peer reads the data.
         * The deprecated buffer-index overload targets pre-registered buffers.
         * @param observer CQE completion handler
         * @param fd socket file descriptor
         * @param msg pointer to msghdr with iovec array
         * @param flags Socket flags, including optional @c MSG_ZEROCOPY.
         * @return True if accepted. On rejection no completion is delivered.
         */
        static bool sendmsg(kernel_observer* observer, const int fd, const msghdr* msg, const int flags) {
            if ((flags & MSG_ZEROCOPY) != 0)
                return submit(io_uring_prep_sendmsg_zc, observer, fd, msg, flags);
            return submit(io_uring_prep_sendmsg, observer, fd, msg, flags);
        }

        [[deprecated("Not supported in liburing yet, may occur shitty bugs")]]
        static bool sendmsg(kernel_observer* observer, const int fd, const msghdr* msg, const int flags, const unsigned buf_index) {
            return submit(io_uring_prep_sendmsg_zc_fixed, observer, fd, msg, flags, buf_index);
        }

        /**
         * @brief Receive into discontiguous buffers while retaining message metadata.
         */
        static bool recvmsg(kernel_observer* observer, const int fd, msghdr* msg, const int flags) {
            return submit(io_uring_prep_recvmsg, observer, fd, msg, flags);
        }

        /// @brief Receive socket bytes into borrowed storage; reject oversized input.
        static bool recv(kernel_observer* observer, const int fd, void *buf, const size_t len, const int flags) {
            return is_io_length_supported(len) and submit(io_uring_prep_recv, observer, fd, buf, len, flags);
        }

        /// @brief Read file bytes at the requested offset; reject oversized input.
        static bool read(kernel_observer* observer, const int fd, void *buf, const size_t nbytes, const uint64_t offset) {
            return is_io_length_supported(nbytes) and submit(io_uring_prep_read, observer, fd, buf, nbytes, offset);
        }

        /// @brief Write file bytes at the requested offset; reject oversized input.
        static bool write(kernel_observer* observer, const int fd, const void *buf, const size_t nbytes, const uint64_t offset) {
            return is_io_length_supported(nbytes) and submit(io_uring_prep_write, observer, fd, buf, nbytes, offset);
        }

        /// @brief Write discontiguous file buffers at the requested offset; reject oversized iovec counts.
        static bool writev(kernel_observer* observer, const int fd, const iovec *vec, const size_t len, const uint64_t offset, const int flags) {
            return is_io_length_supported(len) and submit(io_uring_prep_writev2, observer, fd, vec, len, offset, flags);
        }

        // ── Arena-backed iovec allocation ─────────────────────────────

        /// @brief Keep an iovec and its payload in one arena allocation for deferred I/O.
        static auto iovec_allocate(size_t size) -> iovec* {
            if (size > std::numeric_limits<size_t>::max() - sizeof(iovec))
                throw std::bad_alloc();
            auto* iov = static_cast<iovec*>(core::arena::get_instance().allocate(sizeof(iovec) + size));
            iov->iov_base = reinterpret_cast<std::byte*>(iov) + sizeof(iovec);
            iov->iov_len = size;
            return iov;
        }

        /// @brief Return the combined iovec and payload allocation to its owning arena.
        static auto iovec_deallocate(iovec* iov) noexcept -> void {
            core::arena::get_instance().deallocate(iov, 0);
        }

        /// @brief Reserve contiguous scatter-gather metadata for a deferred I/O request.
        static auto iovec_pool_allocate(size_t len) -> iovec* {
            return core::arena::get_instance().allocate_as<iovec>(len);
        }

        /// @brief Return scatter-gather metadata after the request stops borrowing it.
        static auto iovec_pool_deallocate(iovec* iov, size_t len) noexcept -> void {
            core::arena::get_instance().deallocate_as(iov, len);
        }

    };

    /**
     * @brief Deferred SQE — stores an @c io_uring operation for later submission.
     *
     * @details When the submission queue is full (4096 entries), new operations
     * are buffered as @c kernel_entity objects in the thread-local
     * @c _submission_buffer. Each entity captures the function pointer and a
     * typed tuple in eight uintptr_t words, with compile-time size/alignment and noexcept checks.
     * Entities are move-only: relocation constructs a new typed tuple and destroys
     * the old one. Destruction releases the active tuple exactly once. No SQE is
     * retained; @c apply() reconstructs the call in a slot supplied by the controller.
     */
    struct kernel_controller::kernel_entity {

        /**
         * @brief Captures an io_uring function and its parameters for deferred submission.
         * @tparam io_uring_foo_t Type of the io_uring preparation function.
         * @tparam Args           Parameter types.
         * @param foo      io_uring preparation function pointer.
         * @param observer Completion observer to attach on apply.
         * @param args     Function parameters (without the SQE).
         */
        template <typename io_uring_foo_t, typename ... Args>
        kernel_entity(io_uring_foo_t foo, kernel_observer* observer, Args... args) noexcept;

        /// @brief Transfers the typed tuple, leaving the source without a live tuple.
        kernel_entity(kernel_entity&& other) noexcept;
        kernel_entity(const kernel_entity&) = delete;
        kernel_entity& operator=(const kernel_entity&) = delete;
        kernel_entity& operator=(kernel_entity&&) = delete;

        /// @brief Destroys the stored tuple, if this entity still owns one.
        ~kernel_entity() noexcept {
            if (_destroy) _destroy(_params);
        }

        // NOTE: Polymorphic action handler
        /**
         * @brief Reconstructs and executes the captured io_uring call.
         * @tparam io_uring_foo_t Type of the io_uring preparation function.
         * @tparam Args           Parameter types.
         * @param io_uring_foo  Function pointer (type-erased).
         * @param sqe           Fresh SQE slot.
         * @param params        Stored parameters.
         */
        template <typename io_uring_foo_t, typename ... Args>
        static void action_templ(void* io_uring_foo, io_uring_sqe* sqe, std::byte* params);

        /**
         * @brief Prepares the buffered request in a freshly reserved SQE.
         * @param sqe The available submission slot.
         */
        void apply(io_uring_sqe* sqe);

        ACE_CACHE_LINE(0)

        alignas(uintptr_t) std::byte _params[8 * sizeof(uintptr_t)]; ///< Raw storage for the active tuple.

        ACE_CACHE_LINE(1)

        void (*_action)(void*, io_uring_sqe*, std::byte*) = nullptr; ///< Type-erased action handler.
        kernel_observer* _observer = nullptr;                             ///< Completion observer.
        kernel_observer* _cancel_completion = nullptr;                    ///< Acknowledgement observer for local cancellation.
        void* _io_uring_foo = nullptr;                                    ///< Type-erased io_uring function pointer.
        void (*_move)(std::byte*, std::byte*) noexcept = nullptr; ///< Constructs destination tuple and destroys source.
        void (*_destroy)(std::byte*) noexcept = nullptr; ///< Destroys the active tuple; null after moving.

        /// @brief Thread-local slab pool for kernel entities.
        static thread_local core::tools::slab_mempool<kernel_entity> _kernelic_entity_mempool;
    };

    inline thread_local core::tools::slab_mempool<kernel_controller::kernel_entity> kernel_controller::kernel_entity::_kernelic_entity_mempool {
        core::tools::slab_mempool<kernel_entity>()
    };

    inline thread_local core::tools::queue<kernel_controller::kernel_entity> kernel_controller::_submission_buffer {
        kernel_entity::_kernelic_entity_mempool
    };

    inline thread_local core::tools::queue<kernel_controller::kernel_entity> kernel_controller::_local_completions {
        kernel_entity::_kernelic_entity_mempool
    };

    inline thread_local io_uring_params kernel_controller::_ring_params {};
    inline thread_local io_uring kernel_controller::_ring {};
    inline thread_local bool kernel_controller::_init_attempted {false};
    inline thread_local int kernel_controller::_init_error {-EAGAIN};

    inline thread_local std::size_t kernel_controller::_queries {};

}

#define ACE_SERVICES_KERNEL_CONTROLLER_SPACE \
ace::services::kernel_controller::

#define ACE_SERVICES_KERNEL_CONTROLLER_MEMBER(returnT) \
inline returnT ACE_SERVICES_KERNEL_CONTROLLER_SPACE

#define ACE_SERVICES_KERNEL_ENTITY_SPACE \
ace::services::kernel_controller::kernel_entity::

#define ACE_SERVICES_KERNEL_ENTITY_MEMBER(returnT) \
inline returnT ACE_SERVICES_KERNEL_ENTITY_SPACE

ACE_SERVICES_KERNEL_CONTROLLER_MEMBER()
kernel_controller() {
    initialize();
}

ACE_SERVICES_KERNEL_CONTROLLER_MEMBER(void)
initialize() noexcept {
    if (_init_attempted) return;
    _init_attempted = true;
    const auto setup = []<typename toolkit_t = kernel_controller_testing::debug_tools>(unsigned flags) {
        memset(&_ring_params, 0, sizeof(_ring_params));
        memset(&_ring, 0, sizeof(_ring));
        _ring_params.flags = flags;
        if constexpr (is_debug)
            return toolkit_t::_ring_init_cb(max_entries, &_ring, &_ring_params);
        else
            return io_uring_queue_init_params(max_entries, &_ring, &_ring_params);
    };
    constexpr unsigned cooperative = IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
    _init_error = setup(cooperative | IORING_SETUP_SINGLE_ISSUER);
    if (_init_error == -EINVAL)
        _init_error = setup(cooperative);
    if (_init_error == -EINVAL)
        _init_error = setup(0);
}

ACE_SERVICES_KERNEL_CONTROLLER_MEMBER()
~kernel_controller() {
    if (_init_error == 0)
        io_uring_queue_exit(&_ring);
}

ACE_SERVICES_KERNEL_CONTROLLER_MEMBER(bool)
available() noexcept {
    (void)inspect();
    return _init_error == 0;
}

ACE_SERVICES_KERNEL_CONTROLLER_MEMBER(int)
initialization_error() noexcept {
    (void)inspect();
    return _init_error;
}

inline void ace::services::kernel_controller_testing::set_queue_init_for_testing(ring_init_fn initializer) noexcept {
    if (kernel_controller::_init_error == 0)
        io_uring_queue_exit(&kernel_controller::_ring);
    memset(&kernel_controller::_ring_params, 0, sizeof(kernel_controller::_ring_params));
    memset(&kernel_controller::_ring, 0, sizeof(kernel_controller::_ring));
    kernel_controller::_queries = 0;
    kernel_controller::_init_attempted = false;
    kernel_controller::_init_error = -EAGAIN;
    _ring_init_cb = initializer ? initializer : io_uring_queue_init_params;
    kernel_controller::initialize();
    // The service-only controller owns the ring lifetime even though changing
    // the test initializer must not schedule its polling coroutine.
    (void)kernel_controller::inspect();
}

ACE_SERVICES_KERNEL_CONTROLLER_MEMBER(bool)
cancel_transition(kernel_observer* target, kernel_observer* completion) {
    completion->_runner_identity = target->_runner_identity;
    auto* node = static_cast<core::tools::q_node<kernel_entity>*>(target->_deferred_node);
    if (node and node->owning_queue == &_submission_buffer) {
        _submission_buffer.unlink(node);
        target->_deferred_node = nullptr;
        completion->_submission_error = 0;
        auto& entity = *node->data();
        // Reuse the detached node so local cancellation cannot fail allocating
        // a completion. Release the submitted arguments before notification.
        entity._cancel_completion = completion;
        std::exchange(entity._destroy, nullptr)(entity._params);
        _local_completions.enqueue(std::move(*node));
        return true;
    }
    return submit(io_uring_prep_cancel, completion, target, 0);
}

ACE_SERVICES_KERNEL_CONTROLLER_MEMBER(bool)
ping() {
    if (_init_error not_eq 0) return false;

    while (not _local_completions.empty()) {
        auto entity = _local_completions.dequeue();
        --_queries;
        entity._cancel_completion->on_result(0);
        entity._observer->on_result(-ECANCELED);
    }

    while (not _submission_buffer.empty()) {
        auto* sqe = io_uring_get_sqe(&_ring);
        if (not sqe) break;
        auto&& node = _submission_buffer.pop();
        auto& entity = *node.data();
        if (entity._observer->_deferred_node == &node)
            entity._observer->_deferred_node = nullptr;
        entity.apply(sqe);
        node.destruct();
        kernel_entity::_kernelic_entity_mempool.free(&node);
    }

    if (const unsigned ready = io_uring_sq_ready(&_ring); ready != 0) {
        // When every request is still in the SQ there is no older work to flush.
        // Otherwise let this kernel entry also process pending task work without waiting.
        if (_queries == ready)
            io_uring_submit(&_ring);
        else
            io_uring_submit_and_get_events(&_ring);
    }

    // liburing fills the returned number of entries; unused slots are never read.
    io_uring_cqe* cqe_s[max_entries];
    const auto cqe_count = io_uring_peek_batch_cqe(&_ring, cqe_s, max_entries);
    if (cqe_count != 0) {
        // A later empty poll in this round must not erase the earlier completion.
        if (auto* owner = core::runner::get().as<core::runner>())
            owner->_waiting.io_progress = true;
    }
    for (unsigned i = 0; i < cqe_count; ++i) {
        const auto cqe = cqe_s[i];
        const auto observer = static_cast<kernel_observer*>(io_uring_cqe_get_data(cqe));
        const bool terminal = (cqe->flags & IORING_CQE_F_MORE) == 0;
        const int result = cqe->res;
        const bool notification = (cqe->flags & IORING_CQE_F_NOTIF) != 0;
        io_uring_cqe_seen(&_ring, cqe);
        if (terminal) --_queries;
        if (observer) {
            // Zero-copy sends report the byte count first and release the borrowed
            // buffer in a separate notification. Preserve the byte count while
            // keeping the observer and payload alive until that notification.
            if (not terminal and not observer->_multishot)
                observer->_notification_result = result;
            if (terminal or observer->_multishot)
                observer->on_result(notification ? observer->_notification_result : result);
        }
    }

    return _queries not_eq 0;
}

template <typename foo_t, typename ... Params> bool
ACE_SERVICES_KERNEL_CONTROLLER_SPACE
submit(foo_t io_uring_foo, kernel_observer* observer, Params... params) noexcept {
    if (not observer) return false;
    const int injected_error = []<typename toolkit_t = kernel_controller_testing::debug_tools> {
        if constexpr (is_debug) {
            if (toolkit_t::_submit_rejection_cb)
                return toolkit_t::_submit_rejection_cb();
        }
        return INT_MIN;
    }();
    if (injected_error != INT_MIN) {
        observer->_submission_error = injected_error;
        return false;
    }
    observer->_submission_error = initialization_error();
    if (observer->_submission_error not_eq 0) return false;
    try {
        if (not observer->_runner_identity)
            observer->_runner_identity = core::runner::get().as<runner_pool_t>();
        touch(observer->_runner_identity);
        if (_submission_buffer.empty()) [[likely]] {
            io_uring_sqe* const sqe = io_uring_get_sqe(&_ring);
            if (sqe) [[likely]] {
                ++_queries;
                io_uring_foo(sqe, params...);
                io_uring_sqe_set_data(sqe, observer);
                return true;
            }
        }
        // Preserve arrival order whenever the software queue already has work.
        observer->_deferred_node = _submission_buffer.enqueue(kernel_entity{io_uring_foo, observer, params...});
        ++_queries;
        return true;
    } catch (const std::bad_alloc&) {
        observer->_submission_error = -ENOMEM;
        return false;
    }
}

template <typename io_uring_foo_t, typename ... Args>
ACE_SERVICES_KERNEL_ENTITY_SPACE
kernel_entity(io_uring_foo_t foo, kernel_observer* observer, Args... args) noexcept {
    using tuple_t = std::tuple<Args...>;
    static_assert(sizeof(tuple_t) <= sizeof(_params),
        "kernel deferred parameter tuple exceeds eight uintptr_t words");
    static_assert(alignof(tuple_t) <= alignof(uintptr_t),
        "kernel deferred parameter tuple alignment exceeds uintptr_t alignment");
    static_assert(std::is_nothrow_constructible_v<tuple_t, Args&...>,
        "kernel deferred parameter tuple construction must be noexcept");
    static_assert(std::is_nothrow_move_constructible_v<tuple_t>,
        "kernel deferred parameter tuple move must be noexcept");
    static_assert(std::is_nothrow_destructible_v<tuple_t>,
        "kernel deferred parameter tuple destruction must be noexcept");
    _action = action_templ<io_uring_foo_t, Args...>;
    _observer = observer;
    _io_uring_foo = reinterpret_cast<void*>(foo);
    new (_params) tuple_t(args...);
    _move = [](std::byte* destination, std::byte* source) noexcept {
        auto* tuple = std::launder(reinterpret_cast<tuple_t*>(source));
        new (destination) tuple_t(std::move(*tuple));
        std::destroy_at(tuple);
    };
    _destroy = [](std::byte* storage) noexcept {
        std::destroy_at(std::launder(reinterpret_cast<tuple_t*>(storage)));
    };
}

ACE_SERVICES_KERNEL_ENTITY_MEMBER()
kernel_entity(kernel_entity&& other) noexcept
    : _action(other._action), _observer(other._observer), _cancel_completion(other._cancel_completion),
      _io_uring_foo(other._io_uring_foo),
      _move(other._move), _destroy(std::exchange(other._destroy, nullptr)) {
    if (_destroy) _move(_params, other._params);
    other._observer = nullptr;
}

template <typename io_uring_foo_t, typename ... Args> void
ACE_SERVICES_KERNEL_ENTITY_SPACE
action_templ(void* io_uring_foo, io_uring_sqe* sqe, std::byte* params) {
    auto& tuple = *std::launder(reinterpret_cast<std::tuple<Args...>*>(params));
    io_uring_foo_t foo { reinterpret_cast<io_uring_foo_t>(io_uring_foo) };
    [&]<std::size_t ... index_v>(std::index_sequence<index_v...>) {
        foo(sqe, std::get<index_v>(tuple)...);
    }(std::make_index_sequence<sizeof...(Args)>{});
}

ACE_SERVICES_KERNEL_ENTITY_MEMBER(void)
apply(io_uring_sqe* sqe) {
    _action(_io_uring_foo, sqe, _params);
    io_uring_sqe_set_data(sqe, _observer);
}

#undef ACE_SERVICES_KERNEL_CONTROLLER_SPACE
#undef ACE_SERVICES_KERNEL_CONTROLLER_MEMBER
#undef ACE_SERVICES_KERNEL_ENTITY_SPACE
#undef ACE_SERVICES_KERNEL_ENTITY_MEMBER
#endif //ACE_SERVICES_KERNELIC_H
