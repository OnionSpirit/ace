#pragma once
/// @file arena.h
/// @brief Thread-local framework allocator with cross-arena chunk recycling.
///
/// @details Arena-per-thread allocator shared by coroutine frames, I/O buffers,
/// and framework containers.
///
/// Chunks up to @c kMaxSize bytes are served from a
/// @c std::pmr::unsynchronized_pool_resource backed by a custom memory resource.
/// The pool retains freed chunks in its
/// free lists. Thread exit retires the arena owner; storage is destroyed once
/// the last outstanding chunk is released, which may happen on another thread.
///
/// Requests larger than @c kMaxSize are served by @c malloc() directly and are
/// freed back to the system immediately on deallocation (transient chunks).
/// Transient chunks are never pooled and never routed through the transfer
/// channel.
///
/// The chunk header stores a pointer to the owner's @c extern_release context.
/// The first foreign pooled return uses a single atomic pointer. Further
/// returns use eight intrusive MPSC stacks until the pointer is cleared.
/// A transient chunk is freed immediately and
/// atomically reports its size through @c extern_release::_released_bytes; the
/// owner subtracts all reported bytes while processing the release context.
/// Every chunk also holds one lifetime reference to that context, so queued
/// coroutine frames remain valid after their producer thread exits.
/// The owner reserves references in batches and reuses locally returned
/// references. Each foreign return drops exactly one reference after publishing
/// the chunk or its size. Retirement drops the unused balance and the owner pin.
/// Each small size class (up to 64 bytes total) keeps up to 128 local
/// returns for the next burst. The four lists retain at most 20 KiB per
/// owner, including headers. Larger chunks share a separate entry.
/// Up to 16 displaced chunks of at most 512 bytes each can
/// be reused in LIFO order as nested frames. When full, the cache evicts the
/// oldest predecessor. Reuse observes the same limit and drain cadence as a
/// fresh allocation and never includes transient chunks.
/// The owner drains its channel according to the utilization formula:
///     N = max(1, max_allocation_size / occupied_bytes)
/// Every N-th allocation/deallocation drains the channel. If either the
/// configured limit or occupancy is zero, every allocation drains it.

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <type_traits>
#include <utility>

#include <nukes/details/node_allocation.h>

#include "ace/core/tools/testing_toolkit.h"
#include "ace/core/config.h"
#include "ace/core/tools/macro.h"

namespace ace::core {

    struct arena;

    struct extern_release;

    /// @brief Prefix that routes deallocation to the allocating arena.
    struct chunk_header {
        union {
            extern_release* _release { nullptr }; ///< Owner while allocated or cached as a larger frame.
            chunk_header* _next; ///< Link in a local small bin or a foreign return stack.
        };
        std::size_t _size { 0 }; ///< Aligned total bytes, with kTransientFlag for malloc storage.
    };

    static_assert(sizeof(chunk_header) == 16);

    /// @brief State accessed by foreign threads when they release arena-owned chunks.
    struct extern_release_base {
        static constexpr unsigned kLanes = 8; ///< Bound per-arena space independently of runner count.

        /// @brief Independent producer groups publish to separate cache lines.
        struct alignas(ACE_CACHE_LINE_SIZE) lane {
            std::atomic<chunk_header*> head { nullptr };
        };

        static inline std::atomic<unsigned> _next_lane {};
        const unsigned _lane { _next_lane.fetch_add(1, std::memory_order_relaxed) % kLanes };
        std::atomic<chunk_header*> _single {}; ///< One return needs no stack or mask update.
        std::atomic<unsigned> _pending {}; ///< One bit per stack that may need draining.
        std::atomic<std::size_t> _released_bytes { 0 }; ///< Foreign transient frees awaiting occupancy correction.
        // Every foreign return drops a pin. Keep those writes off the line
        // all producers read to choose a single slot or a return lane.
        alignas(ACE_CACHE_LINE_SIZE) std::atomic<std::size_t> _references { 1 }; ///< Owner pin, issued chunk pins and the owner's unused reserve.
        arena* _owner { nullptr }; ///< Storage destroyed by the final releaser after retirement.
        lane _released_chunks[kLanes];
    };

