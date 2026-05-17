#ifndef KICKALLOC_THREAD_REGISTRY_H
#define KICKALLOC_THREAD_REGISTRY_H

#include <atomic>
#include <cassert>
#include <new>

#include "kickalloc/multi_pool.h"
#include "kickalloc/os.h"
#include "kickalloc/tagged_index_stack.h"
#include "kickalloc/types.h"

namespace kickalloc
{
    // A fixed array of per-thread pools. A thread leases one pool and is its sole
    // consumer; any thread may free into any pool (frees route by address range).
    // Storage is immutable for process lifetime, so the free-side range scan needs
    // no synchronization. Deferred release: a retiring pool returns to the lease
    // free-list only once its outstanding count reaches zero, so a buffer that
    // outlives its allocating thread is never overwritten by a new lessee.
    template<typename Resource, index_t PoolCount>
    class ThreadRegistry
    {
        static_assert(PoolCount > 0, "need at least one pool");

        // state_ layout: bit63 retiring, bit62 released, bits0..61 outstanding.
        static constexpr uint64_t RETIRING = uint64_t{1} << 63;
        static constexpr uint64_t RELEASED = uint64_t{1} << 62;
        static constexpr uint64_t OUTSTANDING_MASK = RELEASED - 1;

    public:
        ThreadRegistry() noexcept
        {
            for (index_t i = 0; i < PoolCount; ++i)
            {
                ::new (pool_mem(i)) Resource(&storages_[i]);
                state_[i].v.store(0, std::memory_order_relaxed);
            }
            free_indices_.init_full();
        }

        ~ThreadRegistry()
        {
            for (index_t i = 0; i < PoolCount; ++i)
            {
                pool(i)->~Resource();
            }
        }

        ThreadRegistry(ThreadRegistry const&)            = delete;
        ThreadRegistry& operator=(ThreadRegistry const&) = delete;

        // Returns INVALID_INDEX when all pools are leased (caller falls back to
        // the system heap); every failed attempt is counted, never silent.
        [[nodiscard]] index_t lease() noexcept
        {
            index_t idx;
            if (not free_indices_.pop(idx))
            {
                exhausted_.fetch_add(1, std::memory_order_relaxed);
                return INVALID_INDEX;
            }
#ifndef NDEBUG
            // An index reaches the free list only via try_release, which sets
            // RELEASED first; so a leasable pool is always drained.
            uint64_t s = state_[idx].v.load(std::memory_order_relaxed);
            assert((s & RELEASED) or s == 0);
#endif
            state_[idx].v.store(0, std::memory_order_relaxed);
            pool(idx)->reset_consumer_check();   // fresh tenant owns the pool now
            return idx;
        }

        [[nodiscard]] void* allocate(index_t idx, size_t size, size_t align) noexcept
        {
            assert(idx < PoolCount);
            Resource* p = pool(idx);
            void* mem = p->allocate(size, align);
            if (mem != nullptr and p->owns_address(mem))
            {
                // Count only pooled allocations; system-heap spills never gate release.
                state_[idx].v.fetch_add(1, std::memory_order_acq_rel);
            }
            return mem;
        }

        bool owns_address(void const* address) const noexcept
        {
            for (index_t i = 0; i < PoolCount; ++i)
            {
                if (pool(i)->owns_address(address))
                {
                    return true;
                }
            }
            return false;
        }

        // Page size of the pool page owning the address; 0 when no pool does.
        size_t owning_page_size(void const* address) const noexcept
        {
            for (index_t i = 0; i < PoolCount; ++i)
            {
                size_t page = pool(i)->owning_page_size(address);
                if (page != 0)
                {
                    return page;
                }
            }
            return 0;
        }

        // Free a pointer in a single range scan. Freed/Rejected both mean a pool
        // owned the address; OutOfRange means foreign (system-heap or pre-init
        // pointer) -- the caller routes those to the system heap. A Rejected
        // (detected double/interior) free invokes the rejected handler, so the
        // fault is reported, not just refused.
        [[nodiscard]] FreeStatus deallocate(void* address) noexcept
        {
            for (index_t i = 0; i < PoolCount; ++i)
            {
                FreeStatus status = pool(i)->deallocate(address);
                if (status == FreeStatus::OutOfRange)
                {
                    continue;
                }
                // Decrement only on a real free: an interior or double free is
                // Rejected by the pool and must not underflow the count. The
                // address is in range either way, so it is never system-freed.
                if (status == FreeStatus::Freed)
                {
                    uint64_t prev = state_[i].v.fetch_sub(1, std::memory_order_acq_rel);
                    assert((prev & OUTSTANDING_MASK) > 0 and "outstanding underflow: double free?");
                    if ((prev & RETIRING) and ((prev & OUTSTANDING_MASK) == 1))
                    {
                        try_release(i);
                    }
                }
                else
                {
                    PointerHandler h = rejected_handler_.load(std::memory_order_acquire);
                    if (h != nullptr)
                    {
                        // A handler that frees the reported pointer would come
                        // straight back here (the pointer stays Rejected):
                        // suppress nested reports instead of recursing.
                        thread_local bool in_handler = false;
                        if (not in_handler)
                        {
                            in_handler = true;
                            h(address);
                            in_handler = false;
                        }
                    }
                }
                return status;
            }
            return FreeStatus::OutOfRange;
        }

