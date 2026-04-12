#ifndef KICKALLOC_UNITS_H
#define KICKALLOC_UNITS_H

#include "kickalloc/types.h"

namespace kickalloc
{
    // Binary size literals, usable as non-type template arguments:
    //   FixedPool<2_kib, 256>
    // They yield a constexpr std::size_t (bytes). Suffixes are lowercase:
    // underscore-then-uppercase identifiers are reserved to the implementation.
    inline namespace literals
    {
        // Multiply in unsigned long long before narrowing so the 64-bit result
        // is exact; on a 32-bit size_t the final cast can still truncate --
        // FixedPool's geometry static_asserts catch a wrapped size.
        constexpr size_t operator""_bytes(unsigned long long v) { return static_cast<size_t>(v); }
        constexpr size_t operator""_kib(unsigned long long v)   { return static_cast<size_t>(v * 1024ull); }
        constexpr size_t operator""_mib(unsigned long long v)   { return static_cast<size_t>(v * 1024ull * 1024ull); }
        constexpr size_t operator""_gib(unsigned long long v)   { return static_cast<size_t>(v * 1024ull * 1024ull * 1024ull); }
    }
}

#endif
