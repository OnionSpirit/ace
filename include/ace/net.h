/**
 * @file net.h
 * @brief Asynchronous network I/O — sockets, listeners, and connections built
 *        on top of @c io_uring via the ACE I/O framework.
 *
 * @details This header provides a type-safe, RAII-based networking stack
 * where each socket lifecycle stage is represented by a distinct type.  The
 * state machine prevents misuse at compile time (e.g., you cannot @c send()
 * on a socket that hasn't been connected).
 *
 * ### Entity state machine
 *
 * @htmlonly
 * <div class="mermaid">
 * graph LR
 *     Socket --> Mapping["socket_entity"]
 *     Mapping -->|bind| Stream["stream_mode_entity"]
 *     Mapping -->|bind| Interface["net_interface"]
 *     Mapping -->|connect| Connection
 *     Stream -->|listen| Listener["listener_entity"]
 *     Stream -->|connect| Connection
 *     Listener -->|accept| Connection
 * </div>
 * @endhtmlonly
 *
 * ### Key types (from creation to data transfer)
 *
 * | Type | Role |
 * |---|---|
 * | @c socket<domain,type,proto> | Creates a raw socket — awaitable, produces @c socket_entity |
 * | @c socket_entity<domain,type> | Ready for @c bind() or @c connect() |
 * | @c stream_mode_entity<domain,type> | After @c bind() (@b SOCK_STREAM) — choose @c listen() or @c connect() |
 * | @c listener_entity<domain> | Listening — produces connections via @c accept() |
 * | @c transport_entity<domain,e_indirect> | Bound but not connected (@b SOCK_DGRAM) — supports @c sendto()/@c recv() |
 * | @c transport_entity<domain,e_connected> | Connected — supports @c send()/@c recv() |
 * | @c connection_link | Higher-level @c io::link for connected sockets (@c write/@c read) |
 *
 * ### Convenience aliases
 *
 * | Alias | Expansion |
 * |---|---|
 * | @c socket_tcp | @c socket<AF_INET, SOCK_STREAM, IPPROTO_TCP> |
 * | @c socket_udp | @c socket<AF_INET, SOCK_DGRAM, IPPROTO_UDP> |
 * | @c listener | @c listener_entity<AF_INET> |
 * | @c net_interface | @c transport_entity<AF_INET, e_indirect> |
 * | @c connection | @c transport_entity<AF_INET, e_connected> |
 *
 * @see ace::io::entity, ace::io::link, ace::services::kernel_controller
 */
#ifndef ACE_NET_H
#define ACE_NET_H


#include <algorithm>
#include <array>
#include <optional>
#include <cstring>
#include <vector>
#include <string>
#include <arpa/inet.h>
#include <netinet/in.h>

#include <ace/io.h>

namespace ace::net {


// ================================- META -================================


    namespace detail {

        /// @brief Select family-sized metadata so IPv6 addresses are not truncated.
        template <int domain_v>
        using address_type = std::conditional_t<domain_v == AF_INET6, sockaddr_in6,
            std::conditional_t<domain_v == AF_INET, sockaddr_in, sockaddr_storage>>;

        /**
         * @brief Convert host-order IPv4 values for kernel socket operations.
         * @param address IPv4 address in host byte order.
         * @param port Port in host byte order.
         * @return Socket address with network-order address and port.
         */
        inline sockaddr_in ipv4_address(in_addr_t address, uint16_t port) noexcept {
            sockaddr_in result{};
            result.sin_family = AF_INET;
            result.sin_port = htons(port);
            result.sin_addr.s_addr = htonl(address);
            return result;
        }

        /**
         * @brief Validate a bounded numeric address without reading past its string view.
         * @tparam domain_v IPv4 or IPv6 address family.
         * @param text Numeric address; embedded NUL bytes are rejected.
         * @param port Port in host byte order.
         * @return Family-sized address, or an empty result for malformed input.
         */
        template <int domain_v>
        auto parse_address(std::string_view text, uint16_t port) noexcept
            -> std::optional<address_type<domain_v>> {
            constexpr auto capacity = domain_v == AF_INET6 ? INET6_ADDRSTRLEN : INET_ADDRSTRLEN;
            if (text.empty() or text.size() >= capacity or text.find('\0') != text.npos)
                return std::nullopt;
            std::array<char, capacity> terminated{};
            std::memcpy(terminated.data(), text.data(), text.size());

            address_type<domain_v> address{};
            if constexpr (domain_v == AF_INET6) {
                address.sin6_family = AF_INET6;
                address.sin6_port = htons(port);
                if (inet_pton(AF_INET6, terminated.data(), &address.sin6_addr) == 1)
                    return address;
            } else {
                address.sin_family = AF_INET;
                address.sin_port = htons(port);
                if (inet_pton(AF_INET, terminated.data(), &address.sin_addr) == 1)
                    return address;
            }
            return std::nullopt;
        }

        /// @brief Keeps raw address bytes valid until a bind or connect completes.
        struct transition_address {
            sockaddr_storage storage{}; ///< Owned bytes, independent of the source entity.
            socklen_t length = 0; ///< Original length, retained to reject oversized input.
            bool present = false; ///< Preserves a null address instead of fabricating one.

            /// @brief Represent an omitted address without borrowing caller storage.
            transition_address() = default;
            /**
             * @brief Preserve an address for deferred submission without borrowing it.
             * @param address Bytes to copy, or nullptr to preserve a null address.
             * @param size Address length; oversized input is retained as invalid.
             */
            transition_address(const sockaddr* address, socklen_t size)
                : length(size), present(address != nullptr) {
                if (present and size <= sizeof(storage) and size != 0)
                    std::memcpy(&storage, address, size);
            }

            /// @brief Reject lengths that cannot fit in the owned submission storage.
            [[nodiscard]] bool valid() const noexcept { return length <= sizeof(storage); }
            /// @brief Expose stable submission bytes, preserving an omitted address.
            [[nodiscard]] const sockaddr* data() const noexcept {
                return present ? reinterpret_cast<const sockaddr*>(&storage) : nullptr;
            }

            /**
             * @brief Copy the stored address prefix and zero any missing metadata bytes.
             * @tparam address_t Family-specific socket address structure.
             * @return Value copy independent of the query lifetime.
             */
            template <typename address_t>
            [[nodiscard]] address_t as() const noexcept {
                address_t result{};
                if (present)
                    std::memcpy(&result, &storage, std::min<std::size_t>(length, sizeof(result)));
                return result;
            }
        };

    }

    /**
     * @brief Traits class for io net entity definition
     * @tparam derived_t Derived net entity
     * @tparam domain_v Socket address family.
     */
    template <typename derived_t, int domain_v = AF_INET>
    struct net_entity : io::entity<derived_t> {

        using address_t = detail::address_type<domain_v>; ///< Address metadata type.
        mutable address_t _self_sin {};  ///< Local address supplied at bind.
        mutable address_t _peer_sin {};  ///< Remote address supplied at connect or returned by accept.

        /** @brief Create an invalid socket entity without taking descriptor ownership. */
        net_entity() = default;

        /**
         * @brief Move constructor that transfers sole FD ownership and addresses.
         * @param io Source entity; its FD ownership is invalidated by the base move.
         */
        net_entity(net_entity&& io) noexcept
            : io::entity<derived_t>(std::move(io))
            , _self_sin(io._self_sin)
            , _peer_sin(io._peer_sin) {}

        /** @brief Adopt the descriptor and closed state supplied by an entity transition. */
        net_entity(int fd, bool is_closed) {
            io::entity<derived_t>::_fd = fd;
            io::entity<derived_t>::_is_closed = is_closed;
        }

        /** @brief Adopt descriptor ownership and retain endpoint metadata for later transitions. */
        net_entity(int fd, bool is_closed, const address_t self_sin, const address_t peer_sin) {
            io::entity<derived_t>::_fd = fd;
            io::entity<derived_t>::_is_closed = is_closed;
            _self_sin = self_sin;
            _peer_sin = peer_sin;
        }

