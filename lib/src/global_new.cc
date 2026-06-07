// Optional global operator new/delete override (target: kickalloc_global).
//
// Each thread leases one MultiPool from the shared override registry and is its
// sole consumer; any thread may free into any pool (frees route by address
// range). Pointers no pool owns -- the system-heap spill from a full pool, or
// memory not allocated here -- route to the unknown-pointer handler (default:
// system heap free), never abort.
//
// NOTE: this is a static archive defining replaceable symbols; the linker only
// extracts the object if something references it (any ::operator new call in
// the program does).

#include <cstddef>
#include <new>

#include "override_registry.h"

namespace
{
    using namespace kickalloc;

    // The non-align_val_t forms must honour this, not alignof(max_align_t):
    // -fnew-alignment can raise it above max_align_t.
    constexpr std::size_t DEFAULT_NEW_ALIGN = __STDCPP_DEFAULT_NEW_ALIGNMENT__;

    void* allocate_or_handle(std::size_t size, std::size_t align)
    {
        // Replaceable operator new contract: exhaust the new-handler before
        // giving up. Off the nominal path -- runs only on allocation failure.
        for (;;)
        {
            void* p = override_detail::do_allocate(size, align);
            if (p != nullptr)
            {
                return p;
            }
            std::new_handler handler = std::get_new_handler();
            if (handler == nullptr)
            {
                return nullptr;
            }
            handler();
        }
    }

    // Nothrow forms must return null on failure even when the installed
    // new-handler throws bad_alloc (which [new.handler] permits); letting it
    // escape a noexcept function would terminate.
    void* allocate_nothrow(std::size_t size, std::size_t align) noexcept
    {
        try
        {
            return allocate_or_handle(size, align);
        }
        catch (...)
        {
            return nullptr;
        }
    }
}

//
// Global operator new/delete family.
//

void* operator new(std::size_t size)
{
    void* p = allocate_or_handle(size, DEFAULT_NEW_ALIGN);
    if (p == nullptr)
    {
        throw std::bad_alloc();
    }
    return p;
}

void* operator new[](std::size_t size)
{
    return ::operator new(size);
}

void* operator new(std::size_t size, std::align_val_t align)
{
    void* p = allocate_or_handle(size, static_cast<std::size_t>(align));
    if (p == nullptr)
    {
        throw std::bad_alloc();
    }
    return p;
}

void* operator new[](std::size_t size, std::align_val_t align)
{
    return ::operator new(size, align);
}

void* operator new(std::size_t size, std::nothrow_t const&) noexcept
{
    return allocate_nothrow(size, DEFAULT_NEW_ALIGN);
}

void* operator new[](std::size_t size, std::nothrow_t const&) noexcept
{
    return allocate_nothrow(size, DEFAULT_NEW_ALIGN);
}

void* operator new(std::size_t size, std::align_val_t align, std::nothrow_t const&) noexcept
{
    return allocate_nothrow(size, static_cast<std::size_t>(align));
}

void* operator new[](std::size_t size, std::align_val_t align, std::nothrow_t const&) noexcept
{
    return allocate_nothrow(size, static_cast<std::size_t>(align));
}

void operator delete(void* address) noexcept                    { kickalloc::override_detail::release(address); }
void operator delete[](void* address) noexcept                  { kickalloc::override_detail::release(address); }
void operator delete(void* address, std::size_t) noexcept       { kickalloc::override_detail::release(address); }
void operator delete[](void* address, std::size_t) noexcept     { kickalloc::override_detail::release(address); }
void operator delete(void* address, std::align_val_t) noexcept                { kickalloc::override_detail::release(address); }
void operator delete[](void* address, std::align_val_t) noexcept              { kickalloc::override_detail::release(address); }
void operator delete(void* address, std::size_t, std::align_val_t) noexcept   { kickalloc::override_detail::release(address); }
void operator delete[](void* address, std::size_t, std::align_val_t) noexcept { kickalloc::override_detail::release(address); }
void operator delete(void* address, std::nothrow_t const&) noexcept           { kickalloc::override_detail::release(address); }
void operator delete[](void* address, std::nothrow_t const&) noexcept         { kickalloc::override_detail::release(address); }
void operator delete(void* address, std::align_val_t, std::nothrow_t const&) noexcept   { kickalloc::override_detail::release(address); }
void operator delete[](void* address, std::align_val_t, std::nothrow_t const&) noexcept { kickalloc::override_detail::release(address); }
