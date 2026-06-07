#include "override_registry.h"

#include <atomic>
#include <new>

#include "kickalloc/detail/lease.h"
#include "kickalloc/global.h"
#include "kickalloc/os.h"

namespace kickalloc
{
    namespace override_detail
    {
        namespace
        {
            // Split per detail/lease.h: the state is trivially destructible
            // (safe to read from late TLS destructors), the guard retires.
            thread_local detail::ThreadLeaseState<Registry> t_lease_state;
            thread_local detail::ThreadLeaseGuard<Registry> t_lease_guard;

            // Read on the free hot path from any thread; set rarely. Atomic to
            // avoid a torn function-pointer read racing with a setter. nullptr
            // means "system heap free".
            std::atomic<global::UnknownPointerHandler> g_unknown_handler{ nullptr };
        }

        Registry& registry()
        {
            // Leaked singleton built with placement new (no operator new), so it
            // is constructed safely on the very first allocation regardless of
            // static init order, and outlives every thread's exit-time release.
            static Registry* reg = []
            {
                alignas(Registry) static unsigned char buf[sizeof(Registry)];
                return ::new (static_cast<void*>(buf)) Registry();
            }();
            return *reg;
        }

        void* do_allocate(size_t size, size_t align) noexcept
        {
            index_t idx = detail::current_index(registry(), t_lease_state, t_lease_guard);
            if (idx == INVALID_INDEX)
            {
                return os::system_aligned_alloc(size, align);
            }
            return registry().allocate(idx, size, align);
        }

        void release(void* address) noexcept
        {
            if (address == nullptr)
            {
                return;
            }
            // Freed or Rejected (an in-range interior/double free) -- a pool owns
            // it; Rejected is counted and reported by the registry.
            if (registry().deallocate(address) != FreeStatus::OutOfRange)
            {
                return;
            }
            global::UnknownPointerHandler h = g_unknown_handler.load(std::memory_order_acquire);
            if (h == nullptr)
            {
                os::system_free(address);
                return;
            }
            // A handler that calls free()/delete on the same pointer would land
            // right back here (still OutOfRange): route the nested call to the
            // system heap instead of recursing until stack overflow.
            thread_local bool in_handler = false;
            if (in_handler)
            {
                os::system_free(address);
                return;
            }
            in_handler = true;
            h(address);
            in_handler = false;
        }

        bool pool_owns(void const* address) noexcept
        {
            return registry().owns_address(address);
        }

        size_t owning_page_size(void const* address) noexcept
        {
            return registry().owning_page_size(address);
        }
    }

    namespace global
    {
        void set_unknown_pointer_handler(UnknownPointerHandler handler)
        {
            override_detail::g_unknown_handler.store(handler, std::memory_order_release);
        }

        void set_rejected_free_handler(RejectedFreeHandler handler)
        {
            override_detail::registry().set_rejected_handler(handler);
        }

        uint64_t exhausted_count()           { return override_detail::registry().exhausted_count(); }
        uint64_t retired_undrained_count()   { return override_detail::registry().retired_undrained_count(); }
        uint64_t spill_count()               { return override_detail::registry().spill_count(); }
        uint64_t rejected_free_count()       { return override_detail::registry().rejected_count(); }
        uint64_t retired_thread_alloc_count() { return override_detail::registry().retired_thread_alloc_count(); }

        bool pool_owns(void const* address)
        {
            return override_detail::pool_owns(address);
        }

        bool prefault_and_lock()
        {
            return override_detail::registry().prefault_and_lock();
        }
    }
}
