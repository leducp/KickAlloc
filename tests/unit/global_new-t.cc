#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "kickalloc/global.h"

namespace
{
    void* g_last_unknown = nullptr;
    int   g_unknown_calls = 0;

    void recording_handler(void* address)
    {
        g_last_unknown = address;
        ++g_unknown_calls;
        std::free(address);
    }

    std::atomic<int> g_rejected_calls{ 0 };

    void rejected_recorder(void*)
    {
        g_rejected_calls.fetch_add(1, std::memory_order_relaxed);
    }

    // Clears both handlers even when an ASSERT_* returns early, so a failing
    // test cannot leak a recording handler into later (multithreaded) tests.
    struct HandlerGuard
    {
        ~HandlerGuard()
        {
            kickalloc::global::set_unknown_pointer_handler(nullptr);
            kickalloc::global::set_rejected_free_handler(nullptr);
        }
    };
}

// Canary: proves the override archive was actually extracted by the linker. If
// this fails, every other test in this binary is testing glibc malloc instead.
TEST(GlobalNew, OverrideIsLive)
{
    int* p = new int(1);
    EXPECT_TRUE(kickalloc::global::pool_owns(p));
    delete p;
}

TEST(GlobalNew, ContainersRunThroughPools)
{
    std::vector<int> v;
    for (int i = 0; i < 200000; ++i)
    {
        v.push_back(i);
    }
    EXPECT_EQ(199999, v.back());

    std::string s;
    for (int i = 0; i < 5000; ++i)
    {
        s += 'a';
    }
    EXPECT_EQ(5000u, s.size());
}

TEST(GlobalNew, ScalarAndArrayNewDelete)
{
    int* one = new int(7);
    EXPECT_EQ(7, *one);
    delete one;

    int* many = new int[10000];
    many[9999] = 5;
    EXPECT_EQ(5, many[9999]);
    delete[] many;
}

struct alignas(128) OverAligned
{
    char data[128];
};

TEST(GlobalNew, AlignedNewIsAligned)
{
    OverAligned* p = new OverAligned();
    EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(p) % 128);
    delete p;

    OverAligned* arr = new OverAligned[4];
    EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(arr) % 128);
    delete[] arr;
}

TEST(GlobalNew, ForeignPointerRoutesToHandler)
{
    HandlerGuard guard;
    kickalloc::global::set_unknown_pointer_handler(recording_handler);

    int calls_before = g_unknown_calls;
    void* foreign = std::malloc(64);   // not allocated through operator new
    ASSERT_NE(nullptr, foreign);

    // Launder the provenance through a volatile load: routing a foreign (malloc'd)
    // pointer to operator delete is exactly the path under test, so the static
    // malloc->delete pairing the -Wmismatched-new-delete check flags is a false
    // positive here.
    void* volatile opaque = foreign;
    ::operator delete(opaque);         // no pool owns it -> handler

    EXPECT_EQ(calls_before + 1, g_unknown_calls);
    EXPECT_EQ(foreign, g_last_unknown);

    // Restore the default so later frees behave normally.
    kickalloc::global::set_unknown_pointer_handler(nullptr);
}

TEST(GlobalNew, DoubleDeleteIsRejectedCountedAndNotForwarded)
{
    HandlerGuard guard;
    kickalloc::global::set_unknown_pointer_handler(recording_handler);
    kickalloc::global::set_rejected_free_handler(rejected_recorder);

    int* p = new int(9);
    ASSERT_TRUE(kickalloc::global::pool_owns(p));

    uint64_t rejected_before = kickalloc::global::rejected_free_count();
    int      unknown_before  = g_unknown_calls;
    int      reports_before  = g_rejected_calls.load();

    // Second delete of the same pointer: the pool must refuse it, count it, and
    // report it -- and must NOT hand an in-range pointer to the unknown handler
    // (that would free() pool BSS). Volatile-launder BEFORE the first delete so
    // the compiler's static double-delete diagnostics stay quiet: this path IS
    // the test.
    void* volatile opaque = p;
    delete p;
    ::operator delete(opaque);

    EXPECT_EQ(rejected_before + 1, kickalloc::global::rejected_free_count());
    EXPECT_EQ(reports_before + 1, g_rejected_calls.load());
    EXPECT_EQ(unknown_before, g_unknown_calls);

    kickalloc::global::set_rejected_free_handler(nullptr);
    kickalloc::global::set_unknown_pointer_handler(nullptr);
}