    /** @brief Debug-only transient-allocation accounting shared with foreign releasers. */
    struct extern_release_testing
        : tools::testing_mixin<extern_release_testing> {
        std::atomic<std::size_t> _malloc_count { 0 }; ///< Outstanding transient chunks.
        /// @brief Records one transient chunk allocated by the owner.
        void note_malloc_allocate() noexcept { _malloc_count.fetch_add(1, std::memory_order_relaxed); }
        /// @brief Records one transient chunk released by any thread.
        void note_malloc_deallocate() noexcept { _malloc_count.fetch_sub(1, std::memory_order_relaxed); }
        /// @brief Returns an atomic snapshot of outstanding transient chunks.
        [[nodiscard]] std::size_t malloc_count() const noexcept { return _malloc_count.load(std::memory_order_relaxed); }
    };

    /// @brief Keeps foreign-return state alive until every outstanding chunk is released.
    struct extern_release : extern_release_base, extern_release_testing::debug_tools {};

    /** @brief Debug-only arena observability; owner-local counters and a process-wide total. */
    struct arena_testing
        : tools::testing_mixin<arena_testing> {
        std::size_t pool_held_bytes = 0; ///< System bytes retained by the PMR pool.
        std::size_t drain_count = 0; ///< Completed incoming release drains.
        static inline std::atomic<std::size_t> live_system_chunks { 0 }; ///< Process-wide upstream blocks including PMR bookkeeping and live transient chunks.

        /**
         * @brief Reject one upstream PMR request without exhausting system memory.
         * @warning Only the owner may arm this debug hook. Cache hits and transient
         * allocations do not consume it because they bypass the pool's upstream.
         */
        void fail_next_pool_for_testing() noexcept { _reject_pool = true; }

        /// @brief Adds system bytes acquired by the owner-thread PMR resource.
        void note_pool_allocate(std::size_t bytes) noexcept { pool_held_bytes += bytes; }
        /// @brief Subtracts system bytes returned by the owner-thread PMR resource.
        void note_pool_deallocate(std::size_t bytes) noexcept { pool_held_bytes -= bytes; }
        /// @brief Records an owner-thread release-channel drain.
        void note_drain() noexcept { ++drain_count; }
        /// @brief Returns system bytes retained by the owner-thread pool.
        [[nodiscard]] std::size_t pool_held() const noexcept { return pool_held_bytes; }
        /// @brief Returns the number of owner-thread release-channel drains.
        [[nodiscard]] std::size_t drains() const noexcept { return drain_count; }

        /** @brief Owner-thread snapshot; foreign-release counters are atomic. */
        struct stats_view {
            std::size_t in_use_bytes; ///< Bytes lent to users.
            std::size_t pool_held_bytes; ///< Upstream pool bytes including PMR bookkeeping, excluding transient allocations.
            std::size_t malloc_count; ///< Outstanding transient chunks.
            std::size_t op_counter; ///< Calls to the drain decision, including unlimited and empty cases.
            std::size_t drain_count; ///< Completed release-channel drains.
            std::size_t live_system_chunks; ///< Process-wide upstream blocks including PMR bookkeeping and live transient chunks.
        };

        /**
         * @brief Returns diagnostics for the owning arena; debug builds only.
         * @tparam arena_t Owning arena type, deferred until its definition is complete.
         * @return Snapshot of allocation and release accounting.
         * @warning Call on the owner thread, while the arena is alive.
         */
        template <typename arena_t = arena>
        [[nodiscard]] stats_view stats() const noexcept {
            const auto& owner = static_cast<const arena_t&>(*this);
            return {owner._occupied, pool_held(), owner._extern_release.malloc_count(),
                    owner._op_counter, drains(), live_system_chunks.load(std::memory_order_relaxed)};
        }

    protected:
        bool _reject_pool = false; ///< Route only the next upstream allocation to the throwing resource.
    };

    /**
     * @brief Thread-local arena shared by framework allocations.
     *
     * @details All pool state is touched by the owner while it is alive. The
     * external-release queue and lifetime counter are atomic. After owner
     * retirement, the final releaser drains and destroys the storage. A TLS
     * destructor may still return a pinned chunk through a saved arena pointer.
     * @warning Returned payloads are guaranteed to be aligned only to
     * @c kAlignment (16 bytes). Objects placed directly in that storage must
     * require no stricter alignment. This does not lower the alignment of a
     * coroutine frame or its members: callers storing over-aligned objects
     * must provide additional alignment and retain the original allocation
     * pointer for deallocation. In particular, Nukes-backed channels can
     * require 64-byte alignment even when their payload type is an int.
     * ACE coroutine frames use the direct 16-byte-aligned allocation path:
     * keep over-aligned objects in an external scope and pass references,
     * ensuring that their owner outlives all coroutine users.
     */
    struct arena : arena_testing::debug_tools {
        friend arena_testing;

