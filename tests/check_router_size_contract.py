"""Verify constexpr empty ownership and large router support up to arena alignment."""

from pathlib import Path
import subprocess
import sys

source = r"""
#include <concepts>
#include <cstdint>
#include <new>
#include <stdexcept>
#include <utility>
#include <ace/core/traits/routing.h>
using base = ace::core::traits::runner_router_handle<int>;
// Empty slots support constant initialization and move without consulting TLS.
static_assert([] {
    ace::core::traits::router_slot<base> first, second;
    auto third = std::move(first);
    second = std::move(third);
    return true;
}());
struct alignas(ALIGNMENT) router : base {
    unsigned char padding[8192];
};
static_assert(sizeof(ace::core::traits::router_slot<base>) == sizeof(void*));
void assign() {
    ace::core::traits::router_slot<base> slot;
#ifdef COPY
    const router value{};
    slot = value;
#else
    slot = router{};
#endif
}
"""


def main():
    root = Path(sys.argv[1])
    include = root / "include"
    nukes = root / "subprojects/nukes/include"
    compiler = sys.argv[2:] + ["-std=c++23", "-fsyntax-only", f"-I{include}", f"-I{nukes}", "-x", "c++", "-"]
    for form in ([], ["-DCOPY"]):
        for alignment in (16, 32):
            result = subprocess.run(compiler + form + [f"-DALIGNMENT={alignment}"], input=source,
                                    text=True, capture_output=True, timeout=30)
            if alignment == 16:
                valid = result.returncode == 0
            else:
                valid = result.returncode != 0 and "router alignment exceeds arena alignment" in result.stderr
            if not valid:
                print(form, alignment, result.stderr)
                return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
