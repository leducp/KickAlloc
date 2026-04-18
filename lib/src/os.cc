#include "kickalloc/os.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#if defined(__linux__) || defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#define KICKALLOC_HAVE_MMAN 1
#else
#define KICKALLOC_HAVE_MMAN 0
#endif

#ifndef KICKALLOC_USE_LIBC_ALLOC
#define KICKALLOC_USE_LIBC_ALLOC 0
#endif

#if KICKALLOC_USE_LIBC_ALLOC
// The malloc family is overridden (kickalloc_malloc target): every internal
// system-heap call must bypass the public symbols or it would recurse into the
// override. glibc exports the real entry points as __libc_*.
#ifndef __GLIBC__
#error "KICKALLOC_OVERRIDE_MALLOC requires glibc (__libc_* entry points)"
#endif
extern "C"
{
    void* __libc_malloc(size_t size);
    void* __libc_calloc(size_t count, size_t size);
    void* __libc_realloc(void* address, size_t size);
    void* __libc_memalign(size_t align, size_t size);
    void  __libc_free(void* address);

    // Link canary referenced by malloc_override.cc: linking the malloc
    // override against a core built WITHOUT this backend would recurse
    // (spill -> interposed malloc -> spill); make it a link error instead.
    // Non-const: a const at namespace scope gets internal linkage.
    int kickalloc_libc_alloc_backend = 1;
}
#endif

namespace
{
    void* raw_malloc(size_t size)
    {
#if KICKALLOC_USE_LIBC_ALLOC
        return __libc_malloc(size);
#else
        return std::malloc(size);
#endif
    }

    // size must be non-zero and a multiple of align (aligned_alloc contract);
    // the other backends are laxer but callers respect the strictest one.
    void* raw_aligned(size_t align, size_t size)
    {
#if KICKALLOC_USE_LIBC_ALLOC
        return __libc_memalign(align, size);
#elif defined(__APPLE__)
        // aligned_alloc needs macOS >= 10.15; posix_memalign is always there.
        void* p = nullptr;
        if (posix_memalign(&p, align, size) != 0)
        {
            return nullptr;
        }
        return p;
#else
        return std::aligned_alloc(align, size);
#endif
    }

    void raw_free(void* address)
    {
#if KICKALLOC_USE_LIBC_ALLOC
        __libc_free(address);
#else
        std::free(address);
#endif
    }
}

namespace kickalloc
{
    namespace os
    {
#if KICKALLOC_HAVE_MMAN
        bool lock_memory(void* address, size_t length)
        {
            return mlock(address, length) == 0;
        }

        void unlock_memory(void* address, size_t length)
        {
            (void)munlock(address, length);
        }
#else
        bool lock_memory(void*, size_t)   { return false; }
        void unlock_memory(void*, size_t) {}
#endif

#if defined(_MSC_VER)
        // The CRT has no aligned_alloc and free() cannot release _aligned_malloc
        // memory, so ALL spill allocations go through the _aligned_* pair.
        void* system_aligned_alloc(size_t size, size_t align)
        {
            size_t bytes = size;
            if (bytes == 0)
            {
                bytes = 1;
            }
            size_t a = align;
            if (a < alignof(std::max_align_t))
            {
                a = alignof(std::max_align_t);
            }
            return _aligned_malloc(bytes, a);
        }

        void system_free(void* address)
        {
            _aligned_free(address);
        }

        void* system_calloc(size_t count, size_t size)
        {
            if (size != 0 and count > (SIZE_MAX / size))
            {
                return nullptr;
            }
            size_t bytes = count * size;
            void* p = system_aligned_alloc(bytes, alignof(std::max_align_t));
            if (p != nullptr)
            {
                std::memset(p, 0, bytes);
            }
            return p;
        }

        void* system_realloc(void* address, size_t size)
        {
            // _aligned_realloc requires the ORIGINAL alignment; blocks made
            // with align > max_align_t must not reach this (currently nothing
            // on MSVC does -- the malloc override is glibc-only).
            return _aligned_realloc(address, size, alignof(std::max_align_t));
        }
#else
        void* system_aligned_alloc(size_t size, size_t align)
        {
            if (align <= alignof(std::max_align_t))
            {
                size_t bytes = size;
                if (bytes == 0)
                {
                    // operator new(0) must return a unique non-null pointer;
                    // malloc(0) is permitted to return nullptr.
                    bytes = 1;
                }
                return raw_malloc(bytes);
            }
            // aligned_alloc needs a non-zero size that is a multiple of align;
            // guard the rounding against size_t overflow.
            size_t effective = size;
            if (effective == 0)
            {
                effective = align;
            }
            if (effective > (SIZE_MAX - (align - 1)))
            {
                return nullptr;
            }
            size_t rounded = ((effective + align - 1) / align) * align;
            return raw_aligned(align, rounded);
        }

        void system_free(void* address)
        {
            raw_free(address);
        }

        void* system_calloc(size_t count, size_t size)
        {
#if KICKALLOC_USE_LIBC_ALLOC
            return __libc_calloc(count, size);
#else
            return std::calloc(count, size);
#endif
        }

        void* system_realloc(void* address, size_t size)
        {
#if KICKALLOC_USE_LIBC_ALLOC
            return __libc_realloc(address, size);
#else
            return std::realloc(address, size);
#endif
        }
#endif
    }
}