        /**
         * @brief Move assignment that releases the current FD, then transfers
         *        sole FD ownership and addresses.
         * @details Delegates FD ownership and self-move handling to @c io::entity.
         * @param io Source entity; its FD ownership is invalidated unless this is
         *           a self-move.
         * @return This entity.
         */
        net_entity& operator =(net_entity&& io) noexcept {
            io::entity<derived_t>::operator=(std::move(io));
            _self_sin = io._self_sin;
            _peer_sin = io._peer_sin;
            return *this;
        }

    };

// NOTE: Importing names and base typename
/** @brief Imports the @c net_entity environment: base aliases, peer and self addresses. */
#define IMPORT_IO_NET_ENTITY_ENV(class)                                         \
    IMPORT_IO_ENTITY_ENV(class)                                                 \
    using io_net_entity_t = net_entity<class, domain_v>;                         \
    using io_net_entity_t::_peer_sin;                                           \
    using io_net_entity_t::_self_sin;

// NOTE: Importing basic constructors
/** @brief Imports the @c net_entity base constructors. */
#define IMPORT_IO_NET_ENTITY_FABRICATION using io_net_entity_t::io_net_entity_t;

    /** @brief Require endpoint metadata so entity transitions can preserve socket addresses. */
    template <typename io_net_entity_t>
    concept is_net_entity = requires(io_net_entity_t entity) {
        entity._self_sin;
        entity._peer_sin;
    };

    /**
     * @brief Base class for net entity casters
     * @tparam io_net_entity_t Net entity type
     */
    template <is_net_entity io_net_entity_t>
    struct net_entity_caster {

        /**
         * @brief Fabricates a net entity from a raw fd and a source entity's addresses.
         * @tparam net_entity_t  Source net entity type.
         * @param fd        File descriptor of the new entity.
         * @param is_closed Whether the descriptor is closed.
         * @param entity    Source entity whose addresses are copied.
         */
        template <is_net_entity net_entity_t>
        static auto from_entity(int fd, bool is_closed, net_entity_t&& entity) {
            return io_net_entity_t { fd, is_closed, entity._self_sin, entity._peer_sin };
        }
    };

    /** @brief @c true when the domain is an IPv4/IPv6 inet family. */
    template <int domain_v>
    static inline constexpr bool is_inet_domain = domain_v == AF_INET or domain_v == AF_INET6 or domain_v == PF_INET or domain_v == PF_INET6;

    /** @brief @c true when the socket type is @c SOCK_STREAM. */
    template <int type_v>
    static inline constexpr bool is_stream_type = type_v == SOCK_STREAM;

    /**
     * @brief Ordered state of a network transport entity.
     */
    enum transport_entity_state {
        e_indirect = 0,  ///< Not connected (datagram interface) — sendto/recv mode.
        e_connected = 1  ///< Connected — send/recv mode.
    };

    /**
     * @brief Awaitable query for connecting a socket to a remote address.
     * @tparam entity_t  The source entity type (consumed on query construction).
     * @tparam domain_v  Address family (AF_INET, AF_INET6, etc.).
     */
    template <typename, int>
    struct connect_query;

    /**
     * @brief Awaitable query for sending data over a connected socket.
     */
    struct send_query;

    /**
     * @brief Awaitable query for receiving data into a caller-owned buffer.
     */
    struct recv_query;


// ================================- DECLARATIONS -================================


    /**
     * @brief @c io::link implementation for connected sockets.
     *
     * @details Implements @c output_action() via async @c sendmsg() (with
     * fallback to blocking @c ::sendmsg() when no runner or command slot is available)
     * and @c input_action() via the
     * cancelable @c io_uring receive query.
     */
    struct connection_link;

    /**
     * @brief An @c io::entity class to represent connection socket
     *
     * Turns out from the @c stream_mode_entity, @c socket_entity
     * or @c transport_entity as a result of processing its member
     * @c connect(...), or from @c listener.accept(...) via @c co_await,
     * producing the @c e_connected state.
     */
    template <int domain_v, transport_entity_state connection_state_v = e_indirect>
    struct transport_entity;

    /**
     * @brief An @c io::entity class to represent listen socket
     *
     * Turns out from the @c stream_mode_entity as a result of processing its member @c listen()
     * via @c co_await
     */
    template <int domain_v>
    struct listener_entity;

    /**
     * @brief An @c io::entity class to represent socket mode selection [ @b Listener | @b Connection ]
     *
     * Turns out from the @c socket_entity only for the @b SOCK_STREAM socket type
     * as a result of processing its member @c bind(...) via @c co_await
     */
    template <int domain_v, int type_v>
    struct stream_mode_entity;

    /**
     * @brief An @c io::entity class to represent waiting for @b binding or @b pending @b connection state
     *
     * Turns out from @c socket as a result of processing it via @c co_await
     */
    template <int domain_v, int type_v>
    struct socket_entity;

    /**
     * @brief An @b io::entity for socket creation. Also, supports aliasing
     * @tparam domain_v Communication domain
     * @tparam type_v Communication semantics
     * @tparam protocol_v Particular socket protocol
     */
    template <int domain_v, int type_v, int protocol_v>
    struct socket;


// ================================- ALIASES -================================


    typedef listener_entity<2> listener;                        ///< IPv4 listening socket alias.

    typedef transport_entity<2, e_indirect> net_interface;      ///< IPv4 datagram interface alias.
    typedef transport_entity<2, e_connected> connection;        ///< IPv4 connected socket alias.

