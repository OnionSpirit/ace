/**
 * @file generator.h
 * @brief Synchronous, lazy sequences with C++23 input-range iteration.
 */
#ifndef ACE_GENERATOR_H
#define ACE_GENERATOR_H

#include <generator>

namespace ace {
    /**
     * @brief Lazy sequence consumed through range-for or input iterators.
     * @tparam T Value or reference type yielded by the coroutine.
     * @details Uses the standard generator ownership and exception contracts.
     * Iteration resumes the coroutine synchronously. The generator owns its
     * suspended frame and destroys it when the sequence is destroyed, including
     * after an early loop exit. Referenced inputs must outlive iteration.
     * Exceptions from the coroutine propagate to the iterator operation.
     */
    template <typename T>
    using generator = std::generator<T>;
}

#endif // ACE_GENERATOR_H
