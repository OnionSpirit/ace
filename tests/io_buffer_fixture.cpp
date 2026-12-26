#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <ace/core/arena.h>
#include <ace/io.h>

struct io_buffer_fixture : ::testing::Test {};

struct counted_text {
    std::string_view text;
    int& calls;
};

template<>
struct std::formatter<counted_text> : std::formatter<std::string_view> {
    auto format(const counted_text& value, std::format_context& context) const {
        ++value.calls;
        return std::formatter<std::string_view>::format(value.text, context);
    }
};

namespace {

struct recording_output_link final : ace::io::link {
    std::vector<std::vector<std::byte>> writes;

protected:
    void output_action(ace::io::buffer&& buffer) override {
        writes.push_back(buffer.as<std::vector<std::byte>>());
    }

    ace::promise<int> input_action(void*, std::size_t) override { co_return 0; }
};

} // namespace

// Verifies that expand() allocates writable storage.
TEST_F(io_buffer_fixture, buffer_expand) {
    ace::io::buffer buffer;
    EXPECT_NE(nullptr, buffer.expand(64));
}

// Verifies that repeated expand() calls contribute their full sizes to len().
TEST_F(io_buffer_fixture, buffer_expand_multiple) {
    ace::io::buffer buffer;
    buffer.expand(32);
    buffer.expand(64);
    buffer.expand(128);
    EXPECT_EQ(32u + 64u + 128u, buffer.len());
}

// Verifies that payload-plus-header overflow is rejected before allocation.
TEST_F(io_buffer_fixture, buffer_expand_overflow) {
    ace::io::buffer buffer;

    // A wrapped allocation would create a small chunk with a falsely enormous
    // iov_len, so both the exception and unchanged logical length matter.
    EXPECT_THROW(
        static_cast<void>(buffer.expand(std::numeric_limits<std::size_t>::max())),
        std::bad_alloc);
    EXPECT_EQ(0u, buffer.len());
}

// Verifies that string-view appends preserve order when converted to a string.
TEST_F(io_buffer_fixture, buffer_append_and_as_string) {
    ace::io::buffer buffer;
    buffer.append("hello");
    buffer.append(" world");
    EXPECT_EQ("hello world", buffer.as<std::string>());
}

// Verifies that clear() releases all chunks and resets the logical length.
TEST_F(io_buffer_fixture, buffer_clear) {
    ace::io::buffer buffer;
    buffer.append("test data");
    EXPECT_GT(buffer.len(), 0u);
    buffer.clear();
    EXPECT_EQ(0u, buffer.len());
}

// Verifies that clone() makes an independent full-data copy.
TEST_F(io_buffer_fixture, buffer_clone) {
    ace::io::buffer buffer;
    buffer.append("original");
    auto clone = buffer.clone();
    EXPECT_EQ("original", clone.as<std::string>());
    EXPECT_EQ(buffer.len(), clone.len());
}

// Verifies that move construction transfers all chunks and empties the source.
TEST_F(io_buffer_fixture, buffer_move) {
    ace::io::buffer source;
    source.append("data");
    const std::size_t original_length = source.len();
    ASSERT_GT(original_length, 0u);

    ace::io::buffer destination(std::move(source));
    EXPECT_EQ(original_length, destination.len());
    EXPECT_EQ(0u, source.len());
}

// Verifies that the std::formatter specialization emits buffer payload data.
TEST_F(io_buffer_fixture, buffer_formatter) {
    ace::io::buffer buffer;
    buffer.append("test");
    const auto formatted = std::format("{}", buffer);
    EXPECT_NE(std::string::npos, formatted.find("test"));
}

// Verifies that formatted append writes all substituted values.
TEST_F(io_buffer_fixture, buffer_append_format) {
    ace::io::buffer buffer;
    buffer.append("value={} id={}", 42, 7);
    EXPECT_EQ("value=42 id=7", buffer.as<std::string>());
}

