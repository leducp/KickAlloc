#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

#include "kickalloc/containers.h"
#include "kickalloc/fixed_pool.h"
#include "kickalloc/multi_pool.h"
#include "kickalloc/pool_allocator.h"
#include "kickalloc/thread_registry.h"

namespace kickalloc
{
    // MPSC: a single consumer allocates every page, many producers free them back
    // concurrently. Under TSan this exercises the lock-free push side.
    TEST(Concurrency, MultiProducerFreeRestoresPool)
    {
        constexpr size_t N = 4096;
        static FixedPool<64, N>::Storage storage;
        FixedPool<64, N> pool(&storage);

        std::vector<void*> ptrs;
        for (;;)
        {
            void* p = pool.try_allocate();
            if (p == nullptr)
            {
                break;
            }
            ptrs.push_back(p);
        }
        ASSERT_EQ(N, ptrs.size());

        constexpr int THREADS = 8;
        std::vector<std::thread> freers;
        for (int t = 0; t < THREADS; ++t)
        {
            freers.emplace_back([&pool, &ptrs, t]
            {
                for (size_t i = static_cast<size_t>(t); i < ptrs.size(); i += THREADS)
                {
                    EXPECT_EQ(FreeStatus::Freed, pool.deallocate(ptrs[i]));
                }
            });
        }
        for (std::thread& th : freers)
        {
            th.join();
        }

#if KICKALLOC_ENABLE_STATS
        EXPECT_EQ(N, pool.free_pages());
#endif
        EXPECT_NE(nullptr, pool.try_allocate());   // reuse after the storm
    }

    // Single consumer interleaving alloc and free while a producer frees, with a
    // uniqueness check that no page is ever live twice.
    TEST(Concurrency, ConsumerChurnNoDoubleHandout)
    {
        constexpr size_t N = 1024;
        static FixedPool<64, N>::Storage storage;
        FixedPool<64, N> pool(&storage);

        std::atomic<int> live[N];
        for (size_t i = 0; i < N; ++i)
        {
            live[i].store(0, std::memory_order_relaxed);
        }
        unsigned char* base = static_cast<unsigned char*>(static_cast<void*>(&storage));

        std::vector<std::atomic<void*>> mailbox(64);
        for (auto& slot : mailbox)
        {
            slot.store(nullptr, std::memory_order_relaxed);
        }

        std::atomic<bool> stop{ false };
        std::thread freer([&]
            {
                          while (not stop.load(std::memory_order_acquire))
                          {
                              for (auto& slot : mailbox)
                              {
                                  void* p = slot.exchange(nullptr, std::memory_order_acq_rel);
                                  if (p != nullptr)
                                  {
                                      size_t idx = static_cast<size_t>(static_cast<unsigned char*>(p) - base) / 64;
                                      EXPECT_EQ(1, live[idx].exchange(0, std::memory_order_acq_rel));
                                      EXPECT_EQ(FreeStatus::Freed, pool.deallocate(p));
                                  }
                              }
                          }
            });

        for (int iter = 0; iter < 200000; ++iter)
        {
            void* p = pool.try_allocate();
            if (p == nullptr)
            {
                continue;
            }
            size_t idx = static_cast<size_t>(static_cast<unsigned char*>(p) - base) / 64;
            EXPECT_EQ(0, live[idx].exchange(1, std::memory_order_acq_rel))
                << "page handed out while still live";
            // hand off to the freer
            for (;;)
            {
                void* expected = nullptr;
                size_t slot = static_cast<size_t>(iter) % mailbox.size();
                if (mailbox[slot].compare_exchange_weak(expected, p, std::memory_order_acq_rel))
                {
                    break;
                }
            }
        }

        stop.store(true, std::memory_order_release);
        freer.join();

        // Drain anything still parked in the mailbox.
        for (auto& slot : mailbox)
        {
            void* p = slot.exchange(nullptr, std::memory_order_acq_rel);
            if (p != nullptr)
            {
                EXPECT_EQ(FreeStatus::Freed, pool.deallocate(p));
            }
        }
#if KICKALLOC_ENABLE_STATS
        EXPECT_EQ(N, pool.free_pages());
#endif
    }

