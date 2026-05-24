#ifndef KICKALLOC_POOL_ALLOCATOR_H
#define KICKALLOC_POOL_ALLOCATOR_H

#include <cstddef>
#include <limits>
#include <new>
#include <type_traits>

#include "kickalloc/config.h"
#include "kickalloc/thread_registry.h"

namespace kickalloc
{
    using DefaultRegistry = ThreadRegistry<DefaultMultiPool, DEFAULT_POOL_COUNT>;

    // Process-lifetime registry backing the default resource (defined in
    // pool_allocator.cc). Built with placement new into a static buffer and never
    // destroyed -- so a default container may outlive its creating thread, and a
    // pool is never torn down while it still holds live allocations.
    DefaultRegistry& default_registry();

    // This thread's leased pool index, retired (deferred) on thread exit. A
    // failed lease is retried on the next call, never latched.
    index_t default_lease_index();

    // Stateless resource adapter for the default pool. Every allocation routes to
    // the CALLING thread's leased pool (so each pool keeps a single consumer);
    // frees route by address range back to the owning pool (any thread may free).
    // A single process-lifetime instance is shared by all threads -- it carries no
    // per-thread state, dispatching through default_lease_index() instead.
    class DefaultResource
    {
    public:
        [[nodiscard]] void* allocate(size_t size, size_t align) noexcept;
        [[nodiscard]] FreeStatus deallocate(void* address) noexcept;
        bool owns_address(void const* address) const noexcept;

        static void system_free(void* address) noexcept;

        static constexpr bool   system_fallback() { return DefaultMultiPool::system_fallback(); }
        static constexpr size_t max_page_size()   { return DefaultMultiPool::max_page_size(); }
        static constexpr size_t max_alignment()   { return DefaultMultiPool::max_alignment(); }
    };

    DefaultResource& default_resource();

    // STL-compatible allocator. Holds only a Resource* (cheap to copy). Two
    // allocators are equal iff they share a resource; one copy may free memory
    // the other allocated.
    //
    // Resource lifetime: the allocator does NOT own its resource. The resource
    // must outlive every allocator copy AND every container element allocated
    // through it -- swap propagates the pointer (see below), so a swapped-in
    // resource must outlive the receiving container too. The default resource
    // has process lifetime; a caller-provided MultiPool is the caller's problem.
    template<typename T, typename Resource = DefaultResource>
    class PoolAllocator
    {
    public:
        using value_type = T;

        // copy/move-assign do NOT propagate -> the destination keeps its own
        // resource and relocates element-wise. swap DOES propagate: with
        // is_always_equal=false a non-propagating swap of unequal allocators is
        // undefined, so we exchange the resource pointers instead.
        using propagate_on_container_copy_assignment = std::false_type;
        using propagate_on_container_move_assignment = std::false_type;
        using propagate_on_container_swap            = std::true_type;
        using is_always_equal                        = std::false_type;

        template<typename U>
        struct rebind
        {
            using other = PoolAllocator<U, Resource>;
        };

        // Default-constructible only for the default resource (the shared
        // per-thread-dispatching pool). SFINAE'd out for explicit resources.
        template<typename R = Resource,
                 typename = std::enable_if_t<std::is_same<R, DefaultResource>::value>>
        PoolAllocator() noexcept
            : resource_{&default_resource()}
        {
        }

        explicit PoolAllocator(Resource& resource) noexcept
            : resource_{&resource}
        {
        }

        template<typename U>
        PoolAllocator(PoolAllocator<U, Resource> const& other) noexcept
            : resource_{other.resource()}
        {
        }

        T* allocate(std::size_t n)
        {
            // Reject the overflow before it silently wraps to a tiny request.
            if (n > (std::numeric_limits<std::size_t>::max() / sizeof(T)))
            {
                throw std::bad_alloc();
            }
            void* p = resource_->allocate(n * sizeof(T), alignof(T));
            if (p == nullptr)
            {
                throw std::bad_alloc();
            }
            return static_cast<T*>(p);
        }

        void deallocate(T* p, std::size_t) noexcept
        {
            // One scan. OutOfRange is the only outcome the resource does not own,
            // so an in-range interior/double free is never sent to the system heap.
            if (resource_->deallocate(p) == FreeStatus::OutOfRange)
            {
                Resource::system_free(p);
            }
        }

        std::size_t max_size() const noexcept
        {
            if (Resource::system_fallback())
            {
                // Bounded like std::allocator so vector::reserve still throws
                // length_error rather than reaching allocate with a wrapping n.
                return static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(T);
            }
            if (alignof(T) > Resource::max_alignment())
            {
                // No tier can satisfy the alignment: report zero capacity so
                // reserve() fails as length_error instead of a surprise bad_alloc.
                return 0;
            }
            return Resource::max_page_size() / sizeof(T);
        }

        Resource* resource() const noexcept { return resource_; }

    private:
        Resource* resource_;
    };

    template<typename T, typename U, typename R>
    bool operator==(PoolAllocator<T, R> const& a, PoolAllocator<U, R> const& b) noexcept
    {
        return a.resource() == b.resource();
    }

    template<typename T, typename U, typename R>
    bool operator!=(PoolAllocator<T, R> const& a, PoolAllocator<U, R> const& b) noexcept
    {
        return not (a == b);
    }
}

#endif