// Verifies that append(first,last) copies the complete raw byte range.
TEST_F(io_buffer_fixture, buffer_append_raw) {
    int data[] = {10, 20, 30};
    ace::io::buffer buffer;
    buffer.append(static_cast<void*>(data), static_cast<void*>(data + 3));
    EXPECT_EQ(sizeof(data), buffer.len());
    EXPECT_EQ(sizeof(data), buffer.as<std::vector<std::byte>>().size());
}

// Verifies that appending a POD vector uses its byte size rather than element count.
TEST_F(io_buffer_fixture, buffer_append_vector) {
    const std::vector<int> values = {1, 2, 3, 4};
    ace::io::buffer buffer;
    buffer.append(values);
    EXPECT_EQ(values.size() * sizeof(int), buffer.len());
}

// Verifies that appending a fixed POD array copies every element byte.
TEST_F(io_buffer_fixture, buffer_append_array) {
    const std::array<int, 3> values = {5, 6, 7};
    ace::io::buffer buffer;
    buffer.append(values);
    EXPECT_EQ(values.size() * sizeof(int), buffer.len());
}

// Verifies byte-length calculation for a fixed-extent POD span.
TEST_F(io_buffer_fixture, buffer_append_span_fixed) {
    std::array<int, 3> values = {8, 9, 10};
    std::span<int, 3> span(values);
    ace::io::buffer buffer;
    buffer.append(span);
    EXPECT_EQ(3 * sizeof(int), buffer.len());
}

// Verifies runtime byte-length calculation for a dynamic-extent POD span.
TEST_F(io_buffer_fixture, buffer_append_span_dynamic) {
    std::vector<int> values = {11, 12};
    std::span<int> span(values);
    ace::io::buffer buffer;
    EXPECT_TRUE(buffer.append(span));
    EXPECT_EQ(values.size() * sizeof(int), buffer.len());
}

// Verifies zero, exact limits and overflow without constructing an invalid span.
TEST_F(io_buffer_fixture, checked_typed_byte_count_boundaries) {
    using ace::io::detail::checked_byte_count;
    constexpr auto max_bytes = std::numeric_limits<std::size_t>::max();
    constexpr auto max_words = max_bytes / sizeof(std::uint64_t);

    // One-byte elements use the entire size_t range. A wider element type
    // reaches its last representable count before the first wrapping product.
    EXPECT_EQ(0u, checked_byte_count<std::uint64_t>(0));
    EXPECT_EQ(max_bytes, checked_byte_count<std::byte>(max_bytes));
    EXPECT_EQ(max_words * sizeof(std::uint64_t), checked_byte_count<std::uint64_t>(max_words));
    EXPECT_FALSE(checked_byte_count<std::uint64_t>(max_words + 1).has_value());

    // The configured limit must reject the first count whose full byte range
    // cannot fit the SQE, even when that product still fits in size_t.
    constexpr auto sqe_max = ace::services::kernel_controller::max_io_length;
    constexpr auto sqe_words = sqe_max / sizeof(std::uint32_t);
    EXPECT_EQ(sqe_max, checked_byte_count<std::byte>(sqe_max, sqe_max));
    EXPECT_EQ(sqe_words * sizeof(std::uint32_t), checked_byte_count<std::uint32_t>(sqe_words, sqe_max));
    EXPECT_FALSE(checked_byte_count<std::uint32_t>(sqe_words + 1, sqe_max).has_value());
}

// Verifies byte content and order for typed append and prepend across container families.
TEST_F(io_buffer_fixture, buffer_typed_append_and_prepend_copy_bytes) {
    const std::vector<std::uint16_t> vector {0x1234, 0xABCD};
    const std::array<std::uint32_t, 2> array {0xABCDEF01, 0xA6543210};
    const std::span fixed(array);
    const std::span<const std::uint16_t> dynamic(vector);
    ace::io::buffer buffer;
    ASSERT_TRUE(buffer.append(vector));
    ASSERT_TRUE(buffer.prepend(array));
    ASSERT_TRUE(buffer.append(fixed));
    ASSERT_TRUE(buffer.prepend(dynamic));

    // Compare object representations so embedded zero bytes and byte order
    // never affect the expected data.
    std::vector<std::byte> expected;
    const auto vector_bytes = std::as_bytes(dynamic);
    const auto array_bytes = std::as_bytes(fixed);
    for (const auto bytes : {vector_bytes, std::span<const std::byte>(array_bytes),
                            vector_bytes, std::span<const std::byte>(array_bytes)})
        expected.insert(expected.end(), bytes.begin(), bytes.end());
    EXPECT_EQ(expected, buffer.as<std::vector<std::byte>>());
}