TEST(GlobalNew, InteriorDeleteIsRejectedNotForwarded)
{
    HandlerGuard guard;
    kickalloc::global::set_unknown_pointer_handler(recording_handler);

    char* p = new char[32];
    ASSERT_TRUE(kickalloc::global::pool_owns(p));

    uint64_t rejected_before = kickalloc::global::rejected_free_count();
    int      unknown_before  = g_unknown_calls;

    void* volatile interior = p + 4;
    ::operator delete(interior);

    EXPECT_EQ(rejected_before + 1, kickalloc::global::rejected_free_count());
    EXPECT_EQ(unknown_before, g_unknown_calls);

    delete[] p;
    kickalloc::global::set_unknown_pointer_handler(nullptr);
}

TEST(GlobalNew, ZeroSizeNewIsUniqueAndNonNull)
{
    void* a = ::operator new(0);
    void* b = ::operator new(0);
    EXPECT_NE(nullptr, a);
    EXPECT_NE(nullptr, b);
    EXPECT_NE(a, b);
    ::operator delete(a);
    ::operator delete(b);
}

TEST(GlobalNew, NothrowNeverThrows)
{
    void* p = ::operator new(64, std::nothrow);
    EXPECT_NE(nullptr, p);
    ::operator delete(p, std::nothrow);
}

TEST(GlobalNew, PrefaultAndLockIsSafeAfterAllocations)
{
    // Allocations already happened (static init, the tests above). The old
    // memset-based prefault would have wiped them; the mlock-based one must
    // leave live data intact whether or not the lock itself is granted
    // (RLIMIT_MEMLOCK may deny it).
    int* live = new int(0x5EED);
    bool locked = kickalloc::global::prefault_and_lock();
    EXPECT_EQ(0x5EED, *live);
    delete live;
    (void)locked;
}

TEST(GlobalNew, CrossThreadDeleteReturnsToOwningPool)
{
    constexpr int BLOCKS = 1000;
    std::vector<int*> handoff(BLOCKS, nullptr);

    std::thread producer([&handoff]
    {
        for (int i = 0; i < BLOCKS; ++i)
        {
            handoff[static_cast<size_t>(i)] = new int(i);
        }
    });
    producer.join();

    // Producer thread has exited; its pool is retired but pinned by the blocks.
    // Freeing from this thread routes by address into the retired pool and must
    // eventually drain it.
    for (int i = 0; i < BLOCKS; ++i)
    {
        EXPECT_EQ(i, *handoff[static_cast<size_t>(i)]);
        delete handoff[static_cast<size_t>(i)];
    }
    EXPECT_EQ(0u, kickalloc::global::retired_undrained_count());
}

TEST(GlobalNew, ManyThreadsChurnAndExitCleanly)
{
    // 3x more threads than pools, in waves, each churning new/delete and
    // handing some blocks to other threads. Exercises lease/retire/re-lease and
    // the deferred drain under real operator new/delete traffic.
    constexpr int WAVES   = 4;
    constexpr int THREADS = 24;
    constexpr int ROUNDS  = 2000;

    std::mutex parked_mutex;
    std::vector<char*> parked;

    for (int wave = 0; wave < WAVES; ++wave)
    {
        std::vector<std::thread> workers;
        for (int t = 0; t < THREADS; ++t)
        {
            workers.emplace_back([&parked_mutex, &parked]
            {
                for (int i = 0; i < ROUNDS; ++i)
                {
                    char* p = new char[48];
                    p[0] = 'x';
                    if (i % 7 == 0)
                    {
                        std::lock_guard<std::mutex> lock(parked_mutex);
                        parked.push_back(p);
                    }
                    else
                    {
                        delete[] p;
                    }
                }
                // Free a batch parked by OTHER threads before exiting.
                std::vector<char*> mine;
                {
                    std::lock_guard<std::mutex> lock(parked_mutex);
                    size_t take = parked.size() / 2;
                    mine.assign(parked.end() - static_cast<long>(take), parked.end());
                    parked.resize(parked.size() - take);
                }
                for (char* p : mine)
                {
                    EXPECT_EQ('x', p[0]);
                    delete[] p;
                }
            });
        }
        for (std::thread& w : workers)
        {
            w.join();
        }
    }

    for (char* p : parked)
    {
        delete[] p;
    }
    // Every retired pool must have drained once its last block was freed.
    EXPECT_EQ(0u, kickalloc::global::retired_undrained_count());
}
