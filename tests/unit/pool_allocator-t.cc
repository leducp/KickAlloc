#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <list>
#include <string>
#include <vector>

#include "kickalloc/containers.h"
#include "kickalloc/pool_allocator.h"

namespace kickalloc
{
    // A resource sized for the tests, used explicitly (not the per-thread default).
    using TestPool = MultiPool<Exhaustion::Cascade, Fallback::On,
                               FixedPool<64, 64>, FixedPool<1024, 64>, FixedPool<65536, 8>>;

    TEST(PoolAllocator, VectorGrows)
    {
        static TestPool::Storage storage;
        TestPool resource(&storage);
        PoolAllocator<int, TestPool> alloc(resource);

        std::vector<int, PoolAllocator<int, TestPool>> v(alloc);
        for (int i = 0; i < 5000; ++i)
        {
            v.push_back(i);
        }
        ASSERT_EQ(5000u, v.size());
        EXPECT_EQ(4999, v.back());

        v.resize(20000, 7);
        EXPECT_EQ(7, v.back());
    }

    TEST(PoolAllocator, StringConcatenation)
    {
        static TestPool::Storage storage;
        TestPool resource(&storage);
        PoolAllocator<char, TestPool> alloc(resource);

        std::basic_string<char, std::char_traits<char>, PoolAllocator<char, TestPool>> s(alloc);
        for (int i = 0; i < 2000; ++i)
        {
            s += 'x';
        }
        EXPECT_EQ(2000u, s.size());
    }

    TEST(PoolAllocator, EqualityFollowsResource)
    {
        static TestPool::Storage sa;
        static TestPool::Storage sb;
        TestPool ra(&sa);
        TestPool rb(&sb);

        PoolAllocator<int, TestPool> a1(ra);
        PoolAllocator<int, TestPool> a2(ra);
        PoolAllocator<int, TestPool> b1(rb);

        EXPECT_TRUE(a1 == a2);    // same resource
        EXPECT_TRUE(a1 != b1);    // different resource
    }

    TEST(PoolAllocator, RebindAcrossTypesComparesEqual)
    {
        static TestPool::Storage storage;
        TestPool resource(&storage);

        PoolAllocator<int, TestPool> ai(resource);
        PoolAllocator<double, TestPool> ad(ai);   // converting/rebind ctor

        // Cross-type equality (needed for node-based containers / splice).
        EXPECT_TRUE(ai == ad);

        // A node-based container exercises rebind for real.
        std::list<int, PoolAllocator<int, TestPool>> lst(ai);
        for (int i = 0; i < 100; ++i)
        {
            lst.push_back(i);
        }
        EXPECT_EQ(100u, lst.size());
    }

    struct alignas(64) CacheLine
    {
        char data[64];
    };

    TEST(PoolAllocator, OverAlignedElementType)
    {
        // A tier with page size a multiple of 64 backs the 64-aligned element.
        using AlignPool = MultiPool<Exhaustion::Cascade, Fallback::On,
                                    FixedPool<64, 32>, FixedPool<4096, 8>>;
        static AlignPool::Storage storage;
        AlignPool resource(&storage);
        PoolAllocator<CacheLine, AlignPool> alloc(resource);

        std::vector<CacheLine, PoolAllocator<CacheLine, AlignPool>> v(alloc);
        v.resize(100);
        EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(v.data()) % 64);
    }

    TEST(PoolAllocator, OverflowingAllocationThrows)
    {
        static TestPool::Storage storage;
        TestPool resource(&storage);
        PoolAllocator<std::uint64_t, TestPool> alloc(resource);

        // n * sizeof(T) would overflow size_t -> must throw, not wrap to a tiny
        // request and silently return an undersized block.
        std::size_t huge = std::numeric_limits<std::size_t>::max() / sizeof(std::uint64_t) + 1;
        EXPECT_THROW(alloc.allocate(huge), std::bad_alloc);
    }

    TEST(PoolAllocator, SwapAcrossResources)
    {
        static TestPool::Storage sa;
        static TestPool::Storage sb;
        TestPool ra(&sa);
        TestPool rb(&sb);

        std::vector<int, PoolAllocator<int, TestPool>> va{ PoolAllocator<int, TestPool>(ra) };
        std::vector<int, PoolAllocator<int, TestPool>> vb{ PoolAllocator<int, TestPool>(rb) };
        va.push_back(1);
        vb.push_back(2);
        // propagate_on_container_swap = true -> defined behaviour for unequal allocators.
        std::swap(va, vb);
        EXPECT_EQ(2, va.front());
        EXPECT_EQ(1, vb.front());
    }

    struct alignas(8192) BeyondEveryTier
    {
        char data[8192];
    };

    TEST(PoolAllocator, MaxSizeIsZeroForUnservableAlignment)
    {
        // Strict + Off with a max tier alignment of 64: an 8192-aligned element
        // can never be served, and max_size() must say so up front (reserve()
        // then fails as length_error) instead of promising page_size/sizeof(T).
        using StrictPool = MultiPool<Exhaustion::Strict, Fallback::Off, FixedPool<64, 4>>;
        static StrictPool::Storage storage;
        StrictPool resource(&storage);
        PoolAllocator<BeyondEveryTier, StrictPool> alloc(resource);

        EXPECT_EQ(0u, alloc.max_size());
    }

    TEST(PoolAllocator, DefaultResourceIsUsable)
    {
        kickalloc::vector<int> v;
        for (int i = 0; i < 1000; ++i)
        {
            v.push_back(i);
        }
        EXPECT_EQ(999, v.back());

        kickalloc::string s = "hello";
        s += " world";
        EXPECT_EQ("hello world", std::string(s.c_str()));
    }
}