    using socket_raw      = socket<AF_INET , SOCK_RAW   , IPPROTO_RAW>;  ///< Raw IPv4 socket alias.
    using socket_raw_v6   = socket<AF_INET6, SOCK_RAW   , IPPROTO_RAW>;  ///< Raw IPv6 socket alias.
    using socket_tcp      = socket<AF_INET , SOCK_STREAM, IPPROTO_TCP>;  ///< TCP IPv4 socket alias.
    using socket_tcp_v6   = socket<AF_INET6, SOCK_STREAM, IPPROTO_TCP>;  ///< TCP IPv6 socket alias.
    using socket_udp      = socket<AF_INET , SOCK_DGRAM , IPPROTO_UDP>;  ///< UDP IPv4 socket alias.
    using socket_udp_v6   = socket<AF_INET6, SOCK_DGRAM , IPPROTO_UDP>;  ///< UDP IPv6 socket alias.

}

    /**
     * @brief Owns the source socket and peer address until a connect completes.
     * @tparam entity_t Source entity type.
     * @tparam domain_v Address family.
     */
    template <typename entity_t, int domain_v>
    struct ace::net::connect_query : io::detail::transition_query<connect_query<entity_t, domain_v>> {

        using base_t = io::detail::transition_query<connect_query>;
        using io_transport_entity_t = transport_entity<domain_v, e_connected>;
        using address_t = detail::address_type<domain_v>;

        /**
         * @brief Copies the address and takes the source FD.
         * @param entity Source socket.
         * @param addr Address readable for @p addrlen bytes at construction.
         * @param addrlen Length of the address.
         */
        explicit connect_query(entity_t&& entity, const sockaddr* addr, socklen_t addrlen)
            : base_t(entity._fd), _address(addr, addrlen), _local(entity._self_sin) {
            if (_address.valid())
                _descriptor.take(entity);
            else
                this->fail_before_submission(EINVAL);
        }

        /// @brief Completes with EINVAL without consuming a socket.
        explicit connect_query() : base_t(0) { this->fail_before_submission(EINVAL); }

        /// @brief Submits the connect operation using the owned address.
        bool setup_query(services::kernel_observer* kwp) const {
            return services::kernel_controller::connect(kwp, this->_fd, _address.data(), _address.length);
        }

        /// @brief Transfers the connected FD on success or closes it and reports the error.
        [[nodiscard]] io_transport_entity_t await_resume() {
            if (this->_res >= 0)
                return {_descriptor.release(), false, _local, _address.template as<address_t>()};
            _descriptor.reset();
            return {this->_res, true};
        }

    private:
        detail::transition_address _address; ///< Peer address kept until connect completes.
        address_t _local{}; ///< Local metadata transferred to the connected entity.
        io::detail::transition_descriptor _descriptor; ///< Closes the source FD unless the result claims it.
    };

    /**
     * @brief Awaitable that sends data on a connected transport entity.
     *
     * @details @c co_await resolves to the number of bytes sent.  A length
     * above @c kernel_controller::max_io_length completes without submission
     * and returns @c -EOVERFLOW.
     */
    struct ace::net::send_query : io::query<send_query> {

        IMPORT_IO_QUERY_ENV(send_query);

        /** @brief Deleted: a send query requires a fd and a buffer. */
        send_query() = delete;

        /**
         * @brief Borrow outgoing bytes until the connected send completes.
         * @param fd     Socket descriptor.
         * @param buf    Data buffer to send.
         * @param len    Buffer length.
         * @param flags  Send flags (default 0).
         */
        explicit send_query(const int fd, const void *buf, const size_t len, const int flags = 0)
            : send_query(fd, buf, len, flags, services::kernel_controller::is_io_length_supported(len)) {}

        /** @brief Submits the send operation to the kernel controller. */
        bool setup_query(services::kernel_observer* kwp) const {
            return _res != -EOVERFLOW and services::kernel_controller::send(kwp, _fd, _buf, _len, _flags);
        }

        /** @brief Returns the number of bytes sent (or a negative error code). */
        [[nodiscard]] int await_resume() const { return _res; }

        const void *_buf;   ///< Data buffer to send.
        const size_t _len;  ///< Buffer length.
        const int _flags;   ///< Send flags.

    private:

        /// @brief Constructs a query using the result of typed or raw byte-length validation.
        explicit send_query(const int fd, const void *buf, const size_t len, const int flags, const bool length_supported)
            : io_query_t(fd)
            , _buf(buf)
            , _len(len)
            , _flags(flags) {
            if (not length_supported)
                fail_before_submission(EOVERFLOW);
        }

        template <int, transport_entity_state>
        friend struct transport_entity;
    };


    /**
     * @brief Awaitable query for receiving data.
     *
     * @details A length above @c kernel_controller::max_io_length completes
     * without submission and returns @c -EOVERFLOW from @c await_resume().
     * The destination must remain writable and alive until completion or
     * cancellation.
     */
    struct ace::net::recv_query : io::query<recv_query> {

        IMPORT_IO_QUERY_ENV(recv_query)

        /** @brief Deleted: a recv query requires a fd and a buffer. */
        recv_query() = delete;

        /**
         * @brief Borrow writable storage until the receive completes.
         * @param fd Socket descriptor.
         * @param buf Destination buffer.
         * @param len Writable buffer size in bytes.
         * @param flags Receive flags (default 0).
         */
        explicit recv_query(const int fd, void *buf, const size_t len, const int flags = 0)
            : recv_query(fd, buf, len, flags, services::kernel_controller::is_io_length_supported(len)) {}

        /** @brief Submits the receive operation to the kernel controller. */
        bool setup_query(services::kernel_observer* kwp) const {
            return _res != -EOVERFLOW and services::kernel_controller::recv(kwp, _fd, _buf, _len, _flags);
        }

        /** @brief Returns the number of bytes received or a negative errno. */
        [[nodiscard]] int await_resume() const { return _res; }

        void *_buf;          ///< Destination buffer.
        const size_t _len;   ///< Writable buffer size in bytes.
        const int _flags;    ///< Receive flags.

    private:

        /// @brief Constructs a query using the result of typed or raw byte-length validation.
        explicit recv_query(const int fd, void *buf, const size_t len, const int flags, const bool length_supported)
            : io_query_t(fd)
            , _buf(buf)
            , _len(len)
            , _flags(flags) {
            if (not length_supported)
                fail_before_submission(EOVERFLOW);
        }

        template <int, transport_entity_state>
        friend struct transport_entity;
    };


    /**
     * @brief High-level connection wrapper over @c io::link.
     *
     * @details Fire-and-forget @c write()/@c writeln() via scatter-gather
     * @c sendmsg; cancelable io_uring receives for @c read()/@c read_buf().
     */
    struct ace::net::connection_link : io::link {

        IMPORT_IO_LINK_ENV(connection_link);
        IMPORT_IO_LINK_FABRICATION;

    protected:

        /**
         * @brief Asynchronously writes a buffer to the socket via @c sendmsg.
         * @details Uses blocking @c ::sendmsg only when no runner context or
         * command slot is available. A rejected submission releases the command
         * and reports the initialization error, @c -ENOMEM, or @c -EIO when no error
         * was supplied, through @c io::outcast::fail_cb_handler.
         * Metadata is assembled before command ownership is acquired.
         * Errors are reported as negative errno values.
         * @param buff  Scatter-gather buffer to send.
         * @throws std::bad_alloc If scatter-gather metadata cannot be allocated.
         */
        void output_action(io::buffer&& buff) override {
            // NOTE: Trying to get current runner.
            // NOTE: Doing it manually for cases when classic 'runner::run()' is unused
            // Assemble before capturing a command so allocation failure retains ownership.
            buff.assemble();
            auto* runner_identity = core::runner::get().as<runner_pool_t>();
            // NOTE: Pushing data to slot, and setting identity for kernelic
            if (io::outcast::command* cmd {}; runner_identity and io::outcast::_command_pool.capture(cmd)) [[likely]]
            {
                cmd->_runner_identity = runner_identity;
                cmd->_buffer = std::move(buff);
                cmd->_description = "net::connection_link lazy-send";
                const auto* assembled = cmd->_buffer.assemble();
                if (services::kernel_controller::sendmsg(cmd, _fd, assembled, 0))
                    return;
                const int error = cmd->_submission_error;
                // Rejection never publishes a CQE. Normalize a missing errno
                // while releasing the command and its payload exactly once.
                cmd->on_result(error not_eq 0 ? error : -EIO);
                return;
            }
            // NOTE: If can not get slot or identity not found -> using busy behavior
            const auto* assembled = buff.assemble();
            if (::sendmsg(_fd, assembled, 0) < 0 and io::outcast::fail_cb_handler)
                io::outcast::fail_cb_handler(-errno, "net::connection_link busy-send");
        };

        /**
         * @brief Asynchronously reads data from the socket.
         * @param buff  Destination buffer.
         * @param len   Buffer length.
         * @return Number of bytes read or a negative errno value.
         * @warning @p buff must remain alive until completion or cancellation.
         */
        promise<int> input_action(void *buff, std::size_t len) override {
            co_return co_await recv_query {_fd, buff, len, 0};
        }

    public:

        /** @brief Create an empty connection link for later assignment. */
        connection_link() = default;

    };