    // The full MPSC triangle: the consumer churns alloc/free on its own pool
    // (its pops and pushes contend the head) while SEVERAL producers push
    // remote frees at the same time. Uniqueness accounting proves no page is
    // ever live twice through the 3-way head races.
    TEST(Concurrency, ChurningConsumerWithManyProducers)
    {
        constexpr size_t N = 512;
        static FixedPool<64, N>::Storage storage;
        FixedPool<64, N> pool(&storage);

        std::atomic<int> live[N];
        for (size_t i = 0; i < N; ++i)
        {
            live[i].store(0, std::memory_order_relaxed);
        }
        unsigned char* base = static_cast<unsigned char*>(static_cast<void*>(&storage));

        constexpr int PRODUCERS = 4;
        std::vector<std::atomic<void*>> mailbox(128);
        for (auto& slot : mailbox)
        {
            slot.store(nullptr, std::memory_order_relaxed);
        }

        std::atomic<bool> stop{ false };
        std::vector<std::thread> producers;
        for (int f = 0; f < PRODUCERS; ++f)
        {
            producers.emplace_back([&]
            {
                while (not stop.load(std::memory_order_acquire))
                {
                    for (auto& slot : mailbox)
                    {
                        void* p = slot.exchange(nullptr, std::memory_order_acq_rel);
                        if (p != nullptr)
                        {
                            size_t idx = static_cast<size_t>(static_cast<unsigned char*>(p) - base) / 64;
                            EXPECT_EQ(1, live[idx].exchange(0, std::memory_order_acq_rel));
                            EXPECT_EQ(FreeStatus::Freed, pool.deallocate(p));
                        }
                    }
                }
            });
        }

        for (int iter = 0; iter < 200000; ++iter)
        {
            void* p = pool.try_allocate();
            if (p == nullptr)
            {
                continue;
            }
            size_t idx = static_cast<size_t>(static_cast<unsigned char*>(p) - base) / 64;
            EXPECT_EQ(0, live[idx].exchange(1, std::memory_order_acq_rel))
                << "page handed out while still live";

            if (iter % 3 == 0)
            {
                // Consumer churn: free directly, contending the producers' pushes.
                EXPECT_EQ(1, live[idx].exchange(0, std::memory_order_acq_rel));
                EXPECT_EQ(FreeStatus::Freed, pool.deallocate(p));
                continue;
            }
            for (;;)
            {
                void* expected = nullptr;
                size_t slot = static_cast<size_t>(iter) % mailbox.size();
                if (mailbox[slot].compare_exchange_weak(expected, p, std::memory_order_acq_rel))
                {
                    break;
                }
            }
        }

        stop.store(true, std::memory_order_release);
        for (std::thread& t : producers)
        {
            t.join();
        }

        for (auto& slot : mailbox)
        {
            void* p = slot.exchange(nullptr, std::memory_order_acq_rel);
            if (p != nullptr)
            {
                EXPECT_EQ(FreeStatus::Freed, pool.deallocate(p));
            }
        }
#if KICKALLOC_ENABLE_STATS
        EXPECT_EQ(N, pool.free_pages());
#endif
    }

    // N threads race to free the SAME live page: the per-page state CAS must let
    // exactly one win (Freed) and reject every other -- under real contention,
    // not sequentially. A second winner would queue the page twice.
    TEST(Concurrency, RacingDoubleFreesExactlyOneWins)
    {
        constexpr size_t N = 16;
        static FixedPool<64, N>::Storage storage;
        FixedPool<64, N> pool(&storage);

        constexpr int THREADS = 8;
        constexpr int ROUNDS  = 1000;
        uint64_t expected_rejected = 0;

        for (int round = 0; round < ROUNDS; ++round)
        {
            void* p = pool.try_allocate();
            ASSERT_NE(nullptr, p);

            std::atomic<int>  freed{ 0 };
            std::atomic<int>  rejected{ 0 };
            std::atomic<bool> go{ false };

            std::vector<std::thread> racers;
            for (int t = 0; t < THREADS; ++t)
            {
                racers.emplace_back([&]
                {
                    while (not go.load(std::memory_order_acquire))
                    {
                    }
                    FreeStatus status = pool.deallocate(p);
                    if (status == FreeStatus::Freed)
                    {
                        freed.fetch_add(1, std::memory_order_relaxed);
                    }
                    else
                    {
                        rejected.fetch_add(1, std::memory_order_relaxed);
                    }
                });
            }
            go.store(true, std::memory_order_release);
            for (std::thread& t : racers)
            {
                t.join();
            }

            ASSERT_EQ(1, freed.load());
            ASSERT_EQ(THREADS - 1, rejected.load());
            expected_rejected += THREADS - 1;
        }

        EXPECT_EQ(expected_rejected, pool.rejected_count());
#if KICKALLOC_ENABLE_STATS
        EXPECT_EQ(N, pool.free_pages());
#endif
    }

