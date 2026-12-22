"""Verify constexpr empty ownership and compile-time router size checks."""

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
struct router : base {
    unsigned char padding[(ACE_ROUTER_MEM_SIZE) - sizeof(base) + EXTRA];
};
static_assert(sizeof(router) >= (ACE_ROUTER_MEM_SIZE));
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
        for extra in (0, 1):
            result = subprocess.run(compiler + form + [f"-DEXTRA={extra}"], input=source,
                                    text=True, capture_output=True, timeout=30)
            if extra == 0:
                valid = result.returncode == 0
            else:
                valid = result.returncode != 0 and "router size can't be larger" in result.stderr
            if not valid:
                print(form, extra, result.stderr)
                return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
