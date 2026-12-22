#include <ace/ace.h>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

// Exercises a returned exit code and exceptions before and after suspension.
#ifdef ACE_TEST_ENTRY_NOARG
auto co_main() -> ace::entry {
    const char* mode = std::getenv("ACE_TEST_ENTRY_CASE");
    if (mode != nullptr and std::string_view(mode) != "result") {
        if (std::string_view(mode) == "delayed_failure") co_await ace::suspend{};
        throw std::runtime_error("co_main test failure");
    }
    co_return 37;
}
#else
auto co_main(int argc, char** argv) -> ace::entry {
    if (argc > 1) {
        if (std::string_view(argv[1]) == "delayed") co_await ace::suspend{};
        throw std::runtime_error("co_main test failure");
    }
    co_return 37;
}
#endif