// Verifies empty typed containers preserve existing payload and contribute zero bytes.
TEST_F(io_buffer_fixture, buffer_typed_empty_ranges_preserve_payload) {
    const std::vector<std::uint16_t> vector;
    const std::array<std::uint32_t, 0> array;
    const std::span fixed(array);
    const std::span<const std::uint64_t> dynamic;
    ace::io::buffer buffer;
    ASSERT_TRUE(buffer.append("existing"));

    // Empty ranges may have null data pointers, so these calls also exercise
    // the case in which there is no object representation to copy.
    EXPECT_TRUE(buffer.append(vector));
    EXPECT_TRUE(buffer.append(array));
    EXPECT_TRUE(buffer.append(fixed));
    EXPECT_TRUE(buffer.append(dynamic));
    EXPECT_TRUE(buffer.prepend(vector));
    EXPECT_TRUE(buffer.prepend(array));
    EXPECT_TRUE(buffer.prepend(fixed));
    EXPECT_TRUE(buffer.prepend(dynamic));
    EXPECT_EQ(8u, buffer.len());
    EXPECT_EQ("existing", buffer.as<std::string>());
}

// Verifies that typed link writes emit exactly the bytes of each vector and array.
TEST_F(io_buffer_fixture, link_write_typed_vector_and_array) {
    recording_output_link link;
    const std::vector<std::uint16_t> vector {0x1234, 0xAB00};
    const std::array<std::uint32_t, 2> array {0xABCD0001, 0xA6543210};

    link.write(vector);
    link.write(array);

    // Object representations account for host byte order and include zero bytes.
    const auto vector_bytes = std::as_bytes(std::span(vector));
    const auto array_bytes = std::as_bytes(std::span(array));
    ASSERT_EQ(2u, link.writes.size());
    EXPECT_EQ(std::vector<std::byte>(vector_bytes.begin(), vector_bytes.end()), link.writes[0]);
    EXPECT_EQ(std::vector<std::byte>(array_bytes.begin(), array_bytes.end()), link.writes[1]);
}

// Verifies that fixed and dynamic spans write only the selected elements.
TEST_F(io_buffer_fixture, link_write_typed_spans) {
    recording_output_link link;
    const std::array<std::uint32_t, 9> storage {0xABCDEF01, 0xA6543210, 0xA0B0C0D0,
                                                1, 2, 3, 4, 5, 6};
    const auto fixed = std::span(storage).first<2>();
    const std::span<const std::uint32_t> dynamic(storage.data() + 1, 2);

    link.write(fixed);
    link.write(dynamic);

    // The backing array includes bytes past each view, so submitting those
    // bytes would be observable even if no out-of-bounds access occurred.
    const auto fixed_bytes = std::as_bytes(fixed);
    const auto dynamic_bytes = std::as_bytes(dynamic);
    ASSERT_EQ(2u, link.writes.size());
    EXPECT_EQ(std::vector<std::byte>(fixed_bytes.begin(), fixed_bytes.end()), link.writes[0]);
    EXPECT_EQ(std::vector<std::byte>(dynamic_bytes.begin(), dynamic_bytes.end()), link.writes[1]);
}

// Verifies that an empty typed range never dispatches an output action.
TEST_F(io_buffer_fixture, link_write_typed_empty_ranges) {
    recording_output_link link;
    const std::vector<std::uint16_t> vector;
    const std::array<std::uint32_t, 0> array;
    const std::array<std::uint16_t, 1> storage {42};
    const auto fixed = std::span(storage).first<0>();
    const std::span<const std::uint32_t> dynamic;

    // Cover both null data and an empty view into live storage.
    link.write(vector);
    link.write(array);
    link.write(fixed);
    link.write(dynamic);
    EXPECT_TRUE(link.writes.empty());
}

