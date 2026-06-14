// Optional malloc-family override (target: kickalloc_malloc, glibc only).
//
// Interposes malloc / calloc / realloc / free / posix_memalign / aligned_alloc
// with strong definitions; glibc's own entry points remain reachable as
// __libc_* and back the os::system_* seam (KICKALLOC_USE_LIBC_ALLOC), so the
// override never recurses into itself. The whole family must be interposed
// together: a glibc realloc handed a pooled pointer would corrupt its heap.
//
// With this target linked, libstdc++'s default operator new (which calls
// malloc) is pooled too; link kickalloc_global as well to skip the extra hop
// and to catch class-specific operator new. Both share one registry.
//
// Known limits, inherited by every malloc interposer: mallopt / malloc_trim
// still talk to glibc and know nothing about pooled pointers; the legacy entry
// points valloc / memalign / pvalloc are NOT interposed (they hand out glibc
// memory, which the OutOfRange free path returns to __libc_free -- unpooled
// but safe); early ld.so allocations predate the override and are routed back
// to __libc_free the same way. reallocarray and malloc_usable_size ARE
// interposed: glibc's reallocarray would hand pooled pointers to its internal
// realloc, and glibc's malloc_usable_size would read a chunk header out of the
// neighbouring pool page and return garbage that callers use as a memset bound.

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <dlfcn.h>

#include "kickalloc/os.h"
#include "override_registry.h"

// Refuses to link against a core library built without the __libc_* backend:
// that mix would recurse (os.cc spill -> interposed malloc -> spill -> ...).
// [[gnu::used]] keeps the reference alive under optimization (glibc-only TU,
// so the GNU attribute is fine).
extern "C"
{
    extern int kickalloc_libc_alloc_backend;
}
namespace
{
    [[gnu::used]] int* const require_libc_backend = &kickalloc_libc_alloc_backend;
}

namespace
{
    using namespace kickalloc;

    // Re-entrancy latch: glibc callocs a node inside __cxa_thread_atexit when
    // the lease TLS destructor is registered mid-allocation; that nested call
    // must go straight to the system heap, not back into the pools. Trivially
    // destructible and constant-initialized, so it is safe at any point of the
    // thread's life.
    thread_local bool t_inside = false;

    struct LatchGuard
    {
        LatchGuard()  { t_inside = true; }
        ~LatchGuard() { t_inside = false; }
    };

    bool is_power_of_two(size_t v)
    {
        return v != 0 and (v & (v - 1)) == 0;
    }
}

extern "C"
{

void* malloc(size_t size) noexcept
{
    if (t_inside)
    {
        return os::system_aligned_alloc(size, alignof(std::max_align_t));
    }
    LatchGuard guard;
    return override_detail::do_allocate(size, alignof(std::max_align_t));
}

void* calloc(size_t count, size_t size) noexcept
{
    if (t_inside)
    {
        return os::system_calloc(count, size);
    }
    if (size != 0 and count > (SIZE_MAX / size))
    {
        errno = ENOMEM;
        return nullptr;
    }
    size_t bytes = count * size;
    LatchGuard guard;
    void* p = override_detail::do_allocate(bytes, alignof(std::max_align_t));
    if (p != nullptr)
    {
        // Pool pages are recycled unzeroed and the spill path is plain malloc.
        std::memset(p, 0, bytes);
    }
    return p;
}

void free(void* address) noexcept
{
    // No latch needed: the free path never allocates. release() routes pooled
    // pointers (including detected double/interior frees) to their pool and
    // everything else to the unknown-pointer handler / __libc_free.
    override_detail::release(address);
}

void* realloc(void* address, size_t size) noexcept
{
    if (address == nullptr)
    {
        return malloc(size);
    }
    size_t page = override_detail::owning_page_size(address);
    if (page == 0)
    {
        if (override_detail::pool_owns(address))
        {
            // In-range but not a page base: realloc of a pointer malloc never
            // returned (caller UB). Refuse loud -- release() Rejects and counts
            // it -- instead of reading out of bounds here or corrupting the
            // glibc heap via __libc_realloc.
            override_detail::release(address);
            errno = EINVAL;
            return nullptr;
        }
        // Foreign pointer: it belongs to glibc's heap.
        return os::system_realloc(address, size);
    }
    if (size == 0)
    {
        // Match glibc: free and return null.
        override_detail::release(address);
        return nullptr;
    }
    if (size <= page)
    {
        // The page already covers the request; shrink/grow in place.
        return address;
    }
    void* fresh = malloc(size);
    if (fresh == nullptr)
    {
        // Contract: the old block is untouched on failure.
        return nullptr;
    }
    // The original request size is unknown, but address is a verified page
    // base, so the whole page is owned and readable; the target is at least
    // `size` > page bytes.
    std::memcpy(fresh, address, page);
    override_detail::release(address);
    return fresh;
}

size_t malloc_usable_size(void* address) noexcept
{
    if (address == nullptr)
    {
        return 0;
    }
    size_t page = override_detail::owning_page_size(address);
    if (page != 0)
    {
        return page;
    }
    if (override_detail::pool_owns(address))
    {
        // Interior pooled pointer (caller UB): 0 is the conservative usable
        // bound; forwarding to glibc would read a chunk header off pool bytes.
        return 0;
    }
    // Foreign pointer: glibc exports no __libc_ alias for this one, so resolve
    // the real implementation lazily. dlsym's own allocations route through
    // the (working) override; this path is not RT.
    using UsableSizeFn = size_t (*)(void*);
    static UsableSizeFn const real =
        reinterpret_cast<UsableSizeFn>(dlsym(RTLD_NEXT, "malloc_usable_size"));
    if (real == nullptr)
    {
        return 0;   // no better answer; 0 is the conservative usable bound
    }
    return real(address);
}

void* reallocarray(void* address, size_t count, size_t size) noexcept
{
    if (size != 0 and count > (SIZE_MAX / size))
    {
        errno = ENOMEM;
        return nullptr;
    }
    return realloc(address, count * size);
}

int posix_memalign(void** memptr, size_t alignment, size_t size) noexcept
{
    // memptr is declared nonnull by glibc; a null check here would be deleted
    // by the optimizer under that attribute.
    if (not is_power_of_two(alignment) or alignment % sizeof(void*) != 0)
    {
        return EINVAL;
    }
    void* p;
    if (t_inside)
    {
        p = os::system_aligned_alloc(size, alignment);
    }
    else
    {
        LatchGuard guard;
        p = override_detail::do_allocate(size, alignment);
    }
    if (p == nullptr)
    {
        return ENOMEM;
    }
    *memptr = p;
    return 0;
}

void* aligned_alloc(size_t alignment, size_t size) noexcept
{
    if (not is_power_of_two(alignment))
    {
        errno = EINVAL;
        return nullptr;
    }
    if (t_inside)
    {
        return os::system_aligned_alloc(size, alignment);
    }
    LatchGuard guard;
    void* p = override_detail::do_allocate(size, alignment);
    if (p == nullptr)
    {
        errno = ENOMEM;
    }
    return p;
}

}