        /// @brief Largest total chunk size served from the pmr pool.
        static constexpr std::size_t kMaxSize = 4096;

        /// @brief Size of the per-chunk header stored before the user payload.
        static constexpr std::size_t kHeaderSize = sizeof(chunk_header);

        /// @brief Guaranteed payload alignment; direct placement requires alignof(T) <= 16.
        static constexpr std::size_t kAlignment = 16;

        /// @brief Bit 63 of the header size field marks a transient (malloc-served) chunk.
        static constexpr std::size_t kTransientFlag = std::size_t{1} << 63;

        /**
         * @brief Share one TLS initialization check across frame, router and buffer allocations.
         * @return The calling thread's arena, pinned past thread exit by outstanding chunks.
         */
        ACE_NOINLINE static arena& get_instance() {
            /** @brief Retires the arena at thread exit while outstanding chunks retain storage. */
            struct owner {
                arena* _instance;

                /// @brief Keep pool construction out of the per-allocation TLS lookup.
                ACE_COLD ACE_NOINLINE owner() : _instance(new arena) {}

                /// @brief Drop the thread pin after releasing locally cached chunks.
                ~owner() { _instance->retire(); }
            };
            static thread_local owner instance;
            return *instance._instance;
        }

        /**
         * @brief Allocates @p size bytes from the current thread's arena.
         * @warning Only the owning thread may allocate. After retirement a TLS
         * destructor may use a saved arena pointer only while it holds a live
         * chunk from that arena. The last return can destroy the arena.
         * @param size Requested payload size.
         * @return Pointer immediately after the chunk header, aligned to
         *         @c kAlignment; stronger alignment is not guaranteed.
         * @throws std::bad_alloc on size overflow, allocation failure or when
         *         the arena limit is reached and @c breach_memory_limit is disabled.
         */
        [[nodiscard]] void* allocate(std::size_t size) {
            maybe_drain(true);
            if (size > std::numeric_limits<std::size_t>::max() - kHeaderSize - (kAlignment - 1)) [[unlikely]]
                throw std::bad_alloc();
            const auto total = align_up(size + kHeaderSize, kAlignment);
            // A lower limit also applies to chunks already held in the local cache.
            const bool limited = cfg::g_config._max_allocation_size != 0;
            const bool transient = (limited and breach_required(total)) or (total > kMaxSize);
            if (not transient) [[likely]] {
                auto& cached = cache_slot(total);
                if (cached != nullptr and cached->_size == total) [[likely]] {
                    auto* chunk = cached;
                    if (total <= kSmallCacheLimit) {
                        cached = chunk->_next;
                        --_small_count[total / kAlignment];
                        // A later foreign return needs the owner, even for the last entry.
                        chunk->_release = &_extern_release;
                    } else cached = _frame_count != 0 ? pop_frame() : nullptr;
                    // Restart the payload lifetime while keeping the header and its owner reference.
                    ::new (static_cast<void*>(chunk + 1)) std::byte[total - kHeaderSize];
                    _occupied += total;
                    return chunk + 1;
                }
            }
            auto* chunk = new_chunk(total, transient);
            _occupied += total;
            return chunk + 1;
        }

        /**
         * @brief Allocates uninitialised storage for @p count objects of @p data_t.
         * @throws std::bad_array_new_length when the element count overflows.
         * @throws std::bad_alloc when the arena cannot allocate the storage.
         */
        template <typename data_t>
        [[nodiscard]] data_t* allocate_as(std::size_t count = 1) {
            static_assert(alignof(data_t) <= kAlignment,
                "ace::core::arena does not support over-aligned types");
            if (count > std::numeric_limits<std::size_t>::max() / sizeof(data_t))
                throw std::bad_array_new_length();
            return static_cast<data_t*>(allocate(sizeof(data_t) * count));
        }