// Verifies that a typed write propagates allocation failure before dispatching output.
TEST_F(io_buffer_fixture, link_write_typed_allocation_failure) {
    struct configuration_scope {
        std::size_t limit = ace::cfg::g_config._max_allocation_size;
        bool breach = ace::cfg::g_config._breach_memory_limit;
        ~configuration_scope() {
            ace::cfg::g_config._max_allocation_size = limit;
            ace::cfg::g_config._breach_memory_limit = breach;
        }
    } restore;
    recording_output_link link;
    const std::vector<std::uint16_t> vector {0x1234};
    const std::array<std::uint32_t, 1> array {0xABCDEF01};
    const std::span span(array);

    // Reject the buffer arena allocation without changing the source containers.
    ace::cfg::g_config._max_allocation_size = 1;
    ace::cfg::g_config._breach_memory_limit = false;
    EXPECT_THROW(link.write(vector), std::bad_alloc);
    EXPECT_THROW(link.write(array), std::bad_alloc);
    EXPECT_THROW(link.write(span), std::bad_alloc);
    EXPECT_TRUE(link.writes.empty());
}

// Verifies that formatted prepend inserts a chunk before existing payload.
TEST_F(io_buffer_fixture, buffer_prepend_format) {
    ace::io::buffer buffer;
    buffer.append("world");
    buffer.prepend("hello ");
    EXPECT_EQ("hello world", buffer.as<std::string>());
    // Exercise the formatting overload with a nonempty argument pack and an lvalue.
    int id = 42;
    ASSERT_TRUE(buffer.prepend("[{:04}] ", id));
    EXPECT_EQ("[0042] hello world", buffer.as<std::string>());
}

// Short formatted chunks fit in one pass. Longer chunks must never be truncated.
TEST_F(io_buffer_fixture, format_boundaries_and_clone) {
    for (const std::size_t length : {0u, 1u, 127u, 128u, 129u, 4096u}) {
        std::string text(length, 'x');
        if (length > 1) text[length / 2] = '\0';
        int calls = 0;
        ace::io::buffer buffer;
        ASSERT_TRUE(buffer.append("{}", counted_text{text, calls}));
        // A separate sizing pass would double the work for every short message.
        if (length <= 128) {
            EXPECT_EQ(1, calls);
        }
        ASSERT_TRUE(buffer.prepend("[{:04}]", 42));
        auto copy = buffer.clone();
        EXPECT_EQ("[0042]" + text, copy.as<std::string>());
        EXPECT_EQ(copy.len(), buffer.len());
        ASSERT_NE(nullptr, buffer.assemble());
        EXPECT_FALSE(buffer.append("{}", 7));
        buffer.disassemble();
        EXPECT_EQ("[0042]" + text, buffer.as<std::string>());
    }
}

// Verifies that string-view prepend preserves the expected payload order.
TEST_F(io_buffer_fixture, buffer_prepend_string_view) {
    ace::io::buffer buffer;
    buffer.append("bar");
    buffer.prepend(std::string_view("foo"));
    EXPECT_EQ("foobar", buffer.as<std::string>());
}

// Verifies that raw bytes can be prepended without changing the trailing payload.
TEST_F(io_buffer_fixture, buffer_prepend_raw) {
    const int header = 0xDEAD;
    ace::io::buffer buffer;
    buffer.append("data");
    const auto* first = &header;
    const auto* last = reinterpret_cast<const char*>(&header) + sizeof(header);
    buffer.prepend(first, last);
    EXPECT_EQ(sizeof(header) + 4, buffer.len());
}

// Verifies that each appendln() call adds exactly one trailing newline.
TEST_F(io_buffer_fixture, buffer_appendln) {
    ace::io::buffer buffer;
    buffer.appendln("first");
    buffer.appendln("second");
    EXPECT_EQ("first\nsecond\n", buffer.as<std::string>());
}

