#include <new>

#include "kickalloc/detail/lease.h"
#include "kickalloc/os.h"
#include "kickalloc/pool_allocator.h"

namespace kickalloc
{
    namespace
    {
        // Split per detail/lease.h: the state is trivially destructible (safe
        // to read from late TLS destructors), the guard carries the retire.
        thread_local detail::ThreadLeaseState<DefaultRegistry> t_lease_state;
        thread_local detail::ThreadLeaseGuard<DefaultRegistry> t_lease_guard;
    }

    DefaultRegistry& default_registry()
    {
        // Placement new (no operator new -> no recursion through a linked
        // kickalloc_global) into a never-destroyed static buffer.
        static DefaultRegistry* reg = []
        {
            alignas(DefaultRegistry) static unsigned char buf[sizeof(DefaultRegistry)];
            return ::new (static_cast<void*>(buf)) DefaultRegistry();
        }();
        return *reg;
    }

    index_t default_lease_index()
    {
        return detail::current_index(default_registry(), t_lease_state, t_lease_guard);
    }

    void* DefaultResource::allocate(size_t size, size_t align) noexcept
    {
        index_t idx = default_lease_index();
        if (idx == INVALID_INDEX)
        {
            return os::system_aligned_alloc(size, align);
        }
        return default_registry().allocate(idx, size, align);
    }

    FreeStatus DefaultResource::deallocate(void* address) noexcept
    {
        return default_registry().deallocate(address);
    }

    bool DefaultResource::owns_address(void const* address) const noexcept
    {
        return default_registry().owns_address(address);
    }

    void DefaultResource::system_free(void* address) noexcept
    {
        os::system_free(address);
    }

    DefaultResource& default_resource()
    {
        static DefaultResource resource;
        return resource;
    }
}