    // ---- ThreadRegistry deferred release ----

    // A default-resource container created on a worker thread, moved out, and used
    // after that thread exits must not use-after-free: the default registry is
    // process-lifetime (deferred release), so the backing pool stays valid.
    TEST(DefaultResource, ContainerOutlivesCreatingThread)
    {
        kickalloc::vector<int> v;
        std::thread worker([&v]
            {
                           kickalloc::vector<int> local;
                           for (int i = 0; i < 5000; ++i)
                           {
                               local.push_back(i);
                           }
                           v = std::move(local); // allocated on worker's pool
            });
        worker.join();              // worker exits; its pool is retired, not freed

        // Use it on the main thread: read, grow (main's pool), and free (routes
        // back to the worker's pool by range).
        EXPECT_EQ(4999, v.back());
        for (int i = 0; i < 5000; ++i)
        {
            v.push_back(i);
        }
        EXPECT_EQ(10000u, v.size());
        v.clear();
        v.shrink_to_fit();
    }

    using RegPool = MultiPool<Exhaustion::Cascade, Fallback::On, FixedPool<64, 8>>;
    using Reg = ThreadRegistry<RegPool, 2>;

    TEST(ThreadRegistry, RecyclesIndexWhenDrained)
    {
        static Reg* reg = new Reg();   // leaked; large object

        for (int round = 0; round < 100; ++round)
        {
            index_t idx = reg->lease();
            ASSERT_NE(INVALID_INDEX, idx) << "index leaked instead of recycling";
            void* p = reg->allocate(idx, 40, 8);
            ASSERT_NE(nullptr, p);
            EXPECT_EQ(FreeStatus::Freed, reg->deallocate(p));
            reg->retire(idx);   // drained (outstanding 0) -> index returns
        }
        EXPECT_EQ(0u, reg->retired_undrained_count());
    }

    TEST(ThreadRegistry, OutlivingBufferPinsPoolThenDrains)
    {
        static Reg* reg = new Reg();

        index_t idx = reg->lease();
        ASSERT_NE(INVALID_INDEX, idx);
        void* p = reg->allocate(idx, 40, 8);
        ASSERT_NE(nullptr, p);

        // Thread "exits" without freeing -> pool is pinned.
        reg->retire(idx);
        EXPECT_EQ(1u, reg->retired_undrained_count());

        // The late free drains it and the index is released.
        EXPECT_EQ(FreeStatus::Freed, reg->deallocate(p));
        EXPECT_EQ(0u, reg->retired_undrained_count());
    }

    TEST(ThreadRegistry, RejectedFreeIsCountedAndReported)
    {
        static Reg* reg = new Reg();

        index_t idx = reg->lease();
        ASSERT_NE(INVALID_INDEX, idx);
        void* p = reg->allocate(idx, 40, 8);
        ASSERT_NE(nullptr, p);

        static std::atomic<int> reports{ 0 };
        static void* reported_address = nullptr;
        reg->set_rejected_handler([](void* address)
        {
            reports.fetch_add(1, std::memory_order_relaxed);
            reported_address = address;
        });

        EXPECT_EQ(FreeStatus::Freed, reg->deallocate(p));
        // Double free: refused, counted, reported -- never silent.
        EXPECT_EQ(FreeStatus::Rejected, reg->deallocate(p));
        EXPECT_EQ(1u, reg->rejected_count());
        EXPECT_EQ(1, reports.load());
        EXPECT_EQ(p, reported_address);

        reg->set_rejected_handler(nullptr);
        reg->retire(idx);
    }

    TEST(ThreadRegistry, SpillIsCounted)
    {
        // One tier of one page and NO cascade room: the second allocation spills
        // to the system heap and must be counted, never silent.
        using TinyPool = MultiPool<Exhaustion::Strict, Fallback::On, FixedPool<64, 1>>;
        using TinyReg  = ThreadRegistry<TinyPool, 1>;
        static TinyReg* reg = new TinyReg();

        index_t idx = reg->lease();
        ASSERT_NE(INVALID_INDEX, idx);

        void* pooled = reg->allocate(idx, 40, 8);
        ASSERT_NE(nullptr, pooled);
        EXPECT_TRUE(reg->owns_address(pooled));
        EXPECT_EQ(0u, reg->spill_count());

        void* spilled = reg->allocate(idx, 40, 8);
        ASSERT_NE(nullptr, spilled);
        EXPECT_FALSE(reg->owns_address(spilled));
        EXPECT_EQ(1u, reg->spill_count());

        EXPECT_EQ(FreeStatus::Freed, reg->deallocate(pooled));
        EXPECT_EQ(FreeStatus::OutOfRange, reg->deallocate(spilled));
        TinyPool::system_free(spilled);
        reg->retire(idx);
    }

