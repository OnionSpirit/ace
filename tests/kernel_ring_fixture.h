#ifndef ACE_TEST_KERNEL_RING_FIXTURE_H
#define ACE_TEST_KERNEL_RING_FIXTURE_H
#include <ace/services/kernelic.h>
#include <array>
#include <cstring>
#include <sys/mman.h>

/** @brief Small in-memory SQ/CQ used to control completion order without kernel I/O. */
struct kernel_ring_fixture {
    using controller = ace::services::kernel_controller;
    static constexpr unsigned capacity = 8;
    static inline thread_local io_uring* active = nullptr;
    static int initialize(unsigned, io_uring* ring, io_uring_params*) {
        std::memset(ring, 0, sizeof(*ring));
        ring->ring_fd = -1;
        auto* storage = static_cast<unsigned*>(::mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (storage == MAP_FAILED) return -ENOMEM;
        auto& sq = ring->sq;
        auto& cq = ring->cq;
        sq.ring_ptr = storage;
        cq.ring_ptr = storage;
        sq.ring_sz = cq.ring_sz = 4096;
        sq.khead = storage;
        sq.ktail = storage + 1;
        sq.kring_mask = storage + 2;
        sq.kring_entries = storage + 3;
        sq.kflags = storage + 4;
        sq.kdropped = storage + 5;
        sq.array = storage + 16;
        sq.ring_mask = capacity - 1;
        sq.ring_entries = capacity;
        *sq.kring_mask = capacity - 1;
        *sq.kring_entries = capacity;
        sq.sqes = static_cast<io_uring_sqe*>(::mmap(nullptr, capacity * sizeof(io_uring_sqe),
            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (sq.sqes == MAP_FAILED) {
            ::munmap(storage, 4096);
            return -ENOMEM;
        }
        cq.khead = storage + 6;
        cq.ktail = storage + 7;
        cq.kring_mask = storage + 8;
        cq.kring_entries = storage + 9;
        cq.koverflow = storage + 10;
        cq.kflags = storage + 11;
        cq.cqes = reinterpret_cast<io_uring_cqe*>(storage + 256);
        cq.ring_mask = capacity - 1;
        cq.ring_entries = capacity;
        *cq.kring_mask = capacity - 1;
        *cq.kring_entries = capacity;
        active = ring;
        return 0;
    }
    kernel_ring_fixture() { controller::set_queue_init_for_testing(initialize); }
    ~kernel_ring_fixture() {
        controller::set_queue_init_for_testing(nullptr);
        active = nullptr;
    }
    static io_uring_sqe submitted(unsigned index) { return active->sq.sqes[index % capacity]; }
    static void consume() {
        auto& sq = active->sq;
        *sq.khead = sq.sqe_tail;
        *sq.ktail = sq.sqe_tail;
        sq.sqe_head = sq.sqe_tail;
    }
    static void complete(const io_uring_sqe& sqe, int result, unsigned flags = 0) {
        auto& cq = active->cq;
        auto& event = cq.cqes[*cq.ktail % capacity];
        event.user_data = sqe.user_data;
        event.res = result;
        event.flags = flags;
        ++*cq.ktail;
    }
};
#endif