        /**
         * @brief Returns an allocation to its owning arena.
         * @param mem_ptr Pointer returned by @c allocate().
         * @details The unnamed size argument is unused because the chunk size is
         * read from the allocation header. A TLS destructor that outlives
         * the owner can return its own outstanding chunk through a saved arena
         * pointer. The final return may destroy that arena immediately.
         */
        void deallocate(void* mem_ptr, std::size_t) noexcept {
            if (not mem_ptr) return;
            auto* chunk = static_cast<chunk_header*>(mem_ptr) - 1;
            const auto flags = chunk->_size;
            const auto size = chunk_size_of(flags);
            auto* release = chunk->_release;
            if (is_transient(flags)) {
                // NOTE: Transient chunks never travel through the channel — free immediately.
                // Foreign frees report their bytes atomically; the owner subtracts
                // them from _occupied on its next channel drain.
                if (release == &_extern_release)
                    _occupied -= size;
                else
                    release->_released_bytes.fetch_add(size, std::memory_order_relaxed);
                []<typename toolkit_t = arena_testing::debug_tools>(auto* owner_release) {
                    if constexpr (is_debug) {
                        owner_release->note_malloc_deallocate();
                        toolkit_t::live_system_chunks.fetch_sub(1, std::memory_order_relaxed);
                    }
                }(release);
                std::free(chunk);
                if (release != &_extern_release) unpin(*release);
                else if (_retired) {
                    unpin(*release);
                    return;
                } else ++_spare_pins;
            } else if (release != &_extern_release) {
                // A lone return between drains needs just one publication. Under
                // contention, avoid writing the shared pointer while it is full.
                chunk_header* empty = nullptr;
                if (release->_single.load(std::memory_order_relaxed) != nullptr or
                    not release->_single.compare_exchange_strong(empty, chunk,
                        std::memory_order_release, std::memory_order_relaxed)) {
                    // Select by returning thread so concurrent runners usually write different heads.
                    const auto index = _extern_release._lane;
                    auto& stack = release->_released_chunks[index].head;
                    auto* head = stack.load(std::memory_order_relaxed);
                    do {
                        chunk->_next = head;
                    } while (not stack.compare_exchange_weak(
                        head, chunk, std::memory_order_acq_rel, std::memory_order_relaxed));

                    // Do not touch the chunk after publication. A CAS following a detach
                    // acquires that exchange (or its release sequence), so this load
                    // cannot see a stale set bit from before the owner's mask clear.
                    const auto bit = 1u << index;
                    if ((release->_pending.load(std::memory_order_relaxed) & bit) == 0)
                        release->_pending.fetch_or(bit, std::memory_order_relaxed);
                }
                unpin(*release);
            } else {
                // Small routers and their coroutine frames alternate at suspension.
                // Keep them from evicting each other on every local return.
                _occupied -= size;
                // An earlier TLS holder may still own this chunk after retire().
                // The last release can delete this arena, so do no further work.
                if (_retired) [[unlikely]] {
                    _small_pool.deallocate(chunk, size);
                    unpin(*release);
                    return;
                }
                auto& cached = cache_slot(size);
                if (size <= kSmallCacheLimit) {
                    // A burst of router cancellations reuses these pins on the next batch.
                    // Overflow goes straight to PMR without touching the previous chunk.
                    auto& count = _small_count[size / kAlignment];
                    if (count < kSmallCacheDepth) {
                        chunk->_next = cached;
                        cached = chunk;
                        ++count;
                    } else {
                        _small_pool.deallocate(chunk, size);
                        ++_spare_pins;
                    }
                    maybe_drain(false);
                    return;
                }
                // Keep recently unwound frames in allocation order for the next chain.
                if (cached != nullptr and cached->_size <= kFrameCacheLimit) {
                    const auto slot = (_frame_start + _frame_count) % kFrameCacheDepth;
                    if (_frame_count == kFrameCacheDepth) {
                        // Evict the oldest entry so a previous workload cannot
                        // permanently occupy the entire stack with another size.
                        auto* oldest = _frames[slot];
                        _small_pool.deallocate(oldest, oldest->_size);
                        ++_spare_pins;
                        _frame_start = (_frame_start + 1) % kFrameCacheDepth;
                    } else {
                        ++_frame_count;
                    }
                    _frames[slot] = cached;
                } else if (cached) {
                    _small_pool.deallocate(cached, cached->_size);
                    ++_spare_pins;
                }
                cached = chunk;
            }
            maybe_drain(false);
        }

        /** @brief Deallocates storage returned by @c allocate_as(). */
        template <typename data_t>
        void deallocate_as(data_t* mem_ptr, std::size_t count = 1) noexcept {
            (void)count;
            deallocate(mem_ptr, 0);
        }

    private:

        /// @brief Bind the release context so the final foreign releaser can destroy this storage.
        arena() { _extern_release._owner = this; }