    // Many threads lease, allocate, hand pages off to be freed by OTHER threads,
    // then retire -- often with frees still in flight. Exercises the retire-vs-
    // last-free CAS and try_release under contention (run me under TSan). Every
    // page must eventually free and every retired pool drain back to the lease
    // free-list, with no index leaked and no underflow.
    TEST(ThreadRegistry, ConcurrentLeaseRetireDrain)
    {
        constexpr index_t POOLS = 8;
        using Pool = MultiPool<Exhaustion::Cascade, Fallback::On, FixedPool<64, 64>>;
        using Registry = ThreadRegistry<Pool, POOLS>;
        static Registry* reg = new Registry();   // leaked; large object

        constexpr int ROUNDS = 2000;
        constexpr int ALLOCS = 16;
        constexpr int FREERS = 4;

        std::vector<std::atomic<void*>> mailbox(256);
        for (auto& slot : mailbox)
        {
            slot.store(nullptr, std::memory_order_relaxed);
        }
        std::atomic<bool> stop{ false };
        std::atomic<int>  in_flight{ 0 };   // pages parked, awaiting a freer

        std::vector<std::thread> freers;
        for (int f = 0; f < FREERS; ++f)
        {
            freers.emplace_back([&]
            {
                while (not stop.load(std::memory_order_acquire) or in_flight.load(std::memory_order_acquire) > 0)
                {
                    for (auto& slot : mailbox)
                    {
                        void* p = slot.exchange(nullptr, std::memory_order_acq_rel);
                        if (p != nullptr)
                        {
                            EXPECT_EQ(FreeStatus::Freed, reg->deallocate(p));
                            in_flight.fetch_sub(1, std::memory_order_acq_rel);
                        }
                    }
                }
            });
        }

        std::vector<std::thread> consumers;
        for (index_t c = 0; c < POOLS; ++c)
        {
            consumers.emplace_back([&]
            {
                for (int round = 0; round < ROUNDS; ++round)
                {
                    index_t idx = reg->lease();
                    if (idx == INVALID_INDEX)
                    {
                        continue;   // every pool leased or pinned right now; retry
                    }
                    for (int a = 0; a < ALLOCS; ++a)
                    {
                        void* p = reg->allocate(idx, 40, 8);
                        ASSERT_NE(nullptr, p);
                        in_flight.fetch_add(1, std::memory_order_acq_rel);

                        bool parked = false;
                        while (not parked)
                        {
                            for (auto& slot : mailbox)
                            {
                                void* expected = nullptr;
                                if (slot.compare_exchange_weak(expected, p, std::memory_order_acq_rel))
                                {
                                    parked = true;
                                    break;
                                }
                            }
                        }
                    }
                    reg->retire(idx);   // thread "exits" while frees are in flight
                }
            });
        }

        for (std::thread& t : consumers)
        {
            t.join();
        }
        stop.store(true, std::memory_order_release);
        for (std::thread& t : freers)
        {
            t.join();
        }

        EXPECT_EQ(0, in_flight.load());
        EXPECT_EQ(0u, reg->retired_undrained_count());

        // Fully recycled: every pool can be leased again.
        for (index_t i = 0; i < POOLS; ++i)
        {
            EXPECT_NE(INVALID_INDEX, reg->lease());
        }
    }

#ifndef NDEBUG
    // A second allocating thread on one resource violates the MPSC invariant and
    // must trip the debug consumer-identity assert (compiled out in release).
    TEST(ConcurrencyDeathTest, SecondConsumerTripsAssert)
    {
        ::testing::FLAGS_gtest_death_test_style = "threadsafe";
        EXPECT_DEATH(
        {
            static RegPool::Storage storage;
            RegPool pool(&storage);
            (void)pool.allocate(40, 8);      // main thread becomes the consumer
            std::thread other([&pool]
            {
                (void)pool.allocate(40, 8);  // second consumer -> assert fires
            });
            other.join();
        },
            "");
    }
#endif
}
