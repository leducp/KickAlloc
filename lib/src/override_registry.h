#ifndef KICKALLOC_SRC_OVERRIDE_REGISTRY_H
#define KICKALLOC_SRC_OVERRIDE_REGISTRY_H

#include "kickalloc/fixed_pool.h"
#include "kickalloc/multi_pool.h"
#include "kickalloc/thread_registry.h"
#include "kickalloc/types.h"
#include "kickalloc/units.h"

// Internal to the override targets (kickalloc_global, kickalloc_malloc): both
// route through ONE registry so a pointer allocated by malloc and freed by
// operator delete (or vice versa) still resolves to its owning pool.
namespace kickalloc
{
    namespace override_detail
    {
        // Process-wide pool geometry (tunable). ~2.25 MB per pool * 8 pools of BSS.
        using GlobalPool = MultiPool<Exhaustion::Cascade, Fallback::On,
                                     FixedPool<256_bytes, 1024>,
                                     FixedPool<4_kib,     256>,
                                     FixedPool<64_kib,    16>>;

        constexpr index_t GLOBAL_POOL_COUNT = 8;

        using Registry = ThreadRegistry<GlobalPool, GLOBAL_POOL_COUNT>;

        Registry& registry();

        // Pool allocation for the calling thread's lease; system heap when no
        // lease is available (exhaustion, or a post-TLS-destruction caller).
        [[nodiscard]] void* do_allocate(size_t size, size_t align) noexcept;

        // Full free routing: nullptr-safe; pooled pointers (Freed or Rejected)
        // are handled by their pool, foreign pointers go to the unknown-pointer
        // handler (default: system heap free).
        void release(void* address) noexcept;

        bool   pool_owns(void const* address) noexcept;
        size_t owning_page_size(void const* address) noexcept;
    }
}

#endif