        /// @brief Take the newest predecessor from the non-empty owner-local ring.
        [[nodiscard]] chunk_header* pop_frame() noexcept {
            --_frame_count;
            return _frames[(_frame_start + _frame_count) % kFrameCacheDepth];
        }

        /**
         * @brief Release cache entries before dropping the owner's remaining references.
         * @details A foreign return may destroy the arena immediately after
         * the subtraction. Outstanding chunks retain exactly one pin each.
         */
        void retire() noexcept {
            _retired = true;
            while (_frame_count != 0) {
                auto* frame = pop_frame();
                _small_pool.deallocate(frame, frame->_size);
                ++_spare_pins;
            }
            for (auto& cached : _cached) {
                while (cached) {
                    auto* chunk = cached;
                    cached = chunk->_size <= kSmallCacheLimit ? chunk->_next : nullptr;
                    _small_pool.deallocate(chunk, chunk->_size);
                    ++_spare_pins;
                }
            }
            unpin(_extern_release, std::exchange(_spare_pins, 0) + 1);
        }

        /**
         * @brief Drop references that cannot be reused by an active owner.
         * @param release Owner storage pinned by the chunk or thread.
         * @param count One for a foreign or late return, or all remaining owner pins at retirement.
         * @details Acquire-release ordering makes queued chunks visible before
         * the final releaser drains and destroys the pool.
         */
        static void unpin(extern_release& release, std::size_t count = 1) noexcept {
            if (release._references.fetch_sub(count, std::memory_order_acq_rel) == count)
                delete release._owner;
        }

        /// @brief Rounds @p value up to a multiple of @p alignment (power of two).
        static std::size_t align_up(std::size_t value, std::size_t alignment) noexcept {
            return (value + alignment - 1) & ~(alignment - 1);
        }

        /// @brief Strip the transient marker to recover bytes returned to the pool or occupancy counter.
        static std::size_t chunk_size_of(std::size_t flags) noexcept {
            return flags & ~kTransientFlag;
        }

        /// @brief Whether the chunk was served by @c malloc() (transient).
        static bool is_transient(std::size_t flags) noexcept {
            return (flags & kTransientFlag) != 0;
        }

        /// @brief Per-arena memory limit: application-wide limit divided by the runner count.
        [[nodiscard]] std::size_t arena_limit() const noexcept {
            const auto max = cfg::g_config._max_allocation_size;
            if (max == 0) return 0;
            const auto runners = cfg::g_config._runners_amount;
            return max / (runners == 0 ? 1 : runners);
        }

        /**
         * @brief Whether the arena has reached its limit and the allocation must
         *        be served as a transient malloc (or rejected).
         * @pre An application-wide limit is configured.
         * @return @c true when the limit is reached and the fallback is enabled.
         * @throws std::bad_alloc when the limit is reached and the fallback is disabled.
         */
        [[nodiscard]] ACE_INLINE bool breach_required(std::size_t requested) {
            const auto limit = arena_limit();
            if (requested <= limit and _occupied <= limit - requested) return false;
            if (cfg::g_config._breach_memory_limit) {
                if (not _breach_notified) {
                    _breach_notified = true;
                    std::cerr << "ace: arena limit reached (" << limit
                              << " bytes); falling back to malloc" << std::endl;
                }
                return true;
            }
            throw std::bad_alloc();
        }

        /**
         * @brief Allocate a fresh chunk and pin its owner on a cache miss.
         * @param total Aligned size including the chunk header.
         * @param transient Use malloc instead of the local pool.
         * @return Initialised header holding one lifetime reference.
         * @details Take a pin only after allocation succeeds. The active owner
         * amortizes the atomic update across a batch. A late TLS allocation
         * takes exactly one pin because retirement will not run a second time.
         * @throws std::bad_alloc if the allocation fails.
         */
        [[nodiscard]] ACE_INLINE chunk_header* new_chunk(std::size_t total, bool transient) {
            void* mem = nullptr;
            if (transient) {
                mem = std::malloc(total);
                if (not mem) throw std::bad_alloc();
                []<typename toolkit_t = arena_testing::debug_tools>(auto& owner_release) {
                    if constexpr (is_debug) {
                        owner_release.note_malloc_allocate();
                        toolkit_t::live_system_chunks.fetch_add(1, std::memory_order_relaxed);
                    }
                }(_extern_release);
            } else {
                mem = _small_pool.allocate(total);
                if (mem == nullptr) throw std::bad_alloc();
            }
            auto* chunk = static_cast<chunk_header*>(mem);
            chunk->_release = &_extern_release;
            chunk->_size = transient ? (total | kTransientFlag) : total;
            if (_spare_pins == 0) [[unlikely]] {
                _spare_pins = _retired ? 1 : kPinBatch;
                _extern_release._references.fetch_add(_spare_pins, std::memory_order_relaxed);
            }
            --_spare_pins;
            return chunk;
        }