// ================================- CASTERS -================================


    /**
     * @brief @c transport_entity caster specialization for fabricating it from another net entities
     */
    template<int domain_v, ace::net::transport_entity_state connection_state_v>
    struct ace::io::caster<ace::net::transport_entity<domain_v, connection_state_v>>
        : net::net_entity_caster<net::transport_entity<domain_v, connection_state_v>> {
        using net::net_entity_caster<net::transport_entity<domain_v, connection_state_v>>::from_entity;

        /**
         * @brief Fabricates a @c connection_link from a connected entity.
         * @param fd        File descriptor of the connection.
         * @param is_closed Whether the descriptor is closed.
         * @param entity    Source entity carrying the addresses.
         */
        template <net::is_net_entity net_entity_t>
        static auto as_link(const int fd, const bool is_closed, net_entity_t&& entity)
        requires (connection_state_v == net::e_connected) {
            return net::connection_link { fd, is_closed, std::forward<net_entity_t>(entity) };
        }
    };


    /**
     * @brief @c listener_entity caster specialization for fabricating it from another net entities
     */
    template<int domain_v>
    struct ace::io::caster<ace::net::listener_entity<domain_v>>
        : net::net_entity_caster<net::listener_entity<domain_v>> {
        using net::net_entity_caster<net::listener_entity<domain_v>>::from_entity;
    };


    /**
     * @brief @c stream_mode_entity caster specialization for fabricating it from another net entities
     */
    template<int domain_v, int type_v>
    struct ace::io::caster<ace::net::stream_mode_entity<domain_v, type_v>>
        : net::net_entity_caster<net::stream_mode_entity<domain_v, type_v>> {
        using net::net_entity_caster<net::stream_mode_entity<domain_v, type_v>>::from_entity;
    };


    /**
     * @brief @c socket_entity caster specialization for fabricating it from another net entities
     */
    template<int domain_v, int type_v>
    struct ace::io::caster<ace::net::socket_entity<domain_v, type_v>>
        : net::net_entity_caster<net::socket_entity<domain_v, type_v>> {
        using net::net_entity_caster<net::socket_entity<domain_v, type_v>>::from_entity;
    };


