/**
 * @file fs.h
 * @brief Asynchronous filesystem I/O — file entities and links on top of the
 *        ACE I/O framework.
 *
 * @details Provides @c ace::fs::file (an @c io_entity for regular files) and
 * @c ace::fs::file_link (an @c io_link for open files).  File opening is
 * asynchronous via @c open_query (built on @c io_uring @c io_uring_prep_open).
 *
 * @see ace::io::entity, ace::io::link
 */
#ifndef ACE_FS_H
#define ACE_FS_H

#include <filesystem>
#include <list>
#include <utility>
#include <ace/core/async.h>
#include <ace/io.h>


namespace ace::fs {

    /**
     * @brief @c io_link for open files — async read/write via @c io_uring.
     *
     * @details @c output_action() writes via @c io::outcast, using blocking
     * @c ::writev() only without a runner or command slot. @c input_action()
     * uses @c io::read_query to advance the shared file position.
     */
    struct file_link;

    /**
     * @brief @c io_entity representing a regular file.
     *
     * @details Stores a @c std::filesystem::path and provides async
     * @c open() / @c open_rewrite() / @c open_rdonly() / @c open_wronly()
     * methods. Creating an open query consumes the entity. A successful query
     * produces a @c file_link.
     */
    struct file;

}


    /**
     * @brief @c io_link for open files.
     *
     * @details Implements @c output_action() via async write through
     * @c io::outcast::command, with a blocking @c ::writev() fallback only
     * when no runner context or command slot is available. Rejected submissions
     * report the initialization error, @c -ENOMEM, or @c -EIO when no error
     * was supplied, through the failure handler.
     * @c input_action() uses @c io::read_query for async reads.
     */
    struct ace::fs::file_link : io::link {

        IMPORT_IO_LINK_ENV(file_link);
        IMPORT_IO_LINK_FABRICATION;

    protected:

        /**
         * @brief Writes a scatter-gather buffer at the current file position.
         * @details Tries to capture an @c io::outcast::command and submit a
         * @c writev operation through @c kernel_controller; falls back to a
         * blocking @c ::writev() when no runner context or command slot is
         * available. A rejected submission returns the command to its pool and
         * reports the initialization error, @c -ENOMEM, or @c -EIO when no error
         * was supplied, through @c io::outcast::fail_cb_handler.
         * Metadata is assembled before command ownership is acquired.
         * Completed writes advance the descriptor position. Errors use negative errno.
         * @param buff Buffer to write.
         * @throws std::bad_alloc If scatter-gather metadata cannot be allocated.
         */
        void output_action(io::buffer&& buff) override {
            // NOTE: Trying to get current runner.
            // NOTE: Doing it manually for cases when classic 'runner::run()' is unused
            // Assemble before capturing a command so allocation failure retains ownership.
            buff.assemble();
            auto* runner_identity = core::runner::get().as<runner_pool_t>();
            // NOTE: Pushing data to slot, and setting identity for kernelic
            if (io::outcast::command* cmd {}; runner_identity and io::outcast::_command_pool.capture(cmd)) [[likely]] {
                cmd->_runner_identity = runner_identity;
                cmd->_buffer = std::move(buff);
                cmd->_description = "fs::file_link lazy-write";
                const auto* assembled = cmd->_buffer.assemble();
                if (services::kernel_controller::writev(cmd, _fd, assembled->msg_iov, assembled->msg_iovlen, UINT64_MAX, 0))
                    return;
                const int error = cmd->_submission_error;
                // No CQE follows rejection. Even an unspecified failure must
                // release the payload and command instead of using moved-from buff.
                cmd->on_result(error not_eq 0 ? error : -EIO);
                return;
            }
            // NOTE: If can not get slot or identity not found -> using busy behavior
            const auto* assembled = buff.assemble();
            if (::writev(_fd, assembled->msg_iov, static_cast<int>(assembled->msg_iovlen)) < 0 and io::outcast::fail_cb_handler)
                io::outcast::fail_cb_handler(-errno, "fs::file_link busy-write");
        };

        /**
         * @brief Asynchronously reads from and advances the current file position.
         * @param buff Destination buffer, writable until completion or cancellation.
         * @param len Number of bytes to read.
         * @return Awaitable resolving to the number of bytes read, zero at EOF,
         * or a negative errno on failure.
         * @details Uses the descriptor's shared file position so consecutive
         * reads and @c read_buf() consume successive bytes rather than rereading
         * offset zero. Low-level @c io::read_query positional reads are unchanged.
         */
        promise<int> input_action(void *buff, const std::size_t len) override {
            co_return co_await io::read_query(_fd, buff, len, static_cast<uint64_t>(-1));
        }

    public:

        /// @brief Default constructor — produces an empty link.
        file_link() = default;

    };


    /**
     * @brief Specialisation of @c io::caster for @c ace::fs::file.
     * @details Converts a consumed file entity into a ready-to-use @c file_link.
     */
    template<>
    struct ace::io::caster<ace::fs::file> {

        /**
         * @brief Builds a @c file_link from a file entity's descriptor.
         * @param fd        File descriptor of the opened file.
         * @param is_closed Whether the descriptor is considered closed.
         * @return The constructed @c file_link.
         */
        static auto as_link(int fd, bool is_closed, fs::file&&) {
            return fs::file_link { fd, is_closed };
        }
    };


    /**
     * @brief @c io_entity for regular files with async open operations.
     *
     * @details On construction, the file is in "idle" state (invalid FD).
     * Calling one of the @c open() variants returns an @c open_query
     * awaitable which takes ownership of the pathname and any existing FD.
     */
    struct ace::fs::file : io::entity<file> {

        using io_entity_t = ace::io::entity<file>;

    protected:
        using io_entity_t::_fd;
        using io_entity_t::_is_closed;

    public:
        /// @brief Copying is disabled because a file entity has sole ownership.
        file(const file&) = delete;
        file& operator=(const file&) = delete;

        /// @brief Transfers the source path and descriptor ownership.
        file(file&&) noexcept = default;

        /**
         * @brief Transfers the path and descriptor ownership from another file.
         * @details Self-move is a no-op, preserving both the path and the base
         * entity's ownership state. Otherwise the base assignment releases the
         * destination's previous descriptor before the path is transferred.
         * @param other Source file; left moved-from unless it is this file.
         * @return This file.
         */
        file& operator=(file&& other) noexcept {
            if (this == &other)
                return *this;
            io_entity_t::operator=(std::move(other));
            _path = std::move(other._path);
            return *this;
        }

        IMPORT_ERROR_HANDLING

        /// @brief Releases any remaining descriptor through the base guard.
        ~file() override = default;

        /// @brief Filesystem path of the file to open.
        std::filesystem::path _path;

        /**
         * @brief Retain a pathname for a later consuming open operation.
         * @param path Path of the file.
         */
        file(std::filesystem::path path)
            : _path(std::move(path)) {};

        /**
         * @brief Awaitable query for opening a file via @c io_uring.
         *
         * @details Submits @c io_uring_prep_open to @c kernel_controller.
         * Its pathname and any existing FD stay valid independently of the
         * source. If the open completes after cancellation, the returned FD
         * is closed when the query is destroyed.
         */
        struct open_query : io::detail::transition_query<open_query> {

            using io::detail::transition_query<open_query>::_res;

            /// @brief Opening requires an owned source pathname.
            open_query() = delete;
            /// @brief Sole pathname and descriptor ownership cannot be duplicated.
            open_query(const open_query&) = delete;
            /// @brief Transfer an unsubmitted request and its owned resources.
            open_query(open_query&&) noexcept = default;

            /**
             * @brief Copies an explicit pathname and takes any source descriptor.
             * @param entity Source file, invalidated on construction.
             * @param path NUL-terminated pathname, which can point into the source.
             * @param flags Open flags.
             * @param mode Permissions for a newly created file.
             */
            explicit open_query(file&& entity, const char* path, const int flags, const mode_t mode)
                : transition_query(0)
                , _path(path)
                , _flags(flags)
                , _mode(mode) {
                entity._path.clear();
                _source.take(entity);
            }

            /**
             * @brief Takes ownership of the source pathname and descriptor.
             * @param entity Source file, invalidated on construction.
             * @param flags Open flags.
             * @param mode Permissions for a newly created file.
             */
            explicit open_query(file&& entity, const int flags, const mode_t mode)
                : transition_query(0)
                , _path(std::exchange(entity._path, {}))
                , _flags(flags)
                , _mode(mode) {
                _source.take(entity);
            }

            /// @brief Submits the query using the owned pathname.
            bool setup_query(services::kernel_observer* kwp) const noexcept {
                return services::kernel_controller::open(kwp, _path.c_str(), _flags, _mode);
            }

            /**
             * @brief Adopts the opened descriptor before waking the awaiting coroutine.
             * @param res Completion result or negative errno.
             */
            void on_result(int res) override {
                if (res >= 0)
                    _opened.reset(res);
                transition_query::on_result(res);
            }

            /**
             * @brief Returns the opened file or its error.
             * @return A @c file_link owning the opened FD on success.
             */
            [[nodiscard]] auto await_resume() {
                _source.reset();
                return _res >= 0 ? file_link{_opened.release(), false} : file_link{_res, true};
            }

        private:
            io::detail::transition_descriptor _source; ///< Descriptor owned before the open.
            io::detail::transition_descriptor _opened; ///< Completed open, until handed to the result.
            std::filesystem::path _path; ///< Stable input for the kernel.
            const int _flags;   ///< Open flags (O_CREAT, O_RDWR, ...).
            const mode_t _mode; ///< Permission bits for newly created files.
        };

        /**
         * @brief Opens the file with custom flags and mode.
         * @param flags Open flags.
         * @param mode  Permission bits for newly created files.
         * @return Awaitable resolving to a @c file_link.
         */
        ACE_AWAIT_NODISCARD auto open_impl(const int flags, const mode_t mode)
        { return open_query { std::move(*this), flags, mode}; }

        /**
         * @brief Opens the file for append + read/write, creating it if missing.
         * @param flags Open flags (default: O_CREAT | O_APPEND | O_RDWR).
         * @param mode  Permission bits (default: 0777).
         * @return Awaitable resolving to a @c file_link.
         */
        ACE_AWAIT_NODISCARD auto open(const int flags = O_CREAT | O_APPEND | O_RDWR, const mode_t mode = 0777)
        -> open_query { return open_query { std::move(*this), flags, mode }; }

        /**
         * @brief Opens the file for rewrite, creating it if it does not exist.
         * @details Uses @c O_CREAT | @c O_TRUNC | @c O_RDWR, so an existing
         * file is truncated before read/write access. Newly created files use
         * mode @c 0777, subject to the process umask.
         * @return Awaitable that consumes this entity and resolves to the
         * opened @c file_link.
         */
        ACE_AWAIT_NODISCARD auto open_rewrite()
        -> open_query { return open_query { std::move(*this), O_CREAT | O_TRUNC | O_RDWR, 0777 }; }

        /**
         * @brief Opens the file read-only.
         * @return Awaitable resolving to a @c file_link.
         */
        ACE_AWAIT_NODISCARD auto open_rdonly()
        -> open_query { return open_query { std::move(*this), O_RDONLY, 0777 }; }

        /**
         * @brief Opens the file for append + write-only, creating it if missing.
         * @return Awaitable resolving to a @c file_link.
         */
        ACE_AWAIT_NODISCARD auto open_wronly()
        -> open_query { return open_query { std::move(*this), O_CREAT | O_APPEND | O_WRONLY, 0777 }; }

    };

#endif //ACE_FS_H