        /**
         * @brief Decides whether the incoming channel must be drained on this operation.
         * @details With N = max(1, max_allocation_size / occupied_bytes),
         * every N-th operation (allocation or deallocation) drains the channel.
         * With no application-wide limit (0) or with nothing occupied the channel
         * is drained on every allocation operation.
         */
        void maybe_drain(const bool is_alloc) {
            ++_op_counter;
            if (cfg::g_config._max_allocation_size == 0 or _occupied == 0) [[likely]] {
                if (is_alloc) drain_channel();
                return;
            }
            drain_limited();
        }

        /**
         * @brief Check the drain interval when both limit and occupancy are nonzero.
         * @details Occupancy above the limit requires a drain on every operation.
         */
        ACE_NOINLINE void drain_limited() {
            const auto every = cfg::g_config._max_allocation_size / _occupied;
            if (every == 0 or (_op_counter % every) == 0) drain_channel();
        }

        /**
         * @brief Drain pending foreign returns at the configured cadence.
         * @details First accounts for transient chunks freed by foreign threads,
         * then detaches the single return and pending stacks. Stack order is
         * irrelevant because every chunk returns to the same PMR pool.
         */
        ACE_INLINE void drain_channel() {
            [](auto* owner) {
                if constexpr (is_debug)
                    owner->note_drain();
            }(this);
            // The owner is the only consumer. A racing return missed by a
            // snapshot stays published for the next drain, including teardown.
            if (_extern_release._released_bytes.load(std::memory_order_relaxed) != 0)
                _occupied -= _extern_release._released_bytes.exchange(0, std::memory_order_relaxed);
            if (_extern_release._single.load(std::memory_order_relaxed) != nullptr) {
                // Only this consumer clears the pointer. The producer no longer touches the chunk.
                auto* chunk = _extern_release._single.exchange(nullptr, std::memory_order_acquire);
                const auto size = chunk_size_of(chunk->_size);
                _occupied -= size;
                _small_pool.deallocate(chunk, size);
            }
            if (_extern_release._pending.load(std::memory_order_relaxed) != 0)
                drain_pooled();
        }

        /**
         * @brief Detach only the stacks advertised by returning threads.
         * @details Clear the mask before exchanging each head. The release part
         * of each exchange publishes that clear to later producers, while the
         * acquire part makes every detached link visible. A late notification
         * for an already drained stack simply yields an empty list next time.
         */
        ACE_NOINLINE void drain_pooled() noexcept {
            auto mask = _extern_release._pending.exchange(0, std::memory_order_relaxed);
            while (mask != 0) {
                auto& stack = _extern_release._released_chunks[std::countr_zero(mask)].head;
                mask &= mask - 1;
                auto* chunk = stack.exchange(nullptr, std::memory_order_acq_rel);
                while (chunk) {
                    auto* const next = chunk->_next;
                    const auto size = chunk->_size;
                    _occupied -= size;
                    _small_pool.deallocate(chunk, size);
                    chunk = next;
                }
            }
        }

        /**
         * @brief Return retained PMR storage to the system when the arena is destroyed.
         * @details Count each successful upstream allocation, including pool
         * bookkeeping. A rejected request has no matching deallocation.
         */
        struct memory_controller : std::pmr::memory_resource {

            arena* _arena { nullptr };

            explicit memory_controller(arena* arena)
                : _arena(arena) {}

            /**
             * @brief Charge the pool only after the upstream resource supplies storage.
             * @param bytes Size requested by the pool, including internal allocations.
             * @param alignment Alignment required by the pool.
             * @return Storage owned by the pool until its matching deallocation.
             * @throws std::bad_alloc If the upstream request fails. Neither counter changes.
             */
            void* do_allocate(std::size_t bytes, std::size_t alignment) override {
                auto* upstream = [](auto* owner) noexcept {
                    if constexpr (is_debug) {
                        if (std::exchange(owner->_reject_pool, false))
                            return std::pmr::null_memory_resource();
                    }
                    return std::pmr::new_delete_resource();
                }(_arena);
                auto* block = upstream->allocate(bytes, alignment);
                [bytes](auto* owner) {
                    if constexpr (is_debug) {
                        owner->note_pool_allocate(bytes);
                        owner->live_system_chunks.fetch_add(1, std::memory_order_relaxed);
                    }
                }(_arena);
                return block;
            }

