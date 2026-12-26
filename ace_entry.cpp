/**
 * @file ace_entry.cpp
 * @brief Flexible mode: weak main() that bootstraps the runtime.
 *
 * Linked when the framework is built with `-Dace_entry=true`.
 * The weak `main()` allows the user to override with their own `main()`
 * (traditional mode) or rely on it to call their `co_main()` (zero-boilerplate).
 *
 * If the user defines neither `main()` nor `co_main()`, the weak fallback
 * reports the missing entry point and returns 126.
 *
 * If the user defines BOTH `main()` and `co_main()`: the user's `main()`
 * overrides the weak one; `co_main()` is defined but never called → compiles.
 * This is a known limitation of the flexible mode.
 */
#include "ace/ace.h"
#include <cstdlib>

namespace {

/**
 * @brief Publish the process exit code only after successful entry completion.
 * @param argc Number of process arguments passed to co_main.
 * @param argv Process argument storage, valid until the runtime exits.
 * @param out Exit status kept at its failure default if entry fails or is canceled.
 * @return Lazy runtime task that owns and awaits the user entry.
 */
ace::task run_entry(int argc, char** argv, ace::entry_result& out) {
    auto entry = co_main(argc, argv);
    auto state = entry.observe();
    auto result = co_await entry;
    // A failed or canceled entry may yield a default-initialized result.
    // Only a successful co_return is allowed to replace the failure code.
    if (state.finished()) out = result;
    co_return;
}

} // anonymous namespace

ACE_WEAK auto co_main() -> ace::entry {
    std::cerr << "Either 'main()' or 'co_main()' shall be defined\n";
    co_return 126;
}

ACE_WEAK auto co_main(int argc, char** argv) -> ace::entry {
    auto entry = co_main();
    auto state = entry.observe();
    auto result = co_await entry;
    if (state.finished()) co_return result;
    co_return EXIT_FAILURE;
}

ACE_WEAK int main(int argc, char** argv)
{
    ace::entry_result result {EXIT_FAILURE};
    ace::cfg::init();
    ace::schedule(run_entry(argc, argv, result));
    ace::run();
    return result.code;
}
