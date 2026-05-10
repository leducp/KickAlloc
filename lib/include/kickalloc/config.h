#ifndef KICKALLOC_CONFIG_H
#define KICKALLOC_CONFIG_H

#include "kickalloc/fixed_pool.h"
#include "kickalloc/multi_pool.h"
#include "kickalloc/units.h"

namespace kickalloc
{
    // Default tier geometry -- a starting point, not a limit: declare a
    // MultiPool<Policy, FixedPool<size, count>...> with any number of tiers at
    // any sizes to suit a profile.
    using SmallTier  = FixedPool<128_bytes, 512>;    //  64 KiB
    using MediumTier = FixedPool<2_kib,     256>;    // 512 KiB
    using LargeTier  = FixedPool<32_kib,    32>;     //   1 MiB

    // Container aliases default to Cascade + On: a fixed-size pool would otherwise
    // throw bad_alloc at a data-dependent size on vector growth. Reserve
    // Strict + Off for explicitly-sized RT buffers. Spills are counted, never
    // silent (MultiPool::spill_count).
    using DefaultMultiPool =
    MultiPool<Exhaustion::Cascade, Fallback::On, SmallTier, MediumTier, LargeTier>;

    // Number of per-thread pools backing the default STL resource. Threads beyond
    // this (concurrently holding leases) fall back to the system heap.
    constexpr index_t DEFAULT_POOL_COUNT = 8;
}

#endif
