#ifndef KICKALLOC_TYPES_H
#define KICKALLOC_TYPES_H

#include <cstddef>
#include <cstdint>

namespace kickalloc
{
    using std::size_t;

    // Free-list link index packed into the head word. Sentinel marks "empty".
    using index_t = uint32_t;
    constexpr index_t INVALID_INDEX = 0xFFFFFFFFu;

    // Callback for pointer-fault reporting (rejected frees, unknown pointers).
    // Called on the faulting thread; keep handlers async-signal-lean.
    using PointerHandler = void (*)(void* address);

    // Destructive-interference span used to pad hot atomics. 64 covers x86-64
    // and most arm64; override for 128-byte-line parts (Apple Silicon, POWER).
#ifndef KICKALLOC_CACHE_LINE_SIZE
#define KICKALLOC_CACHE_LINE_SIZE 64
#endif
    constexpr size_t CACHE_LINE_SIZE = KICKALLOC_CACHE_LINE_SIZE;
    static_assert(CACHE_LINE_SIZE >= 16 and (CACHE_LINE_SIZE & (CACHE_LINE_SIZE - 1)) == 0,
                  "cache line override must be a power of two >= 16 (padding arrays subtract atomic sizes from it)");
}

#endif