// ================================- DEFINITIONS -================================


    template <int domain_v, ace::net::transport_entity_state connection_state_v>
    struct ace::net::transport_entity : net_entity<transport_entity<domain_v, connection_state_v>, domain_v> {

        IMPORT_IO_NET_ENTITY_ENV(transport_entity)
        IMPORT_IO_NET_ENTITY_FABRICATION

        /** @brief Create an invalid transport without an owned socket. */
        transport_entity() = default;

        /// @brief Query type used to connect this entity to a peer.
        using connect_query_t = connect_query<transport_entity, domain_v>;
        friend connect_query_t;

    private:
        /**
         * @brief Constructs a query using the full byte length of a typed range.
         * @tparam query_t Resulting network query type.
         * @tparam data_t Element type.
         * @tparam args_t Types of the remaining query arguments.
         * @param data Source or destination storage for @p count elements.
         * @param count Number of elements.
         * @param args Flags and any destination address arguments.
         * @return Query completing with @c -EOVERFLOW if the byte count cannot fit one SQE.
         */
        template <typename query_t, typename data_t, typename... args_t>
        [[nodiscard]] query_t make_typed_query(data_t* data, const std::size_t count, args_t... args) const {
            const bool supported = io::detail::is_byte_count_supported<data_t>(
                count, services::kernel_controller::max_io_length);
            return query_t{_fd, data, supported ? count * sizeof(data_t) : 0, args..., supported};
        }

    public:

        /**
         * @brief Awaitable query for sending a datagram to a specific address.
         * @details A length above @c kernel_controller::max_io_length
         * completes without submission and returns @c -EOVERFLOW.
         */
        struct sendto_query : io::query<sendto_query> {

            IMPORT_IO_QUERY_ENV(sendto_query);

            /** @brief Deleted: a sendto query requires a fd, a buffer and an address. */
            sendto_query() = delete;

            /**
             * @brief Borrow outgoing bytes and their destination until datagram send completes.
             * @param fd       Socket descriptor.
             * @param buf      Data buffer to send.
             * @param len      Buffer length.
             * @param flags    Send flags.
             * @param addr     Destination address.
             * @param addrlen  Length of @p addr.
             */
            explicit sendto_query(const int fd, const void *buf, const size_t len, const int flags,
                const sockaddr *addr, const socklen_t addrlen)
                : sendto_query(fd, buf, len, flags, addr, addrlen, services::kernel_controller::is_io_length_supported(len)) {}

            /** @brief Submits the sendto operation to the kernel controller. */
            bool setup_query(services::kernel_observer* kwp) const {
                return this->_res != -EOVERFLOW and services::kernel_controller::sendto(kwp, _fd, _buf, _len, _flags, _addr, _addrlen);
            }

            /** @brief Returns the number of bytes sent (or a negative error code). */
            [[nodiscard]] int await_resume() const { return _res; }

            const void *_buf;      ///< Data buffer to send.
            const size_t _len;     ///< Buffer length.
            const int _flags;      ///< Send flags.
            const sockaddr* _addr; ///< Destination address.
            const socklen_t _addrlen; ///< Length of @c _addr.

        private:

            /// @brief Constructs a query using the result of typed or raw byte-length validation.
            explicit sendto_query(const int fd, const void *buf, const size_t len, const int flags,
                const sockaddr *addr, const socklen_t addrlen, const bool length_supported)
                : io_query_t(fd)
                , _buf(buf)
                , _len(len)
                , _flags(flags)
                , _addr(addr)
                , _addrlen(addrlen) {
                if (not length_supported)
                    this->fail_before_submission(EOVERFLOW);
            }

            friend struct transport_entity;
        };


        /**
         * @brief Awaitable query for scatter-gather send.
         * @details A regular send returns once the kernel releases the segments.
         * With @c MSG_ZEROCOPY the query waits for any separate buffer release
         * notification before returning the original byte count or error.
         */
        struct sendmsg_query : io::query<sendmsg_query> {

            IMPORT_IO_QUERY_ENV(sendmsg_query)

            /** @brief Deleted: a sendmsg query requires a fd and a message header. */
            sendmsg_query() = delete;

            /**
             * @brief Borrow scatter-gather payload and message metadata until send completion.
             * @param fd     Socket descriptor.
             * @param msg    Scatter-gather message header.
             * @param flags  Socket flags. Use @c MSG_ZEROCOPY to opt into zero-copy transmission.
             */
            explicit sendmsg_query(const int fd, msghdr* msg, const int flags = 0)
                : io_query_t(fd)
                , _msg(msg)
                , _flags(flags) {}

            /** @brief Submits the sendmsg operation to the kernel controller. */
            bool setup_query(services::kernel_observer* kwp) const {
                return services::kernel_controller::sendmsg(kwp, _fd, _msg, _flags);
            }

            /** @brief Returns the number of bytes sent (or a negative error code). */
            [[nodiscard]] int await_resume() const { return _res; }

            msghdr* _msg;       ///< Scatter-gather message header.
            const int _flags;   ///< Send flags.
        };

        /**
         * @brief Awaitable query for scatter-gather receive.
         */
        struct recvmsg_query : io::query<recvmsg_query> {

            IMPORT_IO_QUERY_ENV(recvmsg_query)

            /** @brief Deleted: a recvmsg query requires a fd and a message header. */
            recvmsg_query() = delete;

            /**
             * @brief Borrow scatter-gather storage and message metadata until receive completion.
             * @param fd     Socket descriptor.
             * @param msg    Scatter-gather message header.
             * @param flags  Receive flags (default 0).
             */
            explicit recvmsg_query(const int fd, msghdr* msg, const int flags = 0)
                : io_query_t(fd)
                , _msg(msg)
                , _flags(flags) {}

            /** @brief Submits the recvmsg operation to the kernel controller. */
            bool setup_query(services::kernel_observer* kwp) const {
                return services::kernel_controller::recvmsg(kwp, _fd, _msg, _flags);
            }

            /** @brief Returns the number of bytes received (or a negative error code). */
            [[nodiscard]] int await_resume() const { return _res; }

            msghdr* _msg;       ///< Scatter-gather message header.
            const int _flags;   ///< Receive flags.
        };

        /** @brief Sends a byte range over the connected socket. */
        [[nodiscard]] auto send(const void *first, const void* last, const int flags = 0) const
        -> send_query requires (connection_state_v == e_connected) {
            const size_t len = static_cast<const std::byte*>(last) - static_cast<const std::byte*>(first);
            return send_query{_fd, first, len, flags};
        }

        /** @brief Sends a string view over the connected socket. */
        [[nodiscard]] auto send(const std::string_view buf, const int flags = 0) const
        -> send_query requires (connection_state_v == e_connected)
        { return send_query{_fd, buf.data(), buf.size(), flags}; }

        /**
         * @brief Sends a POD vector over the connected socket.
         * @tparam data_t POD element type.
         * @param buf Element range to send.
         * @param flags Socket operation flags.
         * @return Awaitable that returns @c -EOVERFLOW without submission if the byte
         * length cannot fit one SQE. The entity retains ownership of the descriptor.
         * @warning Buffer storage must remain valid until completion or cancellation.
         */
        template <typename data_t>
        requires std::is_pod_v<data_t>
        [[nodiscard]] auto send(const std::vector<data_t>& buf, const int flags = 0) const
        -> send_query requires (connection_state_v == e_connected)
        { return make_typed_query<send_query>(buf.data(), buf.size(), flags); }

        /**
         * @brief Sends a POD array over the connected socket.
         * @tparam data_t POD element type.
         * @tparam len_v Array length.
         * @param buf Element range to send.
         * @param flags Socket operation flags.
         * @return Awaitable that returns @c -EOVERFLOW without submission if the byte
         * length cannot fit one SQE. The entity retains ownership of the descriptor.
         * @warning Buffer storage must remain valid until completion or cancellation.
         */
        template <typename data_t, size_t len_v>
        requires std::is_pod_v<data_t>
        [[nodiscard]] auto send(const std::array<data_t, len_v>& buf, const int flags = 0) const
        -> send_query requires (connection_state_v == e_connected)
        { return make_typed_query<send_query>(buf.data(), buf.size(), flags); }

        /**
         * @brief Sends a POD span over the connected socket.
         * @tparam data_t POD element type.
         * @tparam len_v Span length or @c std::dynamic_extent.
         * @param buf Element range to send.
         * @param flags Socket operation flags.
         * @return Awaitable that returns @c -EOVERFLOW without submission if the byte
         * length cannot fit one SQE. The entity retains ownership of the descriptor.
         * @warning Buffer storage must remain valid until completion or cancellation.
         */
        template <typename data_t, size_t len_v>
        requires std::is_pod_v<data_t>
        [[nodiscard]] auto send(const std::span<data_t, len_v>& buf, const int flags = 0) const
        -> send_query requires (connection_state_v == e_connected)
        { return make_typed_query<send_query>(buf.data(), buf.size(), flags); }

        /** @brief Sends a scatter-gather message over the connected socket. */
        [[nodiscard]] auto send(msghdr* msg, const int flags = 0) const
        -> sendmsg_query requires (connection_state_v == e_connected)
        { return sendmsg_query{_fd, msg, flags}; }

        /** @brief Sends an @c io::buffer over the connected socket. */
        [[nodiscard]] auto send(io::buffer& buf, const int flags = 0) const
        -> sendmsg_query requires (connection_state_v == e_connected)
        { return sendmsg_query{_fd, buf.assemble(), flags}; }

        /**
         * @brief Connects the entity to a remote address.
         * @warning This member operation causes @b consumption and will turn entire object into the invalid state
         */
        [[nodiscard]] auto connect(const sockaddr* addr, const socklen_t addrlen)
        -> connect_query_t requires (connection_state_v == e_indirect)
        { return connect_query_t{ std::move(*this), addr, addrlen}; }

        /**
         * @brief Connects to an IPv4 host-order address and port.
         * @warning Creating the query consumes the source.
         */
        [[nodiscard]] auto connect(const in_addr_t addr, const uint16_t port)
        -> connect_query_t requires (domain_v == AF_INET and connection_state_v == e_indirect) {
            const auto address = detail::ipv4_address(addr, port);
            return connect(reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        }

        /**
         * @brief Connects to a numeric IPv4 or IPv6 address.
         * @return A consuming query on valid input, or EINVAL with the source intact.
         */
        [[nodiscard]] auto connect(const std::string_view addr, const uint16_t port)
        -> connect_query_t requires (is_inet_domain<domain_v> and connection_state_v == e_indirect) {
            const auto address = detail::parse_address<domain_v>(addr, port);
            if (not address)
                return connect_query_t{};
            return connect(reinterpret_cast<const sockaddr*>(&*address), sizeof(*address));
        }

        /** @brief Sends a byte range to a specific address. */
        [[nodiscard]] auto sendto(const void *first, const void* last, const int flags,
                const sockaddr *addr, const socklen_t addrlen) const
        -> sendto_query requires (connection_state_v == e_indirect) {
            const size_t len = static_cast<const std::byte*>(last) - static_cast<const std::byte*>(first);
            return sendto_query{_fd, first, len, flags, addr, addrlen};
        }

        /** @brief Sends a string view to a specific address. */
        [[nodiscard]] auto sendto(const std::string_view buf, const int flags,
                const sockaddr *addr, const socklen_t addrlen) const
        -> sendto_query requires (connection_state_v == e_indirect)
        { return sendto_query{_fd, buf.data(), buf.size(), flags, addr, addrlen}; }

        /**
         * @brief Sends a POD vector to a specific address.
         * @tparam data_t POD element type.
         * @param buf Element range to send.
         * @param flags Socket operation flags.
         * @param addr Destination address.
         * @param addrlen Length of the destination address.
         * @return Awaitable that returns @c -EOVERFLOW without submission if the byte
         * length cannot fit one SQE. The entity retains ownership of the descriptor.
         * @warning Buffer storage and destination address must remain valid until completion or cancellation.
         */
        template <typename data_t>
        requires std::is_pod_v<data_t>
        [[nodiscard]] auto sendto(const std::vector<data_t>& buf, const int flags,
                const sockaddr *addr, const socklen_t addrlen) const
        -> sendto_query requires (connection_state_v == e_indirect)
        { return make_typed_query<sendto_query>(buf.data(), buf.size(), flags, addr, addrlen); }

        /** @brief Sends a string to a specific address. */
        [[nodiscard]] auto sendto(const std::string& buf, const int flags,
                const sockaddr *addr, const socklen_t addrlen) const
        -> sendto_query requires (connection_state_v == e_indirect)
        { return sendto_query{_fd, buf.data(), buf.size(), flags, addr, addrlen}; }

        /**
         * @brief Sends a POD array to a specific address.
         * @tparam data_t POD element type.
         * @tparam len_v Array length.
         * @param buf Element range to send.
         * @param flags Socket operation flags.
         * @param addr Destination address.
         * @param addrlen Length of the destination address.
         * @return Awaitable that returns @c -EOVERFLOW without submission if the byte
         * length cannot fit one SQE. The entity retains ownership of the descriptor.
         * @warning Buffer storage and destination address must remain valid until completion or cancellation.
         */
        template <typename data_t, size_t len_v>
        requires std::is_pod_v<data_t>
        [[nodiscard]] auto sendto(const std::array<data_t, len_v>& buf, const int flags,
                const sockaddr *addr, const socklen_t addrlen) const
        -> sendto_query requires (connection_state_v == e_indirect)
        { return make_typed_query<sendto_query>(buf.data(), buf.size(), flags, addr, addrlen); }

        /**
         * @brief Sends a POD span to a specific address.
         * @tparam data_t POD element type.
         * @tparam len_v Span length or @c std::dynamic_extent.
         * @param buf Element range to send.
         * @param flags Socket operation flags.
         * @param addr Destination address.
         * @param addrlen Length of the destination address.
         * @return Awaitable that returns @c -EOVERFLOW without submission if the byte
         * length cannot fit one SQE. The entity retains ownership of the descriptor.
         * @warning Buffer storage and destination address must remain valid until completion or cancellation.
         */
        template <typename data_t, size_t len_v>
        requires std::is_pod_v<data_t>
        [[nodiscard]] auto sendto(const std::span<data_t, len_v>& buf, const int flags,
                const sockaddr *addr, const socklen_t addrlen) const
        -> sendto_query requires (connection_state_v == e_indirect)
        { return make_typed_query<sendto_query>(buf.data(), buf.size(), flags, addr, addrlen); }

        /** @brief Receives data into a raw buffer. */
        [[nodiscard]] auto recv(void *buf, const size_t len, const int flags = 0) const
        -> recv_query { return recv_query{_fd, buf, len, flags}; }

        /**
         * @brief Receives data into the vector's existing elements.
         * @details Resize @p buf to the desired writable element count before
         * calling this function; unused capacity is never written. Awaiting the
         * returned query yields the number of bytes received and does not resize
         * the vector.
         * @tparam data_t POD element type.
         * @param buf Existing elements to receive into.
         * @param flags Socket operation flags.
         * @return Awaitable that returns @c -EOVERFLOW without submission if the byte
         * length cannot fit one SQE. The entity retains ownership of the descriptor.
         * @warning Buffer storage must remain writable until completion or cancellation.
         */
        template <typename data_t>
        requires std::is_pod_v<data_t>
        [[nodiscard]] auto recv(std::vector<data_t>& buf, const int flags = 0) const
        -> recv_query { return make_typed_query<recv_query>(buf.data(), buf.size(), flags); }

        /**
         * @brief Receives data into the string's existing characters.
         * @details Resize @p buf to the desired writable byte count before
         * calling this function; unused capacity is never written. Awaiting the
         * returned query yields the number of bytes received and does not resize
         * the string.
         */
        [[nodiscard]] auto recv(std::string& buf, const int flags = 0) const
        -> recv_query { return recv_query{_fd, buf.data(), buf.size(), flags}; }

        /**
         * @brief Receives data into a POD array.
         * @tparam data_t POD element type.
         * @tparam len_v Array length.
         * @param buf Element range to receive.
         * @param flags Socket operation flags.
         * @return Awaitable that returns @c -EOVERFLOW without submission if the byte
         * length cannot fit one SQE. The entity retains ownership of the descriptor.
         * @warning Buffer storage must remain valid until completion or cancellation.
         */
        template <typename data_t, size_t len_v>
        requires std::is_pod_v<data_t>
        [[nodiscard]] auto recv(std::array<data_t, len_v>& buf, const int flags = 0) const
        -> recv_query { return make_typed_query<recv_query>(buf.data(), buf.size(), flags); }

        /**
         * @brief Receives data into a POD span.
         * @tparam data_t POD element type.
         * @tparam len_v Span length or @c std::dynamic_extent.
         * @param buf Element range to receive.
         * @param flags Socket operation flags.
         * @return Awaitable that returns @c -EOVERFLOW without submission if the byte
         * length cannot fit one SQE. The entity retains ownership of the descriptor.
         * @warning Buffer storage must remain valid until completion or cancellation.
         */
        template <typename data_t, size_t len_v>
        requires std::is_pod_v<data_t>
        [[nodiscard]] auto recv(std::span<data_t, len_v>& buf, const int flags = 0) const
        -> recv_query { return make_typed_query<recv_query>(buf.data(), buf.size(), flags); }

        /** @brief Receives a scatter-gather message. */
        [[nodiscard]] auto recv(msghdr* msg, const int flags = 0) const
        -> recvmsg_query { return recvmsg_query{_fd, msg, flags}; }

        /** @brief Receives into an @c io::buffer. */
        [[nodiscard]] auto recv(io::buffer& buff, const int flags = 0) const
        -> recvmsg_query { return recvmsg_query{_fd, buff.assemble(), flags}; }

        /**
         * @brief Eagerly receives until a short read or EOF into a growing @c io::buffer.
         * @param flags Receive flags passed to each underlying receive query.
         * @return @c io::input_t holding accumulated data, including full chunks
         * followed by EOF. Empty EOF returns @c std::unexpected(0); a receive
         * error returns @c std::unexpected with a positive errno and discards partial data.
         * @warning The connection and its descriptor must remain valid until
         * the returned coroutine completes or is canceled.
         */
        [[nodiscard]] auto recv_buf(const int flags = 0) const
        -> promise<io::input_t> {
            static constexpr int buf_len = 64;

            io::buffer buf {};
            auto data = buf.expand(buf_len);

            int bytes_read = co_await recv_query(_fd, data, buf_len, flags);
            if (bytes_read < 1) co_return std::unexpected(-bytes_read);

            while (bytes_read == buf_len) {
                data = buf.expand(buf_len);
                bytes_read = co_await recv_query(_fd, data, buf_len, flags);
                if (bytes_read < 0) co_return std::unexpected(-bytes_read);
            }

            if (bytes_read < buf_len)
                buf.shape(bytes_read);

            co_return std::forward<io::buffer>(buf);
        }
    };


    /**
     * @brief Listening socket entity — produces accepted connections.
     *
     * @tparam domain_v  Address family.
     */
    template <int domain_v>
    struct ace::net::listener_entity : net_entity<listener_entity<domain_v>, domain_v> {

        IMPORT_IO_NET_ENTITY_ENV(listener_entity);
        IMPORT_IO_NET_ENTITY_FABRICATION

        /** @brief Create an invalid listener without an owned socket. */
        listener_entity() = default;

        friend io::caster<listener_entity>;

        /**
         * @brief Awaitable query for accepting a new connection.
         */
        struct accept_query : io::detail::transition_query<accept_query> {

            using address_t = detail::address_type<domain_v>;
            using io_transport_entity_t = transport_entity<domain_v, e_connected>;

            /**
             * @brief Borrows a listener and caller-owned peer output.
             * @param entity Listener, which must stay alive through completion.
             * @param addr Optional peer address output.
             * @param addrlen Output capacity, replaced with actual length.
             * @param flags Accept flags passed to the kernel.
             */
            explicit accept_query(const listener_entity* entity, sockaddr* addr,
                                  socklen_t* addrlen, int flags = 0)
                : io::detail::transition_query<accept_query>(entity->_fd)
                , _entity(entity), _addr(addr), _addrlen(addrlen), _flags(flags) {}

            /// @brief Borrows a listener and provides its own peer output.
            explicit accept_query(const listener_entity* entity)
                : io::detail::transition_query<accept_query>(entity->_fd)
                , _entity(entity), _own_output(true)
                , _peer_length(std::min<socklen_t>(entity->_self_sin_size, sizeof(address_t))) {}

            /// @brief Completes with EINVAL before submission.
            explicit accept_query() : io::detail::transition_query<accept_query>(0) {
                this->fail_before_submission(EINVAL);
            }

            /// @brief Saves output capacity and submits the accept operation.
            bool setup_query(services::kernel_observer* kwp) {
                auto* addr = _own_output ? reinterpret_cast<sockaddr*>(&_peer_output) : _addr;
                auto* length = _own_output ? &_peer_length : _addrlen;
                _addr_capacity = addr and length ? *length : 0;
                return services::kernel_controller::accept(kwp, this->_fd, addr, length, _flags);
            }

            /// @brief Adopts the accepted FD before waking the awaiting coroutine.
            void on_result(int res) override {
                if (res >= 0)
                    _descriptor.reset(res);
                io::detail::transition_query<accept_query>::on_result(res);
            }

            /**
             * @brief Transfers the accepted FD or returns its error.
             * @details The peer contains the returned prefix, with the rest zeroed.
             * Omitted or zero-capacity output yields zeroed peer metadata.
             */
            [[nodiscard]] io_transport_entity_t await_resume() {
                if (this->_res >= 0) {
                    address_t peer{};
                    if (_addr_capacity != 0) {
                        const auto length = _own_output ? _peer_length : *_addrlen;
                        const auto* addr = _own_output ? static_cast<const void*>(&_peer_output) : _addr;
                        const auto copied = std::min<std::size_t>(std::min(_addr_capacity, length), sizeof(peer));
                        std::memcpy(&peer, addr, copied);
                    }
                    _entity->_peer_sin = peer;
                    return {_descriptor.release(), false, _entity->_self_sin, peer};
                }
                return {this->_res, true};
            }

        private:
            const listener_entity* _entity = nullptr; ///< Borrowed listener, alive through completion.
            sockaddr* _addr = nullptr; ///< Optional borrowed peer output, stable through completion.
            socklen_t* _addrlen = nullptr; ///< Borrowed in/out length, stable through completion.
            int _flags = 0; ///< Kernel accept flags.
            bool _own_output = false; ///< Selects query-owned peer output instead of borrowed buffers.
            socklen_t _addr_capacity = 0; ///< Submission capacity limits metadata copies after completion.
            address_t _peer_output{}; ///< Peer storage for accept() without output arguments.
            socklen_t _peer_length = sizeof(address_t); ///< Kernel-updated length of query-owned peer output.
            io::detail::transition_descriptor _descriptor; ///< Releases an unclaimed FD on error or cancellation.
        };

        /// @brief Accepts the next connection and records its peer address.
        [[nodiscard]] auto accept()
        -> accept_query { return accept_query { this }; }

        /**
         * @brief Accepts a connection into caller-owned address storage.
         * @param[out] addr Storage for the peer address, or nullptr to omit address output.
         * @param[in,out] addrlen Capacity at submission; actual address length on completion.
         * Ignored when addr is nullptr; otherwise must point to writable length storage.
         * @param flags Accept flags passed to the kernel.
         * @return Awaitable yielding a connection or a failed entity with the error.
         * @details The connection records only the returned peer-address prefix.
         * @warning Keep the listener, address and length storage stable until
         * the original request completes, including when canceling the await.
         */
        [[nodiscard]] auto accept(sockaddr* addr, socklen_t* addrlen, const int flags = 0)
        -> accept_query { return accept_query{this, addr, addrlen, flags}; }

        /**
         * @brief Accepts the next queued connection on an IPv4 listener.
         * @param addr IPv4 compatibility argument.
         * @param port Compatibility argument. The kernel selects the next queued peer.
         */
        [[nodiscard]] auto accept(const in_addr_t addr, const uint16_t port)
        -> accept_query requires (domain_v == AF_INET) {
            (void)addr;
            (void)port;
            return accept();
        }

        /**
         * @brief Validates a numeric address and accepts the next queued connection.
         * @param addr Numeric address in the listener's family.
         * @param port Compatibility argument. The kernel selects the next queued peer.
         * @return Accept query, or EINVAL before submission for malformed input.
         */
        [[nodiscard]] auto accept(const std::string_view addr, const uint16_t port)
        -> accept_query requires is_inet_domain<domain_v> {
            if (not detail::parse_address<domain_v>(addr, port))
                return accept_query{};
            return accept();
        }

        /// @brief Capacity for internally stored peer output, capped at the family's address size.
        socklen_t _self_sin_size = sizeof(detail::address_type<domain_v>);

    };


    /**
     * @brief Bound socket entity — can be connected or turned into a listener.
     *
     * @tparam domain_v  Address family.
     * @tparam type_v    Socket type (SOCK_STREAM / SOCK_DGRAM).
     */
    template <int domain_v, int type_v>
    struct ace::net::stream_mode_entity : net_entity<stream_mode_entity<domain_v, type_v>, domain_v> {

        IMPORT_IO_NET_ENTITY_ENV(stream_mode_entity)
        IMPORT_IO_NET_ENTITY_FABRICATION

        /** @brief Create an invalid bound-socket entity without an owned descriptor. */
        stream_mode_entity() : io_entity_t() {};

        /// @brief Listener entity type produced by @c listen().
        typedef listener_entity<domain_v> io_listener_entity_t;

        /**
         * @brief Awaitable query for turning the stream into a listening socket.
         */
        struct listen_query : io::detail::transition_query<listen_query> {

            using address_t = detail::address_type<domain_v>;

            /**
             * @brief Takes the source FD and preserves its address metadata.
             * @param entity Source stream, invalidated on construction.
             * @param backlog Listen backlog size.
             */
            explicit listen_query(stream_mode_entity&& entity, const int backlog)
                : io::detail::transition_query<listen_query>(entity._fd)
                , _local(entity._self_sin), _peer(entity._peer_sin), _backlog(backlog) {
                _descriptor.take(entity);
            }

            /// @brief Submits the listen operation.
            bool setup_query(services::kernel_observer* kwp) const {
                return services::kernel_controller::listen(kwp, this->_fd, _backlog);
            }

            /// @brief Transfers the listener FD on success or closes it and reports the error.
            [[nodiscard]] io_listener_entity_t await_resume() {
                if (this->_res >= 0)
                    return {_descriptor.release(), false, _local, _peer};
                _descriptor.reset();
                return {this->_res, true};
            }

        private:
            io::detail::transition_descriptor _descriptor; ///< Releases an unclaimed FD on error or cancellation.
            address_t _local; ///< Local metadata transferred to the listener.
            address_t _peer; ///< Peer metadata retained across the consuming transition.
            const int _backlog; ///< Pending-connection limit submitted to the kernel.
        };


        /**
         * @brief Puts the socket into listening mode.
         * @warning This member operation causes @b consumption and will turn entire object into the invalid state
         */
        [[nodiscard]] auto listen(const int backlog = 0)
        -> listen_query requires (type_v == SOCK_SEQPACKET or type_v == SOCK_STREAM) {
            return listen_query{ std::move(*this), backlog};
        }

        /// @brief Query type used to connect this entity to a peer.
        using connect_query_t = connect_query<stream_mode_entity, domain_v>;
        friend connect_query_t;

        /**
         * @brief Connects the entity to a remote address.
         * @warning This member operation causes @b consumption and will turn entire object into the invalid state
         */
        [[nodiscard]] auto connect(const sockaddr* addr, const socklen_t addrlen)
        -> connect_query_t { return connect_query_t{ std::move(*this), addr, addrlen}; }

        /**
         * @brief Connects to an IPv4 host-order address and port.
         * @warning Creating the query consumes the source.
         */
        [[nodiscard]] auto connect(const in_addr_t addr, const uint16_t port)
        -> connect_query_t requires (domain_v == AF_INET) {
            const auto address = detail::ipv4_address(addr, port);
            return connect(reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        }

        /**
         * @brief Connects to a numeric IPv4 or IPv6 address.
         * @return A consuming query on valid input, or EINVAL with the source intact.
         */
        [[nodiscard]] auto connect(const std::string_view addr, const uint16_t port)
        -> connect_query_t requires (is_inet_domain<domain_v>) {
            const auto address = detail::parse_address<domain_v>(addr, port);
            if (not address)
                return connect_query_t{};
            return connect(reinterpret_cast<const sockaddr*>(&*address), sizeof(*address));
        }

    };


    /**
     * @brief Unbound socket entity — produced by awaiting a @c socket query.
     *
     * @tparam domain_v  Address family.
     * @tparam type_v    Socket type (SOCK_STREAM / SOCK_DGRAM).
     */
    template <int domain_v, int type_v>
    struct ace::net::socket_entity : net_entity<socket_entity<domain_v, type_v>, domain_v> {

        IMPORT_IO_NET_ENTITY_ENV(socket_entity)
        IMPORT_IO_NET_ENTITY_FABRICATION

        /** @brief Create an invalid unbound entity without an owned socket. */
        socket_entity() : io_entity_t() {};

        /** @brief Adopt an already-created socket for bind or connect operations. */
        explicit socket_entity(const int fd) {
            io_entity_t::_fd = fd;
            if (io_entity_t::_fd > -1) io_entity_t::_is_closed = false;
        }

        /**
         * @brief Awaitable query for binding the socket to a local address.
         */
        struct bind_query : io::detail::transition_query<bind_query> {

            using address_t = detail::address_type<domain_v>;
            using io_stream_mode_entity_t = stream_mode_entity<domain_v, type_v>;
            using io_transport_entity_t = transport_entity<domain_v, e_indirect>;
            using result_t = std::conditional_t<is_stream_type<type_v>,
                io_stream_mode_entity_t, io_transport_entity_t>;

            /**
             * @brief Copies the local address and takes the source FD.
             * @param entity Source socket.
             * @param addr Address readable for @p addrlen bytes at construction.
             * @param addrlen Length of the address.
             */
            explicit bind_query(socket_entity&& entity, const sockaddr* addr, socklen_t addrlen)
                : io::detail::transition_query<bind_query>(entity._fd)
                , _address(addr, addrlen), _peer(entity._peer_sin) {
                if (_address.valid())
                    _descriptor.take(entity);
                else
                    this->fail_before_submission(EINVAL);
            }

            /// @brief Completes with EINVAL without consuming a socket.
            explicit bind_query() : io::detail::transition_query<bind_query>(0) {
                this->fail_before_submission(EINVAL);
            }

            /// @brief Submits the bind operation using the owned address.
            bool setup_query(services::kernel_observer* kwp) const {
                return services::kernel_controller::bind(kwp, this->_fd, _address.data(), _address.length);
            }

            /// @brief Transfers the bound FD on success or closes it and reports the error.
            [[nodiscard]] result_t await_resume() {
                if (this->_res >= 0) {
                    const auto local = _address.template as<address_t>();
                    if constexpr (is_stream_type<type_v>)
                        return {_descriptor.release(), false, local, _peer};
                    else
                        return {_descriptor.release(), false, local, local};
                }
                _descriptor.reset();
                return {this->_res, true};
            }

        private:
            detail::transition_address _address; ///< Local address kept until bind completes.
            address_t _peer{}; ///< Peer metadata retained for the bound stream result.
            io::detail::transition_descriptor _descriptor; ///< Closes the source FD unless the result claims it.
        };

        /**
         * @brief Binds to a local address copied into the query.
         * @param addr Address readable for @p addrlen bytes, or nullptr.
         * @param addrlen Address length, at most sizeof(sockaddr_storage).
         * @return A consuming query, or EINVAL with the source intact if too large.
         */
        [[nodiscard]] auto bind(const sockaddr* addr, const socklen_t addrlen)
        -> bind_query { return bind_query { std::move(*this), addr, addrlen}; }

        /**
         * @brief Binds to an IPv4 host-order address and port.
         * @warning Creating the query consumes the source.
         */
        [[nodiscard]] auto bind(const in_addr_t addr, const uint16_t port)
        -> bind_query requires (domain_v == AF_INET) {
            const auto address = detail::ipv4_address(addr, port);
            return bind(reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        }

        /**
         * @brief Binds to a numeric IPv4 or IPv6 address.
         * @return A consuming query on valid input, or EINVAL with the source intact.
         */
        [[nodiscard]] auto bind(const std::string_view addr, const uint16_t port)
        -> bind_query requires is_inet_domain<domain_v> {
            const auto address = detail::parse_address<domain_v>(addr, port);
            if (not address)
                return bind_query{};
            return bind(reinterpret_cast<const sockaddr*>(&*address), sizeof(*address));
        }

        /// @brief Query type used to connect this entity to a peer.
        using connect_query_t = connect_query<socket_entity, domain_v>;
        friend connect_query_t;

        /**
         * @brief Connects the entity to a remote address.
         * @warning This member operation causes @b consumption and will turn entire object into the invalid state
         */
        [[nodiscard]] auto connect(const sockaddr* addr, const socklen_t addrlen)
        -> connect_query_t { return connect_query_t{ std::move(*this), addr, addrlen}; }

        /**
         * @brief Connects to an IPv4 host-order address and port.
         * @warning Creating the query consumes the source.
         */
        [[nodiscard]] auto connect(const in_addr_t addr, const uint16_t port)
        -> connect_query_t requires (domain_v == AF_INET) {
            const auto address = detail::ipv4_address(addr, port);
            return connect(reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        }

        /**
         * @brief Connects to a numeric IPv4 or IPv6 address.
         * @return A consuming query on valid input, or EINVAL with the source intact.
         */
        [[nodiscard]] auto connect(const std::string_view addr, const uint16_t port)
        -> connect_query_t requires (is_inet_domain<domain_v>) {
            const auto address = detail::parse_address<domain_v>(addr, port);
            if (not address)
                return connect_query_t{};
            return connect(reinterpret_cast<const sockaddr*>(&*address), sizeof(*address));
        }

    };


    /**
     * @brief Awaitable socket factory — creates a socket of the given domain.
     *
     * @details @c co_await resolves to an unbound @c socket_entity.
     *
     * @tparam domain_v    Address family (AF_INET / AF_INET6).
     * @tparam type_v      Socket type (SOCK_STREAM / SOCK_DGRAM / SOCK_RAW).
     * @tparam protocol_v  IP protocol (IPPROTO_TCP / IPPROTO_UDP / IPPROTO_RAW).
     */
    template <int domain_v, int type_v, int protocol_v>
    struct ace::net::socket : io::detail::transition_query<socket<domain_v, type_v, protocol_v>> {

        using base_t = io::detail::transition_query<socket>;
        IMPORT_IO_QUERY_ENV(socket)

        /// @brief Copies the flags into a fresh, unsubmitted socket request.
        socket(const socket& other) : socket(other._flags) {}

        /// @brief Moves a request before submission.
        socket(socket&&) noexcept = default;

        /**
         * @brief Describe a socket to create when this query is awaited.
         * @param flags Flags passed to the kernel socket operation.
         */
        explicit socket(const int flags = 0)
            : base_t(0)
            , _flags(flags) {}

        /**
         * @brief Submits socket creation and preserves the controller's acceptance result.
         * @param kwp Observer that remains caller-owned if submission is rejected.
         * @return True if accepted; false on rejection, with no completion callback.
         */
        bool setup_query(services::kernel_observer* kwp) const {
            return services::kernel_controller::socket(kwp, domain_v, type_v, protocol_v, _flags);
        }

        /**
         * @brief Adopts the successful descriptor before publishing the completion.
         * @param result Descriptor on success or a negative errno.
         */
        void on_result(int result) override {
            if (result >= 0)
                _descriptor.reset(result);
            base_t::on_result(result);
        }

        /// @brief Discards any successful result once the operation has drained.
        void cancel_query() noexcept {
            if (not this->on_submission_thread())
                return;
            _abandoned = true;
            if (this->completion_is_drained())
                _descriptor.reset();
            this->request_cancel();
        }

        /** @brief Transfers the descriptor to the unbound entity or reports the socket error. */
        [[nodiscard]] socket_entity<domain_v, type_v> await_resume() const {
            if (this->_res >= 0)
                return socket_entity<domain_v, type_v>{_descriptor.release()};
            return socket_entity<domain_v, type_v>{this->_res};
        }

        const int _flags; ///< Socket creation flags.

    private:
        friend io_query_t;

        /// @brief Release an abandoned socket only after every completion stops using it.
        void on_completion_drained() noexcept {
            if (_abandoned)
                _descriptor.reset();
        }

        mutable io::detail::transition_descriptor _descriptor; ///< Successful FD until claimed by await_resume.
        bool _abandoned = false; ///< The coroutine no longer needs the socket result.

    };


#undef IMPORT_IO_NET_ENTITY_ENV
#undef IMPORT_IO_NET_ENTITY_FABRICATION
#endif //ACE_NET_H
