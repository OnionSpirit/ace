#include <ace/ace.h>
#include <ace/io.h>
#include <concepts>
#include <string>
#include <vector>

namespace {
template <typename T>
concept buffer_convertible = requires(const ace::io::buffer& buffer) {
    { buffer.template as<T>() } -> std::same_as<T>;
};

// Unsupported conversions must be rejected during overload resolution, not return empty values.
static_assert(!buffer_convertible<int>);
static_assert(!buffer_convertible<std::vector<int>>);
static_assert(buffer_convertible<std::string>);
static_assert(buffer_convertible<std::vector<std::byte>>);
}

int main() {
    ace::io::buffer buffer;
    buffer.append("a");
    buffer.append("b");
    const auto bytes = buffer.as<std::vector<std::byte>>();
    return buffer.as<std::string>() == "ab"
        && bytes == std::vector<std::byte>{std::byte{'a'}, std::byte{'b'}} ? 0 : 1;
}
