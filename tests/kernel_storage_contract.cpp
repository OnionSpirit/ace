#include <ace/ace.h>
#include <ace/services/kernelic.h>

#include <cstdint>

namespace {
struct oversized_parameter { std::uintptr_t words[9]; };
struct alignas(2 * alignof(std::uintptr_t)) over_aligned_parameter { std::uintptr_t word; };
struct throwing_parameter {
    throwing_parameter() = default;
    throwing_parameter(const throwing_parameter&) noexcept(false) {}
};

void prepare_boundary(io_uring_sqe* sqe, std::uintptr_t, std::uintptr_t,
                      std::uintptr_t, std::uintptr_t, std::uintptr_t,
                      std::uintptr_t, std::uintptr_t, std::uintptr_t) noexcept {
    io_uring_prep_nop(sqe);
}

template <typename T>
void prepare(io_uring_sqe* sqe, const T&) noexcept { io_uring_prep_nop(sqe); }
}

// Each negative mode must fail with the corresponding deferred-storage diagnostic.
void kernel_storage_contract(ace::services::kernel_observer* observer) {
#if defined(ACE_KERNEL_STORAGE_OVERSIZED)
    ace::services::kernel_controller::submit(prepare<oversized_parameter>, observer, oversized_parameter {});
#elif defined(ACE_KERNEL_STORAGE_OVERALIGNED)
    ace::services::kernel_controller::submit(prepare<over_aligned_parameter>, observer, over_aligned_parameter {});
#elif defined(ACE_KERNEL_STORAGE_THROWING)
    ace::services::kernel_controller::submit(prepare<throwing_parameter>, observer, throwing_parameter {});
#else
    // Including this header instantiates every existing scalar/pointer wrapper.
    ace::services::kernel_controller::nop(observer);
    // Eight full-width scalars exercise the exact storage-capacity boundary.
    ace::services::kernel_controller::submit(prepare_boundary, observer,
        std::uintptr_t {1}, std::uintptr_t {2}, std::uintptr_t {3}, std::uintptr_t {4},
        std::uintptr_t {5}, std::uintptr_t {6}, std::uintptr_t {7}, std::uintptr_t {8});
#endif
}
