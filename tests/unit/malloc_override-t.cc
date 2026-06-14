#include <gtest/gtest.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <thread>
#include <vector>

#include "kickalloc/global.h"
#include "kickalloc/os.h"

// This binary links kickalloc_malloc: the whole malloc family is interposed and
// routed through the override registry's per-thread pools.

// Canary: proves the interposers were extracted by the linker. If this fails,
// every other test here is testing glibc.
TEST(MallocOverride, MallocRoutesThroughPools)
{
    void* p = std::malloc(64);
    ASSERT_NE(nullptr, p);
    EXPECT_TRUE(kickalloc::global::pool_owns(p));
    std::free(p);
}

TEST(MallocOverride, OperatorNewRidesTheMallocOverride)
{
    // Without kickalloc_global linked, libstdc++'s default operator new calls
    // malloc -- which is ours.
    int* p = new int(3);
    EXPECT_TRUE(kickalloc::global::pool_owns(p));
    delete p;
}

TEST(MallocOverride, CallocZeroesRecycledPages)
{
    unsigned char* p = static_cast<unsigned char*>(std::calloc(64, 4));
    ASSERT_NE(nullptr, p);
    for (int i = 0; i < 256; ++i)
    {
        ASSERT_EQ(0, p[i]);
    }

    // Dirty the page, free it, then calloc until the SAME page recycles (pages
    // recycle FIFO, so allocating through the tier is required -- grabbing one
    // block would only get a pristine BSS page and prove nothing). The dirty
    // page must come back zeroed: pool pages are reused unzeroed, so calloc
    // must clear them itself.
    std::memset(p, 0xAB, 256);
    std::free(p);

    std::vector<void*> churn;
    unsigned char* recycled = nullptr;
    for (int i = 0; i < 4096 and recycled == nullptr; ++i)
    {
        unsigned char* q = static_cast<unsigned char*>(std::calloc(64, 4));
        ASSERT_NE(nullptr, q);
        if (q == p)
        {
            recycled = q;
            break;
        }
        churn.push_back(q);
    }
    ASSERT_NE(nullptr, recycled) << "dirtied page never recycled";
    for (int i = 0; i < 256; ++i)
    {
        ASSERT_EQ(0, recycled[i]);
    }

    std::free(recycled);
    for (void* q : churn)
    {
        std::free(q);
    }
}

TEST(MallocOverride, CallocOverflowFails)
{
    errno = 0;
    // Volatile count: the overflowing product must survive to runtime instead
    // of tripping the compiler's static alloc-size diagnostic.
    size_t volatile count = SIZE_MAX / 2;
    void* p = std::calloc(count, 4);
    EXPECT_EQ(nullptr, p);
}

TEST(MallocOverride, ReallocGrowsWithinAndAcrossPages)
{
    char* p = static_cast<char*>(std::malloc(100));
    ASSERT_NE(nullptr, p);
    ASSERT_TRUE(kickalloc::global::pool_owns(p));
    for (int i = 0; i < 100; ++i)
    {
        p[i] = static_cast<char>(i);
    }

    // Within the 256-byte page: must stay in place.
    char* same = static_cast<char*>(std::realloc(p, 200));
    EXPECT_EQ(p, same);

    // Beyond the page: must move and preserve the contents.
    char* grown = static_cast<char*>(std::realloc(same, 1000));
    ASSERT_NE(nullptr, grown);
    for (int i = 0; i < 100; ++i)
    {
        ASSERT_EQ(static_cast<char>(i), grown[i]);
    }
    EXPECT_TRUE(kickalloc::global::pool_owns(grown));
    std::free(grown);
}

TEST(MallocOverride, ReallocNullActsAsMallocAndZeroFrees)
{
    void* p = std::realloc(nullptr, 32);
    ASSERT_NE(nullptr, p);
    EXPECT_TRUE(kickalloc::global::pool_owns(p));
    EXPECT_EQ(nullptr, std::realloc(p, 0));   // glibc semantics: free, return null
}

TEST(MallocOverride, PosixMemalign)
{
    void* p = nullptr;
    ASSERT_EQ(0, posix_memalign(&p, 1024, 100));
    ASSERT_NE(nullptr, p);
    EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(p) % 1024);
    std::free(p);

    // Not a power of two / not a multiple of sizeof(void*): EINVAL, untouched.
    EXPECT_EQ(EINVAL, posix_memalign(&p, 3, 10));
    EXPECT_EQ(EINVAL, posix_memalign(&p, sizeof(void*) / 2, 10));
}

