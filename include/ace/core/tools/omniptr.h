/**
 * @file omniptr.h
 * @brief Type-agnostic pointer storing one of several allowed pointer types.
 *
 * @details Used across ACE as @c omni_node (pool node types) and
 * @c omni_runner (runner pool types) to carry pointers of different concrete
 * types through shared machinery without templates.  Type safety is enforced
 * at the point of conversion via the @c is_contained constraint.
 */
#ifndef ACE_OMNIPTR_H
#define ACE_OMNIPTR_H

#include <bit>
#include <concepts>

namespace ace::core::tools {

    /**
     * @brief Concept: @c type is one of @c args.
     * @tparam type Type to check.
     * @tparam args Allowed types.
     */
    template <typename type, typename... args>
    concept is_contained = (std::same_as<type, args> or ...);

    /**
     * @brief Type-agnostic pointer holding one of @c option_ts.
     *
     * @details Implicitly convertible from/to any of the allowed types,
     * from/to @c void*, and exposes @c as<T>() for explicit casts.
     *
     * @warning The platform must represent object pointers uniformly. Only
     * access a stored pointer through its actual type. Use the address-of
     * operator for output parameters of the first listed type.
     * @tparam option_t   First allowed type (used by @c operator->).
     * @tparam option_ts  Remaining allowed types.
     */
    template <typename option_t, typename... option_ts>
    struct omniptr {

        /// @brief Represent an absent task node or runner without allocating storage.
        omniptr() = default;

        /// @brief Preserve an opaque address supplied by type-erased routing code.
        /// @param p Raw pointer to store.
        // ReSharper disable once CppNonExplicitConvertingConstructor
        omniptr(void* p) : _ptr(std::bit_cast<option_t*>(p)) {}

        /// @brief Reject unlisted types before they implicitly convert to void*.
        template <typename T>
        requires (not is_contained<T, void, option_t, option_ts...>)
        omniptr(T*) = delete;

        /// @brief Borrow the same address without acquiring ownership of its object.
        /// @param p Source omniptr to copy.
        // ReSharper disable once CppNonExplicitConvertingConstructor
        omniptr(const omniptr& p) { _ptr = p._ptr; }

        /// @brief Transfer the borrowed address and leave the source empty.
        /// @param p Source omniptr to move from.
        // ReSharper disable once CppNonExplicitConvertingConstructor
        omniptr(omniptr&& p) noexcept { _ptr = p._ptr; p._ptr = nullptr; }

        /// @brief Rebind this view to the same borrowed address as the source.
        omniptr& operator=(const omniptr& p) = default;

        /// @brief Replace the borrowed address and leave the source empty.
        /// @param p Source omniptr to move from.
        /// @return Reference to this omniptr.
        omniptr& operator=(omniptr&& p)  noexcept {
            _ptr = p._ptr;
            p._ptr = nullptr;
            return *this;
        }

        /**
         * @brief Admit an allowed object address into shared routing machinery.
         * @tparam expected_t Pointer type to store.
         * @param p Typed pointer to store.
         */
        template <typename expected_t>
        // ReSharper disable once CppNonExplicitConvertingConstructor
        omniptr(expected_t* p) requires is_contained<expected_t, option_t, option_ts...> {
            _ptr = std::bit_cast<option_t*>(p);
        }

        /**
         * @brief Boolean check — non-null.
         * @return @c true when a pointer is stored.
         */
        explicit operator bool () const { return _ptr != nullptr; }

        /**
         * @brief Recover an allowed pointer type for the consumer that knows the stored object.
         * @tparam expected_t Pointer type to convert to.
         */
        template <typename expected_t>
        // ReSharper disable once CppNonExplicitConversionOperator
        operator expected_t* () requires is_contained<expected_t, option_t, option_ts...> {
            return std::bit_cast<expected_t*>(_ptr);
        }

        /**
         * @brief Borrow the stored object through a read-only allowed pointer type.
         * @tparam expected_t Pointer type to convert to.
         */
        template <typename expected_t>
        // ReSharper disable once CppNonExplicitConversionOperator
        operator const expected_t* () const requires is_contained<expected_t, option_t, option_ts...> {
            return std::bit_cast<const expected_t*>(_ptr);
        }

        /// @brief Pass the borrowed address to a type-erased interface.
        // ReSharper disable once CppNonExplicitConversionOperator
        operator void* () const { return std::bit_cast<void*>(_ptr); }

        /// @brief Expose the borrowed address to a read-only type-erased interface.
        // ReSharper disable once CppNonExplicitConversionOperator
        operator const void* () const { return std::bit_cast<const void*>(_ptr); }

        /**
         * @brief Recover the caller-selected allowed type at a routing boundary.
         * @tparam expected_t Pointer type to cast to.
         * @return The stored pointer cast to @c expected_t*.
         */
        template <typename expected_t>
        expected_t* as () requires is_contained<expected_t, option_t, option_ts...> {
            return std::bit_cast<expected_t*>(_ptr);
        }

        /**
         * @brief Compares the stored pointer with a typed pointer.
         * @tparam expected_t Pointer type to compare with.
         * @param rhs Pointer to compare against.
         * @return @c true when both pointers are equal.
         */
        template <typename expected_t>
        bool operator== (const expected_t* rhs) const requires is_contained<expected_t, option_t, option_ts...> {
            return std::bit_cast<expected_t*>(_ptr) == rhs;
        }

        /// @brief Compare address identity independently of the object's allowed pointer type.
        bool operator== (const omniptr& rhs) const = default;

        /**
         * @brief Member access through the first allowed type.
         * @return The stored pointer cast to @c option_t*.
         */
        auto* operator->() const {
            return _ptr;
        }

        /**
         * @brief Let a C-style output parameter write a pointer of the first allowed type.
         * @return Pointer to the internal pointer, typed as @c option_t**.
         */
        auto operator&() { // NOLINT(*-runtime-operator)
            return &_ptr;
        }

        /// @brief Drop this borrowed view without destroying the pointed-to object.
        void reset() {
            _ptr = nullptr;
        }

    private:

        // A real primary slot lets C APIs write through operator& without
        // aliasing a void* as T*. Keep other object addresses bit-for-bit.
        option_t* _ptr {nullptr};

    };

}

#endif //ACE_OMNIPTR_H