// Verifies that assemble() exposes one iovec per appended chunk.
TEST_F(io_buffer_fixture, buffer_assemble) {
    ace::io::buffer buffer;
    buffer.append("chunk1");
    buffer.append("chunk2");
    msghdr* header = buffer.assemble();
    ASSERT_NE(nullptr, header);
    EXPECT_EQ(2u, header->msg_iovlen);
    EXPECT_NE(nullptr, header->msg_iov);
}

// Verifies that repeated assemble() calls reuse the same message header metadata.
TEST_F(io_buffer_fixture, buffer_assemble_once) {
    ace::io::buffer buffer;
    buffer.append("data");
    msghdr* first = buffer.assemble();
    msghdr* second = buffer.assemble();

    // Pointer identity confirms the effect-once guard did not allocate a
    // second iovec array that would be leaked or freed independently.
    EXPECT_EQ(first, second);
    EXPECT_EQ(first->msg_iovlen, second->msg_iovlen);
}

// Verifies that disassemble() permits rebuilding metadata for the same chunks.
TEST_F(io_buffer_fixture, buffer_disassemble) {
    ace::io::buffer buffer;
    buffer.append("data");
    buffer.assemble();
    buffer.disassemble();
    msghdr* header = buffer.assemble();
    ASSERT_NE(nullptr, header);
    EXPECT_EQ(1u, header->msg_iovlen);
}

// Verifies that shape() reduces a tail reservation to the actual byte count.
TEST_F(io_buffer_fixture, buffer_shape) {
    ace::io::buffer buffer;
    buffer.expand(100);
    EXPECT_EQ(100u, buffer.len());
    buffer.shape(30);
    EXPECT_EQ(30u, buffer.len());
}

// Verifies that shaping a sole chunk preserves its retained prefix data.
TEST_F(io_buffer_fixture, buffer_shape_single) {
    ace::io::buffer buffer;
    buffer.append("hello world");
    buffer.shape(5);
    EXPECT_EQ(5u, buffer.len());
    EXPECT_EQ("hello", buffer.as<std::string>());
}

// Verifies that binary conversion returns the exact payload bytes in order.
TEST_F(io_buffer_fixture, buffer_as_bytes) {
    ace::io::buffer buffer;
    buffer.append("ab");
    const auto bytes = buffer.as<std::vector<std::byte>>();
    ASSERT_EQ(2u, bytes.size());
    EXPECT_EQ(std::byte('a'), bytes[0]);
    EXPECT_EQ(std::byte('b'), bytes[1]);
}

// Verifies that move assignment transfers chunks and empties the source buffer.
TEST_F(io_buffer_fixture, buffer_move_assign) {
    ace::io::buffer source;
    source.append("movable");
    const std::size_t original_length = source.len();
    ace::io::buffer destination;
    destination = std::move(source);
    EXPECT_EQ(original_length, destination.len());
    EXPECT_EQ(0u, source.len());
}

// Verifies move assignment releases an assembled destination before taking source chunks.
TEST_F(io_buffer_fixture, buffer_move_assign_releases_assembled_destination) {
    std::thread([] {
        auto& arena = ace::core::arena::get_instance();
        const auto baseline = arena.stats().in_use_bytes;
        {
            ace::io::buffer source;
            EXPECT_TRUE(source.append(std::string_view("new")));
            EXPECT_TRUE(source.append(std::string_view(" payload")));
            const auto source_bytes = arena.stats().in_use_bytes;

            ace::io::buffer destination;
            EXPECT_TRUE(destination.append(std::string_view("old")));
            EXPECT_TRUE(destination.append(std::string_view(" content")));
            ASSERT_NE(nullptr, destination.assemble()->msg_iov);
            EXPECT_GT(arena.stats().in_use_bytes, source_bytes);

            destination = std::move(source);
            // Only source storage should remain after the replaced chunks and
            // assembled iovec array have been released.
            EXPECT_EQ(source_bytes, arena.stats().in_use_bytes);
            EXPECT_EQ(0u, source.len());
            EXPECT_EQ("new payload", destination.as<std::string>());
            const auto* header = destination.assemble();
            ASSERT_NE(nullptr, header->msg_iov);
            EXPECT_EQ(2u, header->msg_iovlen);
        }
        // The arena delta detects storage that became unreachable during assignment.
        EXPECT_EQ(baseline, arena.stats().in_use_bytes);
    }).join();
}

