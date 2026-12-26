/**
 * @file macro.h
 * @brief Shared compile-time constants and alignment macros.
 *
 * @details This header defines platform-agnostic size and alignment helpers
 * used throughout the ACE framework to optimise memory layout and prevent
 * false sharing.
 *
 * | Macro | Value | Purpose |
 * |---|---|---|
 * | @c ACE_BUS_SIZE | @c sizeof(std::size_t) | Native pointer/word size. Used for @c alignas on small fields. |
 * | @c ACE_CACHE_LINE_SIZE | @c hardware_constructive_interference_size | CPU cache line size. |
 * | @c ACE_CACHE_LINE(n) | zero-size struct | Inserts a named cache-line padding marker at position @c n. |
 */
#ifndef ACE_COMMON_TERMS_H
#define ACE_COMMON_TERMS_H

/// @brief Native word size (bytes).  Used as @c alignas value for small fields.
#define ACE_BUS_SIZE sizeof(std::size_t)

/// @brief CPU cache line size in bytes.
/// @details Equal to @c std::hardware_constructive_interference_size.
/// Used to size @c alignas on performance-critical structs.
#define ACE_CACHE_LINE_SIZE std::hardware_constructive_interference_size

/**
 * @brief Insert a named zero-length marker for documenting cache-line layout.
 * @details Used inside @c alignas(ACE_CACHE_LINE_SIZE) structs to visually
 * mark layout sections; the marker itself does not add alignment or padding.
 * @param number  A unique integer suffix to prevent name collisions.
 */
#define ACE_CACHE_LINE(number) [[maybe_unused]] struct {} _ace_cache_line_##number[0] {};

/// @brief An empty placeholder type for template branches that need no payload.
typedef struct {} ACE_EMPTY_TYPE;

/// @brief Message emitted by @c ACE_AWAIT_NODISCARD when the await is missing.
#define ACE_AWAIT_MISSING_MSG "probably 'co_await' operator missing"

/// @brief Marks awaitables whose result must be consumed via @c co_await.
#define ACE_AWAIT_NODISCARD [[nodiscard(ACE_AWAIT_MISSING_MSG)]]

/// @brief Static-assert message for incompatible @c compose / @c operator>> operands.
#define ACE_INCOMPATIBLE_COMPOSE_ERROR "Receiver's (Right Operand) input does not compatible with Sender's (Left Operand) return type"

#if defined(__GNUC__) || defined(__clang__)
/// @brief Request call-site expansion for hot helpers on GCC and Clang.
#define ACE_INLINE inline __attribute__((always_inline))
#elif defined(_MSC_VER)
/// @brief Request call-site expansion for hot helpers on MSVC.
#define ACE_INLINE __forceinline
#else
/// @brief Preserve header-only linkage when no force-inline annotation is available.
#define ACE_INLINE inline
#endif

/**
 * @brief Keep a function call out of the caller's generated body.
 * @details Expands to the compiler's no-inline annotation when supported.
 */
#if defined(_MSC_VER)
#define ACE_NOINLINE __declspec(noinline)
#elif defined(__clang__) || defined(__GNUC__)
#define ACE_NOINLINE __attribute__((noinline))
#else
#define ACE_NOINLINE
#endif

/**
 * @brief Mark a function as infrequently executed where the compiler supports it.
 * @details GCC and Clang use this hint for optimisation and code placement.
 * MSVC has no equivalent function annotation, so its expansion is empty.
 */
#if defined(_MSC_VER)
#define ACE_COLD
#elif defined(__clang__) || defined(__GNUC__)
#define ACE_COLD __attribute__((cold))
#else
#define ACE_COLD
#endif

#if defined(__GNUC__) || defined(__clang__)
/// @brief Weak symbol attribute (GCC/Clang) — allows user override of @c main().
#define ACE_WEAK __attribute__((weak))
#elif defined(_MSC_VER)
/// @brief Select the MSVC weak-definition annotation for the injected entry point.
#define ACE_WEAK __declspec(selectany)
#else
/// @brief Keep the declaration portable when no weak-definition annotation is available.
#define ACE_WEAK
#endif

/// @brief Maximum number of chunks an @c io::buffer may keep assembled.
#define ACE_IO_BUFFER_CHUNK_LIMIT 16

#ifndef NDEBUG
/// @brief @c true in debug builds (NDEBUG is not defined).
inline constexpr bool is_debug = true;
#else
/// @brief @c false in release builds (NDEBUG is defined).
inline constexpr bool is_debug = false;
#endif

#endif // ACE_COMMON_TERMS_H
