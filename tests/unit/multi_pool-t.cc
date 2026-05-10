#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "kickalloc/multi_pool.h"

namespace kickalloc
{
    using Small  = FixedPool<64, 4>;
    using Medium = FixedPool<512, 4>;
    using Large  = FixedPool<4096, 2>;

    TEST(MultiPool, RoutesToSmallestFittingTier)
    {
        using MP = MultiPool<Exhaustion::Strict, Fallback::Off, Small, Medium, Large>;
        static MP::Storage storage;
        MP pool(&storage);

        void* a = pool.allocate(40, 8);     // fits Small
        void* b = pool.allocate(300, 8);    // fits Medium
        void* c = pool.allocate(2000, 8);   // fits Large
        ASSERT_NE(nullptr, a);
        ASSERT_NE(nullptr, b);
        ASSERT_NE(nullptr, c);

        EXPECT_TRUE(pool.owns_address(a));
        EXPECT_EQ(FreeStatus::Freed, pool.deallocate(a));
        EXPECT_EQ(FreeStatus::Freed, pool.deallocate(b));
        EXPECT_EQ(FreeStatus::Freed, pool.deallocate(c));
    }

    TEST(MultiPool, StrictFailsWhenTierFull)
    {
        using MP = MultiPool<Exhaustion::Strict, Fallback::Off, Small, Medium>;
        static MP::Storage storage;
        MP pool(&storage);

        // Exhaust the small tier (4 pages).
        for (int i = 0; i < 4; ++i)
        {
            ASSERT_NE(nullptr, pool.allocate(40, 8));
        }
        // Strict: a fitting-but-full tier fails even though Medium has room.
        EXPECT_EQ(nullptr, pool.allocate(40, 8));
    }

    TEST(MultiPool, CascadeSpillsToNextTier)
    {
        using MP = MultiPool<Exhaustion::Cascade, Fallback::Off, Small, Medium>;
        static MP::Storage storage;
        MP pool(&storage);

        for (int i = 0; i < 4; ++i)
        {
            ASSERT_NE(nullptr, pool.allocate(40, 8));
        }
        // Cascade: the small request spills into Medium.
        void* spilled = pool.allocate(40, 8);
        ASSERT_NE(nullptr, spilled);
        EXPECT_TRUE(pool.owns_address(spilled));
        EXPECT_EQ(FreeStatus::Freed, pool.deallocate(spilled));
    }

    TEST(MultiPool, SystemFallbackWhenExhausted)
    {
        using MP = MultiPool<Exhaustion::Cascade, Fallback::On, Small>;
        static MP::Storage storage;
        MP pool(&storage);

        std::vector<void*> pooled;
        for (int i = 0; i < 4; ++i)
        {
            void* p = pool.allocate(40, 8);
            ASSERT_NE(nullptr, p);
            pooled.push_back(p);
        }
        // All pages used -> falls back to the system heap (non-null, not owned),
        // and the spill is counted -- never silent.
        EXPECT_EQ(0u, pool.spill_count());
        void* sys = pool.allocate(40, 8);
        ASSERT_NE(nullptr, sys);
        EXPECT_FALSE(pool.owns_address(sys));
        EXPECT_EQ(1u, pool.spill_count());
        EXPECT_EQ(FreeStatus::OutOfRange, pool.deallocate(sys));   // caller frees foreign pointers
        MP::system_free(sys);

        for (void* p : pooled)
        {
            EXPECT_EQ(FreeStatus::Freed, pool.deallocate(p));
        }
    }

    TEST(MultiPool, TooLargeFailsUnderOff)
    {
        using MP = MultiPool<Exhaustion::Strict, Fallback::Off, Small, Medium>;
        static MP::Storage storage;
        MP pool(&storage);

        EXPECT_EQ(nullptr, pool.allocate(100000, 8));   // larger than any tier
    }

    TEST(MultiPool, OverAlignedRoutesToAlignedTier)
    {
        // Small (64) and a 4096 tier can satisfy alignment 64; route a 64-aligned
        // request to a tier whose page base is guaranteed 64-aligned.
        using MP = MultiPool<Exhaustion::Cascade, Fallback::Off, Small, FixedPool<4096, 2>>;
        static MP::Storage storage;
        MP pool(&storage);

        void* p = pool.allocate(40, 64);
        ASSERT_NE(nullptr, p);
        EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(p) % 64);
        EXPECT_EQ(FreeStatus::Freed, pool.deallocate(p));
    }

    TEST(MultiPool, ZeroSizeAllocation)
    {
        using MP = MultiPool<Exhaustion::Cascade, Fallback::On, Small>;
        static MP::Storage storage;
        MP pool(&storage);

        void* p = pool.allocate(0, 8);   // new(0) must yield a usable pointer
        ASSERT_NE(nullptr, p);
        EXPECT_EQ(FreeStatus::Freed, pool.deallocate(p));
    }

    TEST(MultiPool, AlignmentBeyondCapFallsBackToSystem)
    {
        // 8192 exceeds the per-tier alignment cap (4096), so no tier can serve it;
        // with Fallback::On it must come from the system heap, aligned.
        using MP = MultiPool<Exhaustion::Cascade, Fallback::On, Small, FixedPool<4096, 2>>;
        static MP::Storage storage;
        MP pool(&storage);

        void* p = pool.allocate(40, 8192);
        ASSERT_NE(nullptr, p);
        EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(p) % 8192);
        EXPECT_FALSE(pool.owns_address(p));
        EXPECT_EQ(1u, pool.spill_count());
        MP::system_free(p);
    }

    TEST(MultiPool, ArbitraryTierCount)
    {
        using MP = MultiPool<Exhaustion::Cascade, Fallback::On,
                             FixedPool<16, 4>, FixedPool<64, 4>, FixedPool<256, 4>,
                             FixedPool<1024, 4>, FixedPool<4096, 4>>;
        static MP::Storage storage;
        MP pool(&storage);

        void* p = pool.allocate(2000, 8);
        ASSERT_NE(nullptr, p);
        EXPECT_EQ(FreeStatus::Freed, pool.deallocate(p));
    }
}
