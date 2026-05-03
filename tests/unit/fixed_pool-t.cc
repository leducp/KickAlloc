#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <vector>

#include "kickalloc/fixed_pool.h"

namespace kickalloc
{
    constexpr size_t PAGE_SIZE  = 32;
    constexpr size_t PAGE_COUNT = 10;

    using Pool = FixedPool<PAGE_SIZE, PAGE_COUNT>;

    TEST(FixedPool, Init)
    {
        static Pool::Storage storage;
        Pool pool(&storage);

#if KICKALLOC_ENABLE_STATS
        EXPECT_EQ(0u, pool.consumption());
        EXPECT_EQ(0u, pool.peak_consumption());
        EXPECT_EQ(PAGE_COUNT, pool.free_pages());
#endif
        EXPECT_EQ(PAGE_COUNT, pool.page_count());
        EXPECT_EQ(0u, pool.rejected_count());
    }

    TEST(FixedPool, AllocateUntilEmptyThenDeallocate)
    {
        static Pool::Storage storage;
        Pool pool(&storage);

        void* pages[PAGE_COUNT];
        for (size_t i = 0; i < PAGE_COUNT; ++i)
        {
#if KICKALLOC_ENABLE_STATS
            EXPECT_EQ(PAGE_SIZE * i, pool.consumption());
            EXPECT_EQ(PAGE_COUNT - i, pool.free_pages());
#endif

            pages[i] = pool.try_allocate();
            ASSERT_NE(nullptr, pages[i]);
            EXPECT_TRUE(pool.is_address_in_pool(pages[i]));
        }

        // Empty now -- a fixed-size pool returns nullptr, never throws.
        EXPECT_EQ(nullptr, pool.try_allocate());
#if KICKALLOC_ENABLE_STATS
        EXPECT_EQ(PAGE_SIZE * PAGE_COUNT, pool.peak_consumption());
#endif

        for (size_t i = 0; i < PAGE_COUNT; ++i)
        {
            EXPECT_EQ(FreeStatus::Freed, pool.deallocate(pages[i]));
        }
#if KICKALLOC_ENABLE_STATS
        EXPECT_EQ(PAGE_COUNT, pool.free_pages());
#endif

        // Reuse after a full cycle.
        void* again = pool.try_allocate();
        EXPECT_NE(nullptr, again);
        EXPECT_EQ(FreeStatus::Freed, pool.deallocate(again));
    }

    TEST(FixedPool, PagesAreDistinct)
    {
        static Pool::Storage storage;
        Pool pool(&storage);

        std::vector<void*> seen;
        for (;;)
        {
            void* p = pool.try_allocate();
            if (p == nullptr)
            {
                break;
            }
            for (void* q : seen)
            {
                ASSERT_NE(q, p) << "the same page was handed out twice";
            }
            seen.push_back(p);
        }
        EXPECT_EQ(PAGE_COUNT, seen.size());
    }

    TEST(FixedPool, ForeignPointerRejected)
    {
        static Pool::Storage storage;
        Pool pool(&storage);

        int stack_value = 0;
        EXPECT_EQ(FreeStatus::OutOfRange, pool.deallocate(&stack_value));
        // OutOfRange is not a fault: the pointer simply is not ours.
        EXPECT_EQ(0u, pool.rejected_count());
    }

    TEST(FixedPool, InteriorPointerRejectedAndCounted)
    {
        static Pool::Storage storage;
        Pool pool(&storage);

        void* page = pool.try_allocate();
        ASSERT_NE(nullptr, page);
        // A pointer inside the page but not at its base must be rejected, not
        // rounded down to free a live page.
        void* interior = static_cast<char*>(page) + 4;
        EXPECT_EQ(FreeStatus::Rejected, pool.deallocate(interior));
        EXPECT_EQ(1u, pool.rejected_count());
#if KICKALLOC_ENABLE_STATS
        EXPECT_EQ(PAGE_COUNT - 1, pool.free_pages());
#endif
        EXPECT_EQ(FreeStatus::Freed, pool.deallocate(page));
    }

    TEST(FixedPool, DoubleFreeRejectedFailLoud)
    {
        static Pool::Storage storage;
        Pool pool(&storage);

        void* page = pool.try_allocate();
        ASSERT_NE(nullptr, page);
        EXPECT_EQ(FreeStatus::Freed, pool.deallocate(page));
#if KICKALLOC_ENABLE_STATS
        EXPECT_EQ(PAGE_COUNT, pool.free_pages());
#endif

        // Second free of the same base must fail loud, not re-queue a live page.
        EXPECT_EQ(FreeStatus::Rejected, pool.deallocate(page));
        EXPECT_EQ(1u, pool.rejected_count());
#if KICKALLOC_ENABLE_STATS
        EXPECT_EQ(PAGE_COUNT, pool.free_pages());
#endif

        // The page is still handed out exactly once, never twice.
        void* a = pool.try_allocate();
        void* b = pool.try_allocate();
        EXPECT_NE(nullptr, a);
        EXPECT_NE(nullptr, b);
        EXPECT_NE(a, b);
    }