TEST(MallocOverride, AlignedAlloc)
{
    void* p = aligned_alloc(256, 512);
    ASSERT_NE(nullptr, p);
    EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(p) % 256);
    std::free(p);

    errno = 0;
    EXPECT_EQ(nullptr, aligned_alloc(3, 64));
    EXPECT_EQ(EINVAL, errno);
}

TEST(MallocOverride, DoubleFreeIsRejectedNotForwardedToGlibc)
{
    void* p = std::malloc(64);
    ASSERT_NE(nullptr, p);
    ASSERT_TRUE(kickalloc::global::pool_owns(p));

    uint64_t rejected_before = kickalloc::global::rejected_free_count();
    // The double free must be refused by the pool and counted -- NOT handed to
    // __libc_free (glibc would abort on a non-heap pointer). Volatile-launder
    // BEFORE the first free so the compiler's static double-free diagnostics
    // stay quiet: this path IS the test.
    void* volatile opaque = p;
    std::free(p);
    std::free(opaque);
    EXPECT_EQ(rejected_before + 1, kickalloc::global::rejected_free_count());
}

TEST(MallocOverride, UsableSizeIsSafeForPooledAndForeignPointers)
{
    // Pooled: must report the page, never glibc's chunk-header read of the
    // neighbouring page (callers use this value as a memset bound).
    void* pooled = std::malloc(64);
    ASSERT_NE(nullptr, pooled);
    ASSERT_TRUE(kickalloc::global::pool_owns(pooled));
    size_t usable = malloc_usable_size(pooled);
    EXPECT_EQ(256u, usable);   // smallest override tier page
    std::memset(pooled, 0x77, usable);   // the claim must actually hold
    std::free(pooled);

    // Foreign (spill-style) pointer: forwarded to the real implementation.
    void* foreign = kickalloc::os::system_aligned_alloc(100, alignof(std::max_align_t));
    ASSERT_NE(nullptr, foreign);
    EXPECT_GE(malloc_usable_size(foreign), 100u);
    kickalloc::os::system_free(foreign);

    EXPECT_EQ(0u, malloc_usable_size(nullptr));
}

TEST(MallocOverride, ReallocarrayIsInterposed)
{
    char* p = static_cast<char*>(std::malloc(50));
    ASSERT_NE(nullptr, p);
    ASSERT_TRUE(kickalloc::global::pool_owns(p));
    for (int i = 0; i < 50; ++i)
    {
        p[i] = static_cast<char>(i);
    }

    // Pooled pointer through reallocarray: must move via OUR realloc, not
    // glibc's internal one (which would read a chunk header off pool memory).
    char* q = static_cast<char*>(reallocarray(p, 100, 10));
    ASSERT_NE(nullptr, q);
    for (int i = 0; i < 50; ++i)
    {
        ASSERT_EQ(static_cast<char>(i), q[i]);
    }
    std::free(q);

    // Overflow must fail, not wrap.
    errno = 0;
    EXPECT_EQ(nullptr, reallocarray(nullptr, SIZE_MAX / 2, 4));
    EXPECT_EQ(ENOMEM, errno);
}

TEST(MallocOverride, CrossThreadFreeThroughInterposer)
{
    constexpr int BLOCKS = 500;
    std::vector<void*> handoff(BLOCKS, nullptr);

    std::thread producer([&handoff]
    {
        for (int i = 0; i < BLOCKS; ++i)
        {
            void* p = std::malloc(96);
            ASSERT_NE(nullptr, p);
            std::memset(p, 0x11, 96);
            handoff[static_cast<size_t>(i)] = p;
        }
    });
    producer.join();

    // Producer exited; its pool is retired and pinned by the blocks. Frees
    // through the free() interposer must route by address into the retired
    // pool and drain it.
    for (void* p : handoff)
    {
        std::free(p);
    }
    EXPECT_EQ(0u, kickalloc::global::retired_undrained_count());
}

TEST(MallocOverride, ThreadsChurnAndExitCleanly)
{
    constexpr int THREADS = 16;
    constexpr int ROUNDS  = 4000;

    std::vector<std::thread> workers;
    for (int t = 0; t < THREADS; ++t)
    {
        workers.emplace_back([]
        {
            for (int i = 0; i < ROUNDS; ++i)
            {
                void* p = std::malloc(static_cast<size_t>(16 + (i % 200)));
                ASSERT_NE(nullptr, p);
                std::memset(p, 0x5A, 16);
                std::free(p);
            }
        });
    }
    for (std::thread& w : workers)
    {
        w.join();
    }
    EXPECT_EQ(0u, kickalloc::global::retired_undrained_count());
}
