/// Micro-benchmarks: kickalloc vs the standard allocator.
///
/// The point is not raw throughput but the RT trade -- O(1), flat-across-sizes
/// latency with a bounded tail, paid for in memory. Google Benchmark reports the
/// mean; the manual percentile cases capture the p99/max tail that a general
/// allocator spikes on and a pool does not.
///
/// Caveat: build with KICKALLOC_ENABLE_STATS=0 to measure the RT configuration;
/// the default build includes the stats atomics.

#include <benchmark/benchmark.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory_resource>
#include <thread>
#include <vector>

#include "kickalloc/containers.h"
#include "kickalloc/multi_pool.h"
#include "kickalloc/pool_allocator.h"

using namespace kickalloc;

namespace
{
    using BenchPool = MultiPool<Exhaustion::Cascade, Fallback::On,
                                FixedPool<64, 8192>, FixedPool<1024, 4096>, FixedPool<65536, 256>>;

    BenchPool& bench_pool()
    {
        static BenchPool::Storage* storage = new BenchPool::Storage();
        static BenchPool pool(storage);
        return pool;
    }
}

// --- Raw alloc/dealloc latency, one size per tier ---

static void BM_PoolAllocFree(benchmark::State& state)
{
    BenchPool& pool = bench_pool();
    size_t size = static_cast<size_t>(state.range(0));
    for (auto _ : state)
    {
        void* p = pool.allocate(size, alignof(std::max_align_t));
        benchmark::DoNotOptimize(p);
        FreeStatus status = pool.deallocate(p);
        benchmark::DoNotOptimize(status);
    }
}
BENCHMARK(BM_PoolAllocFree)->Arg(48)->Arg(800)->Arg(40000);

static void BM_MallocFree(benchmark::State& state)
{
    size_t size = static_cast<size_t>(state.range(0));
    for (auto _ : state)
    {
        void* p = std::malloc(size);
        benchmark::DoNotOptimize(p);
        std::free(p);
    }
}
BENCHMARK(BM_MallocFree)->Arg(48)->Arg(800)->Arg(40000);

static void BM_PmrAllocFree(benchmark::State& state)
{
    std::pmr::unsynchronized_pool_resource res;
    size_t size = static_cast<size_t>(state.range(0));
    for (auto _ : state)
    {
        void* p = res.allocate(size, alignof(std::max_align_t));
        benchmark::DoNotOptimize(p);
        res.deallocate(p, size, alignof(std::max_align_t));
    }
}
BENCHMARK(BM_PmrAllocFree)->Arg(48)->Arg(800)->Arg(40000);

// --- Contended free: the WCET-relevant case ---
// Remote threads free while the consumer churns alloc/free on the same pool,
// so every head CAS contends. This is the bound the WCET argument cares about;
// the uncontended cases above are the best case, not the promise.

static void BM_PoolAllocFreeContended(benchmark::State& state)
{
    using ContendedPool = MultiPool<Exhaustion::Cascade, Fallback::On, FixedPool<64, 8192>>;
    static ContendedPool::Storage* storage = new ContendedPool::Storage();
    static ContendedPool pool(storage);

    constexpr int FREERS = 3;
    std::vector<std::atomic<void*>> mailbox(64);
    for (auto& slot : mailbox)
    {
        slot.store(nullptr, std::memory_order_relaxed);
    }
    std::atomic<bool> stop{ false };

    std::vector<std::thread> freers;
    for (int f = 0; f < FREERS; ++f)
    {
        freers.emplace_back([&]
        {
            while (not stop.load(std::memory_order_acquire))
            {
                for (auto& slot : mailbox)
                {
                    void* p = slot.exchange(nullptr, std::memory_order_acq_rel);
                    if (p != nullptr)
                    {
                        FreeStatus status = pool.deallocate(p);
                        benchmark::DoNotOptimize(status);
                    }
                }
            }
        });
    }

    size_t iter = 0;
    for (auto _ : state)
    {
        void* p = pool.allocate(48, alignof(std::max_align_t));
        benchmark::DoNotOptimize(p);
        size_t slot = iter++ % mailbox.size();
        void* expected = nullptr;
        if (not mailbox[slot].compare_exchange_strong(expected, p, std::memory_order_acq_rel))
        {
            // Slot occupied: free directly (consumer churn -- also contended).
            FreeStatus status = pool.deallocate(p);
            benchmark::DoNotOptimize(status);
        }
    }

    stop.store(true, std::memory_order_release);
    for (std::thread& t : freers)
    {
        t.join();
    }
    for (auto& slot : mailbox)
    {
        void* p = slot.exchange(nullptr, std::memory_order_acq_rel);
        if (p != nullptr)
        {
            FreeStatus status = pool.deallocate(p);
            benchmark::DoNotOptimize(status);
        }
    }
}
BENCHMARK(BM_PoolAllocFreeContended);