    TEST(FixedPool, FreeOfNeverAllocatedPageRejected)
    {
        static Pool::Storage storage;
        Pool pool(&storage);

        // A valid page base that was never handed out: in range, correctly aligned,
        // but not live -- refused, so it cannot poison the free list.
        unsigned char* base = static_cast<unsigned char*>(static_cast<void*>(&storage));
        EXPECT_EQ(FreeStatus::Rejected, pool.deallocate(base + PAGE_SIZE * 3));
        EXPECT_EQ(1u, pool.rejected_count());
#if KICKALLOC_ENABLE_STATS
        EXPECT_EQ(PAGE_COUNT, pool.free_pages());
#endif
    }

    TEST(FixedPool, HeavyUsageKeepsIntegrity)
    {
        static Pool::Storage storage;
        Pool pool(&storage);

        uint32_t* slots[PAGE_COUNT] = { nullptr };
        constexpr size_t LOOPS = PAGE_COUNT * 32768;

        for (size_t i = 0; i < LOOPS; ++i)
        {
            size_t index = static_cast<size_t>(rand()) % PAGE_COUNT;
            bool want_alloc = (rand() % 2) != 0;

            if (want_alloc && slots[index] == nullptr)
            {
                void* p = pool.try_allocate();
                if (p != nullptr)
                {
                    slots[index] = static_cast<uint32_t*>(p);
                    *slots[index] = 0xCAFEu;
                }
            }
            else if (slots[index] != nullptr)
            {
                EXPECT_EQ(0xCAFEu, *slots[index]);
                *slots[index] = 0;
                EXPECT_EQ(FreeStatus::Freed, pool.deallocate(slots[index]));
                slots[index] = nullptr;
            }
        }

#if KICKALLOC_ENABLE_STATS
        EXPECT_EQ(PAGE_SIZE * PAGE_COUNT, pool.peak_consumption());
#endif
        EXPECT_EQ(0u, pool.rejected_count());
    }

    TEST(FixedPool, PagesRecycleInFifoOrder)
    {
        static Pool::Storage storage;
        Pool pool(&storage);

        void* pages[PAGE_COUNT];
        for (size_t i = 0; i < PAGE_COUNT; ++i)
        {
            pages[i] = pool.try_allocate();
            ASSERT_NE(nullptr, pages[i]);
        }
        ASSERT_EQ(nullptr, pool.try_allocate());

        for (size_t i = 0; i < PAGE_COUNT; ++i)
        {
            ASSERT_EQ(FreeStatus::Freed, pool.deallocate(pages[i]));
        }

        // Documented contract: pages recycle FIFO -- the re-allocation order
        // must match the free order (single-threaded, so deterministic).
        for (size_t i = 0; i < PAGE_COUNT; ++i)
        {
            EXPECT_EQ(pages[i], pool.try_allocate()) << "FIFO recycle order broken at " << i;
        }
    }

    TEST(FixedPool, SinglePagePoolChurns)
    {
        // Count == 1 is the tightest stub interplay: the phantom stub is half
        // the chain and every allocation may pay the stub hop.
        static FixedPool<32, 1>::Storage storage;
        FixedPool<32, 1> pool(&storage);

        for (int i = 0; i < 10000; ++i)
        {
            void* p = pool.try_allocate();
            ASSERT_NE(nullptr, p);
            ASSERT_EQ(nullptr, pool.try_allocate());   // truly empty at 1 page
            ASSERT_EQ(FreeStatus::Freed, pool.deallocate(p));
        }
        EXPECT_EQ(0u, pool.rejected_count());
    }

    TEST(FixedPool, PrefaultRefusedWithLivePages)
    {
        static Pool::Storage storage;
        Pool pool(&storage);

        void* page = pool.try_allocate();
        ASSERT_NE(nullptr, page);
        *static_cast<uint32_t*>(page) = 0xBEEFu;

        // A live page means prefault would wipe user data and re-queue an owned
        // page: it must refuse and touch nothing.
        EXPECT_FALSE(pool.prefault());
        EXPECT_EQ(0xBEEFu, *static_cast<uint32_t*>(page));

        EXPECT_EQ(FreeStatus::Freed, pool.deallocate(page));
        EXPECT_TRUE(pool.prefault());
    }

    TEST(FixedPool, PrefaultAndLock)
    {
        static FixedPool<4096, 8>::Storage storage;
        FixedPool<4096, 8> pool(&storage);

        EXPECT_TRUE(pool.prefault());
#if KICKALLOC_ENABLE_STATS
        EXPECT_EQ(8u, pool.free_pages());   // free list intact after prefault
#endif

        // mlock may be denied (RLIMIT_MEMLOCK); just exercise both paths.
        if (pool.lock_memory())
        {
            void* p = pool.try_allocate();
            EXPECT_NE(nullptr, p);
            EXPECT_EQ(FreeStatus::Freed, pool.deallocate(p));
            pool.unlock_memory();
        }
    }
}