// Verifies assigning an empty source releases all previously owned destination storage.
TEST_F(io_buffer_fixture, buffer_move_assign_empty_source_releases_destination) {
    std::thread([] {
        auto& arena = ace::core::arena::get_instance();
        const auto baseline = arena.stats().in_use_bytes;
        {
            ace::io::buffer source;
            ace::io::buffer destination;
            EXPECT_TRUE(destination.append(std::string_view("old")));
            ASSERT_NE(nullptr, destination.assemble()->msg_iov);

            destination = std::move(source);
            EXPECT_EQ(0u, destination.len());
            EXPECT_EQ(0u, source.len());
            // An empty replacement must still dispose of the old chunk and iovec array.
            EXPECT_EQ(baseline, arena.stats().in_use_bytes);
        }
        EXPECT_EQ(baseline, arena.stats().in_use_bytes);
    }).join();
}

// Verifies self-move preserves the payload, assembled metadata, and arena ownership.
TEST_F(io_buffer_fixture, buffer_self_move_assign_preserves_state) {
    std::thread([] {
        auto& arena = ace::core::arena::get_instance();
        const auto baseline = arena.stats().in_use_bytes;
        {
            ace::io::buffer buffer;
            EXPECT_TRUE(buffer.append(std::string_view("first")));
            EXPECT_TRUE(buffer.append(std::string_view(" second")));
            const auto* header = buffer.assemble();
            ASSERT_NE(nullptr, header->msg_iov);
            const auto* iovecs = header->msg_iov;
            const auto allocated = arena.stats().in_use_bytes;

            auto& self = buffer;
            buffer = std::move(self);
            // A self-move must leave both data and the already assembled view valid.
            EXPECT_EQ("first second", buffer.as<std::string>());
            EXPECT_EQ(2u, buffer.assemble()->msg_iovlen);
            EXPECT_EQ(iovecs, buffer.assemble()->msg_iov);
            EXPECT_EQ(allocated, arena.stats().in_use_bytes);
        }
        EXPECT_EQ(baseline, arena.stats().in_use_bytes);
    }).join();
}

// Verifies oversize shape rejects before reading past the tail and preserves all chunks.
TEST_F(io_buffer_fixture, buffer_shape_rejects_growth_without_mutation) {
    for (const bool multiple : {false, true}) {
        ace::io::buffer buffer;
        if (multiple) { ASSERT_TRUE(buffer.append("head:")); }
        ASSERT_TRUE(buffer.append("tail"));
        const auto original = buffer.as<std::string>();
        const auto allocated = ace::core::arena::get_instance().stats().in_use_bytes;
        // SIZE_MAX also proves validation precedes payload-plus-header allocation.
        for (const auto length : {std::size_t(5), std::numeric_limits<std::size_t>::max()}) {
            EXPECT_THROW(buffer.shape(length), std::out_of_range);
            EXPECT_EQ(original, buffer.as<std::string>());
            EXPECT_EQ(original.size(), buffer.len());
            EXPECT_EQ(allocated, ace::core::arena::get_instance().stats().in_use_bytes);
        }
    }
}

// Verifies every assembled shape is rejected without invalidating published iovec pointers.
TEST_F(io_buffer_fixture, buffer_shape_rejects_assembled_and_allows_disassembled) {
    ace::io::buffer buffer;
    ASSERT_TRUE(buffer.append("head:"));
    ASSERT_TRUE(buffer.append("tail"));
    auto* header = buffer.assemble();
    auto* vectors = header->msg_iov;
    void* tail = vectors[1].iov_base;
    for (const auto length : {0u, 2u, 4u, 5u}) {
        EXPECT_THROW(buffer.shape(length), std::logic_error);
        ASSERT_EQ(vectors, header->msg_iov);
        ASSERT_EQ(tail, vectors[1].iov_base);
        EXPECT_EQ(4u, vectors[1].iov_len);
        EXPECT_EQ("head:tail", buffer.as<std::string>());
    }
    buffer.disassemble();
    buffer.shape(2);
    EXPECT_EQ("head:ta", buffer.as<std::string>());
    EXPECT_EQ(7u, buffer.len());
    EXPECT_EQ(2u, buffer.assemble()->msg_iov[1].iov_len);
}

