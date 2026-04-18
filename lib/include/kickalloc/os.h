#ifndef KICKALLOC_OS_H
#define KICKALLOC_OS_H

#include "kickalloc/types.h"

namespace kickalloc
{
    // The single platform seam. Everything the allocator wants from the system
    // heap or the VM layer goes through here, so a port (POSIX RTOS, bare-metal
    // memory provider) replaces os.cc and nothing else.
    namespace os
    {
        // mlock/munlock the range. lock_memory returns false when locking is
        // unavailable or denied (e.g. RLIMIT_MEMLOCK) -- callers must surface
        // that, not swallow it. Linux rounds the range to page boundaries;
        // munlock therefore unpins whole pages, including bytes that were
        // locked as part of an overlapping range.
        [[nodiscard]] bool lock_memory(void* address, size_t length);
        void unlock_memory(void* address, size_t length);

        // System-heap allocation honouring an arbitrary power-of-two alignment,
        // for the pools' spill path. A zero-size request still yields a unique
        // non-null pointer (the operator new(0) contract). Returns nullptr only
        // on genuine failure, or a size that would overflow when rounded up to
        // align.
        [[nodiscard]] void* system_aligned_alloc(size_t size, size_t align);

        // Frees any pointer produced by system_aligned_alloc / system_calloc /
        // system_realloc. The only sanctioned way to return spill memory.
        void system_free(void* address);

        // Zeroing / resizing passthroughs pairing with system_free, for the
        // optional malloc-family override.
        [[nodiscard]] void* system_calloc(size_t count, size_t size);
        [[nodiscard]] void* system_realloc(void* address, size_t size);
    }
}

#endif