// --- Container growth: kickalloc::vector vs std::vector ---

static void BM_KickallocVectorPush(benchmark::State& state)
{
    size_t n = static_cast<size_t>(state.range(0));
    for (auto _ : state)
    {
        kickalloc::vector<int> v;
        for (size_t i = 0; i < n; ++i)
        {
            v.push_back(static_cast<int>(i));
        }
        benchmark::DoNotOptimize(v.data());
    }
}
BENCHMARK(BM_KickallocVectorPush)->Arg(1000)->Arg(100000);

static void BM_StdVectorPush(benchmark::State& state)
{
    size_t n = static_cast<size_t>(state.range(0));
    for (auto _ : state)
    {
        std::vector<int> v;
        for (size_t i = 0; i < n; ++i)
        {
            v.push_back(static_cast<int>(i));
        }
        benchmark::DoNotOptimize(v.data());
    }
}
BENCHMARK(BM_StdVectorPush)->Arg(1000)->Arg(100000);

// --- Tail latency: report p50/p99/max, not just the mean ---
// Each sample times a full alloc+free PAIR (the free path is where remote
// contention bites, so excluding it would hide regressions). The two clock
// reads (~20-40 ns) are inside every sample for every competitor alike; treat
// small absolute differences as noise, the tail shape as signal.

template<typename AllocFn, typename FreeFn>
static void percentile_probe(benchmark::State& state, AllocFn alloc, FreeFn free_fn)
{
    std::vector<double> samples;
    samples.reserve(1u << 16);
    for (auto _ : state)
    {
        auto t0 = std::chrono::steady_clock::now();
        void* p = alloc();
        benchmark::DoNotOptimize(p);
        free_fn(p);
        auto t1 = std::chrono::steady_clock::now();
        samples.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count());
    }
    std::sort(samples.begin(), samples.end());
    auto pct = [&](double q)
    {
        if (samples.empty())
        {
            return 0.0;
        }
        size_t idx = static_cast<size_t>(q * (samples.size() - 1));
        return samples[idx];
    };
    double max_ns = 0.0;
    if (not samples.empty())
    {
        max_ns = samples.back();
    }
    state.counters["pair_p50_ns"] = pct(0.50);
    state.counters["pair_p99_ns"] = pct(0.99);
    state.counters["pair_max_ns"] = max_ns;
}

static void BM_PoolTail(benchmark::State& state)
{
    BenchPool& pool = bench_pool();
    percentile_probe(state,
                     [&] { return pool.allocate(800, alignof(std::max_align_t)); },
                     [&](void* p)
                     {
                         FreeStatus status = pool.deallocate(p);
                         benchmark::DoNotOptimize(status);
                     });
}
BENCHMARK(BM_PoolTail);

static void BM_MallocTail(benchmark::State& state)
{
    percentile_probe(state,
                     [] { return std::malloc(800); },
                     [](void* p) { std::free(p); });
}
BENCHMARK(BM_MallocTail);

BENCHMARK_MAIN();