// Verifies empty/equal/zero shapes and repeated shrinking preserve lengths and links.
TEST_F(io_buffer_fixture, buffer_shape_boundary_lengths_and_links) {
    ace::io::buffer empty;
    EXPECT_NO_THROW(empty.shape(0));
    // Retain the existing empty-buffer no-op contract, even without a tail.
    EXPECT_NO_THROW(empty.shape(5));
    EXPECT_EQ(0u, empty.len());
    for (const bool multiple : {false, true}) {
        ace::io::buffer buffer;
        if (multiple) { ASSERT_TRUE(buffer.prepend("head:")); }
        ASSERT_TRUE(buffer.append("tail"));
        buffer.shape(4);
        EXPECT_EQ(multiple ? "head:tail" : "tail", buffer.as<std::string>());
        buffer.shape(2);
        EXPECT_EQ(multiple ? "head:ta" : "ta", buffer.as<std::string>());
        buffer.shape(0);
        EXPECT_EQ(multiple ? "head:" : "", buffer.as<std::string>());
        EXPECT_EQ(multiple ? 5u : 0u, buffer.len());
        ASSERT_TRUE(buffer.append("end"));
        EXPECT_EQ(multiple ? "head:end" : "end", buffer.as<std::string>());
    }
}

// Verifies failed replacement allocation leaves shape data, links, and arena accounting unchanged.
TEST_F(io_buffer_fixture, buffer_shape_allocation_failure_is_transactional) {
    struct configuration_scope {
        std::size_t limit = ace::cfg::g_config._max_allocation_size;
        bool breach = ace::cfg::g_config._breach_memory_limit;
        ~configuration_scope() {
            ace::cfg::g_config._max_allocation_size = limit;
            ace::cfg::g_config._breach_memory_limit = breach;
        }
    } restore;
    ace::io::buffer buffer;
    ASSERT_TRUE(buffer.append("head:"));
    ASSERT_TRUE(buffer.append("tail"));
    const auto allocated = ace::core::arena::get_instance().stats().in_use_bytes;
    ace::cfg::g_config._max_allocation_size = 1;
    ace::cfg::g_config._breach_memory_limit = false;
    EXPECT_THROW(buffer.shape(2), std::bad_alloc);
    EXPECT_EQ(allocated, ace::core::arena::get_instance().stats().in_use_bytes);
    EXPECT_EQ(9u, buffer.len());
    EXPECT_EQ("head:tail", buffer.as<std::string>());
    ace::cfg::g_config._max_allocation_size = restore.limit;
    ace::cfg::g_config._breach_memory_limit = restore.breach;
    buffer.shape(2);
    EXPECT_EQ("head:ta", buffer.as<std::string>());
}

// Verifies binary conversions and independent clones before and after assembly.
TEST_F(io_buffer_fixture, binary_conversions_and_clone_across_chunks) {
    for (int count : {0, 1, 64}) {
        ace::io::buffer buffer;
        std::string expected;
        for (int i = 0; i < count; ++i) {
            const std::string part {char(i), '\0', char(255)};
            buffer.append(std::string_view(part));
            expected += part;
        }
        if (count > 1) {
            buffer.prepend("prefix");
            expected.insert(0, "prefix");
            auto* tail = static_cast<char*>(buffer.expand(8));
            tail[0] = '!';
            buffer.shape(1);
            expected += '!';
            buffer.assemble();
        }
        auto copy = buffer.clone();
        EXPECT_EQ(expected, buffer.as<std::string>());
        const auto* begin = reinterpret_cast<const std::byte*>(expected.data());
        EXPECT_EQ(std::vector<std::byte>(begin, begin + expected.size()),
                  buffer.as<std::vector<std::byte>>());
        buffer = ace::io::buffer{};
        EXPECT_EQ(expected, copy.as<std::string>());
    }
}