            void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override {
                [bytes](auto* owner) {
                    if constexpr (is_debug) {
                        owner->note_pool_deallocate(bytes);
                        owner->live_system_chunks.fetch_sub(1, std::memory_order_relaxed);
                    }
                }(_arena);
                std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
            }

            [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
                return this == &other;
            }
        };

        /// @brief Destructor: returns foreign-freed chunks to the pool; the pool
        ///        itself releases all its blocks to the system on destruction.
        ~arena() {
            drain_channel();
        }

        extern_release _extern_release;                                 ///< Cross-thread release state.
        static constexpr std::size_t kSmallCacheLimit = 64;
        static constexpr std::size_t kSmallCacheDepth = 128; ///< Bound the largest bin to 8 KiB per owner.
        unsigned char _small_count[kSmallCacheLimit / kAlignment + 1] {}; ///< Entry zero belongs to larger frames.
        chunk_header* _cached[kSmallCacheLimit / kAlignment + 1] {}; ///< Free chunks excluded from occupancy.

        /// @brief Select a local exact-size entry, sharing entry zero for larger frames.
        chunk_header*& cache_slot(std::size_t total) noexcept {
            return _cached[total <= kSmallCacheLimit ? total / kAlignment : 0];
        }

        static constexpr std::size_t kFrameCacheLimit = 512;
        static constexpr std::size_t kFrameCacheDepth = 16;
        std::size_t _frame_start {}; ///< Ring index of the oldest cached predecessor.
        std::size_t _frame_count {}; ///< Number of cached predecessors of entry zero.
        chunk_header* _frames[kFrameCacheDepth] {}; ///< Owner-only stack, at most 8 KiB of pooled storage.

        static constexpr std::size_t kPinBatch = 64;                    ///< Amortize atomic increments without reserving any memory.
        std::size_t _spare_pins {};                                     ///< Owner-only references available for reuse, including local evictions.
        std::size_t _occupied { 0 };                                    ///< Bytes in use (pool + transient).
        std::size_t _op_counter { 0 };                                  ///< Allocation/deallocation cadence for draining foreign returns.
        bool _retired { false };                                       ///< Late TLS releases must bypass the cache.
        bool _breach_notified { false };                                ///< One-time breach notice.
        memory_controller _controller { this };                         ///< Backing memory resource.
        std::pmr::unsynchronized_pool_resource _small_pool { &_controller }; ///< Small-buffer pool.
    };

    /**
     * @brief Stateless standard-container allocator backed by the current
     * thread's @c ace::core::arena. Element alignment must not exceed
     * @c arena::kAlignment.
     *
     * @details Allocation uses the calling thread's arena. Deallocation may
     * happen on another thread because every chunk records its owner and is
     * routed back through the arena's external-release channel.
     */
    template <typename data_t>
    struct arena_allocator {
        using value_type = data_t;
        using is_always_equal = std::true_type;
        using propagate_on_container_move_assignment = std::true_type;
        using propagate_on_container_swap = std::true_type;

        arena_allocator() noexcept = default;

        template <typename other_t>
        arena_allocator(const arena_allocator<other_t>&) noexcept {}

        [[nodiscard]] data_t* allocate(std::size_t count) {
            return arena::get_instance().template allocate_as<data_t>(count);
        }

        void deallocate(data_t* ptr, std::size_t count) noexcept {
            arena::get_instance().template deallocate_as<data_t>(ptr, count);
        }

        template <typename other_t>
        [[nodiscard]] bool operator==(const arena_allocator<other_t>&) const noexcept {
            return true;
        }
    };

    /** @brief Debug-only process-wide tracking of live Nukes node storage. */
    struct nukes_node_arena_testing
        : tools::testing_mixin<nukes_node_arena_testing> {
        /// @brief Reject the next node allocation on this thread for deterministic failure tests.
        static void fail_next_node_for_testing() noexcept { _reject_next = true; }

        /// @brief Bytes currently checked out to live Nukes nodes.
        [[nodiscard]] static std::size_t outstanding_bytes() noexcept {
            return _outstanding_bytes.load(std::memory_order_relaxed);
        }

    protected:
        static inline thread_local bool _reject_next = false;
        static inline std::atomic<std::size_t> _outstanding_bytes { 0 }; ///< Bytes in live nodes across threads.

    };