        // Called from the thread-exit lease guard.
        void retire(index_t idx) noexcept
        {
            assert(idx < PoolCount);
            uint64_t prev = state_[idx].v.fetch_or(RETIRING, std::memory_order_acq_rel);
            if (not (prev & RETIRING))
            {
                // Count of pools currently pinned (retiring, not yet released);
                // try_release decrements it when the pool finally drains.
                retired_undrained_.fetch_add(1, std::memory_order_relaxed);
            }
            if ((prev & OUTSTANDING_MASK) == 0)
            {
                try_release(idx);
            }
        }

        // Commit + pin every byte the registry ever touches: page storage AND
        // control state (head/links/page states/lease stack) -- all are members
        // of this object. mlock population commits the frames without touching
        // their contents, so this is safe with allocations already live (unlike
        // FixedPool::prefault). Call once at startup, before any RT section.
        // false means some range is NOT pinned: the RT residency guarantee is
        // not in place -- treat as a startup failure.
        [[nodiscard]] bool prefault_and_lock() noexcept
        {
            return os::lock_memory(this, sizeof(*this));
        }

        // Reported on the freeing thread whenever a pool detects a double or
        // interior free. nullptr disables (counting still happens per pool).
        // The handler must not free the reported pointer -- it is still owned
        // by its pool; nested reports from inside a handler are suppressed.
        void set_rejected_handler(PointerHandler handler) noexcept
        {
            rejected_handler_.store(handler, std::memory_order_release);
        }

        // See detail::current_index: allocations from a thread whose lease was
        // already destroyed (TLS teardown) bypass the pools permanently.
        void note_retired_thread_alloc() noexcept
        {
            retired_thread_allocs_.fetch_add(1, std::memory_order_relaxed);
        }

        uint64_t retired_thread_alloc_count() const noexcept
        {
            return retired_thread_allocs_.load(std::memory_order_relaxed);
        }

        // Metrics -- surfaced so leaks/exhaustion are observable, not silent.
        // exhausted_count counts failed lease attempts: with a retrying caller
        // that is roughly "allocations made while all pools were leased".
        uint64_t exhausted_count()         const noexcept { return exhausted_.load(std::memory_order_relaxed); }
        uint64_t retired_undrained_count() const noexcept { return retired_undrained_.load(std::memory_order_relaxed); }

        // Pool-exhaustion allocations served by the system heap, summed over pools.
        uint64_t spill_count() const noexcept
        {
            uint64_t total = 0;
            for (index_t i = 0; i < PoolCount; ++i)
            {
                total += pool(i)->spill_count();
            }
            return total;
        }

        // Detected double/interior frees, summed over pools.
        uint64_t rejected_count() const noexcept
        {
            uint64_t total = 0;
            for (index_t i = 0; i < PoolCount; ++i)
            {
                total += pool(i)->rejected_count();
            }
            return total;
        }

    private:
        Resource* pool(index_t i) noexcept
        {
            return std::launder(reinterpret_cast<Resource*>(pool_mem(i)));
        }
        Resource const* pool(index_t i) const noexcept
        {
            return std::launder(reinterpret_cast<Resource const*>(pool_mem(i)));
        }
        void*       pool_mem(index_t i) noexcept       { return &pools_raw_[i * sizeof(Resource)]; }
        void const* pool_mem(index_t i) const noexcept { return &pools_raw_[i * sizeof(Resource)]; }

        // Returns the index to the lease free-list exactly once (CAS on RELEASED).
        void try_release(index_t idx) noexcept
        {
            uint64_t s = state_[idx].v.load(std::memory_order_acquire);
            for (;;)
            {
                if (not (s & RETIRING))
                {
                    return;
                }
                if (s & RELEASED)
                {
                    return;
                }
                if ((s & OUTSTANDING_MASK) != 0)
                {
                    return;
                }
                if (state_[idx].v.compare_exchange_weak(s, s | RELEASED,
                                                        std::memory_order_acq_rel, std::memory_order_acquire))
                {
                    retired_undrained_.fetch_sub(1, std::memory_order_relaxed);
                    free_indices_.push(idx);
                    return;
                }
            }
        }

        // Per-pool outstanding/retire state, one per cache line: it is touched on
        // every alloc/free of that pool by different threads, so packing several
        // into a line would false-share across cores on the hot path.
        struct alignas(CACHE_LINE_SIZE) PaddedState
        {
            std::atomic<uint64_t> v{ 0 };
        };

        // Control state deliberately precedes the page storage: a linear overrun
        // off a page then runs past the object instead of into the free-list
        // heads and pool base pointers.
        alignas(Resource) unsigned char pools_raw_[sizeof(Resource) * PoolCount];
        PaddedState state_[PoolCount];
        TaggedIndexStack<PoolCount> free_indices_;

        std::atomic<uint64_t> exhausted_{ 0 };
        std::atomic<uint64_t> retired_undrained_{ 0 };
        std::atomic<uint64_t> retired_thread_allocs_{ 0 };
        std::atomic<PointerHandler> rejected_handler_{ nullptr };

        typename Resource::Storage storages_[PoolCount];
    };
}

#endif