    /**
     * @brief Thread-safe storage backend for Nukes queue nodes.
     *
     * @details Dynamic Nukes queues can be static and therefore outlive a
     * thread-local @c arena. Individual nodes and the reusable pages of
     * task queues use the process new/delete resource so they can be released
     * even after the allocating thread has exited.
     */
    class nukes_node_arena : public nukes_node_arena_testing::debug_tools {
    public:
        /// @brief Allocate independently of TLS lifetime so queued nodes can survive producer exit.
        [[nodiscard]] static void* allocate(
            const std::size_t bytes, const std::size_t alignment)
        {
            []<typename toolkit_t = nukes_node_arena_testing::debug_tools> {
                if constexpr (is_debug) {
                    if (std::exchange(toolkit_t::_reject_next, false)) throw std::bad_alloc();
                }
            }();
            auto* const storage = std::pmr::new_delete_resource()->allocate(bytes, alignment);
            [bytes]<typename toolkit_t = nukes_node_arena_testing::debug_tools> {
                if constexpr (is_debug)
                    toolkit_t::_outstanding_bytes.fetch_add(bytes, std::memory_order_relaxed);
            }();
            return storage;
        }

        /// @brief Release node storage from any thread, including during static teardown.
        static void deallocate(
            void* storage, const std::size_t bytes, const std::size_t alignment) noexcept
        {
            if (not storage)
                return;
            std::pmr::new_delete_resource()->deallocate(storage, bytes, alignment);
            [bytes]<typename toolkit_t = nukes_node_arena_testing::debug_tools> {
                if constexpr (is_debug)
                    toolkit_t::_outstanding_bytes.fetch_sub(bytes, std::memory_order_relaxed);
            }();
        }

    };

    /**
     * @brief Standard allocator adapter for process-lifetime Nukes node storage.
     * @tparam data_t Element type requested by a standard allocator consumer.
     */
    template <typename data_t>
    struct nukes_node_allocator {
        using value_type = data_t;
        using is_always_equal = std::true_type;
        using propagate_on_container_move_assignment = std::true_type;
        using propagate_on_container_swap = std::true_type;

        nukes_node_allocator() noexcept = default;

        template <typename other_t>
        nukes_node_allocator(const nukes_node_allocator<other_t>&) noexcept {}

        [[nodiscard]] data_t* allocate(const std::size_t count) {
            if (count > std::numeric_limits<std::size_t>::max() / sizeof(data_t))
                throw std::bad_array_new_length();
            return static_cast<data_t*>(nukes_node_arena::allocate(
                sizeof(data_t) * count, alignof(data_t)));
        }

        void deallocate(data_t* ptr, const std::size_t count) noexcept {
            nukes_node_arena::deallocate(ptr, sizeof(data_t) * count, alignof(data_t));
        }

        /// @brief Supply explicitly aligned node storage to Nukes without using an owner-thread pool.
        [[nodiscard]] static void* allocate_bytes(
            const std::size_t bytes, const std::size_t alignment)
        {
            return nukes_node_arena::allocate(bytes, alignment);
        }

        /// @brief Return explicitly aligned storage with its original size and alignment.
        static void deallocate_bytes(
            void* storage, const std::size_t bytes, const std::size_t alignment) noexcept
        {
            nukes_node_arena::deallocate(storage, bytes, alignment);
        }

        template <typename other_t>
        [[nodiscard]] bool operator==(const nukes_node_allocator<other_t>&) const noexcept {
            return true;
        }
    };

    /// @brief Install process-lifetime node storage before any framework queue allocates.
    [[nodiscard]] inline bool configure_nukes_node_allocator() noexcept {
        static const bool configured = nukes::detail::nodes::node_allocation::get_instance()
            .template set_allocator<nukes_node_allocator>();
        return configured;
    }

    // Configure before main() and before any framework queue can allocate its
    // dummy node.  Direct Nukes clients must still configure their own backend
    // before their first allocation.
    [[maybe_unused]] inline const bool nukes_node_allocator_configured =
        configure_nukes_node_allocator();

} // namespace ace::core
