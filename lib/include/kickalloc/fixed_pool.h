#ifndef KICKALLOC_FIXED_POOL_H
#define KICKALLOC_FIXED_POOL_H

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>

#include "kickalloc/mpsc_index_queue.h"
#include "kickalloc/os.h"
#include "kickalloc/types.h"

// Stats (consumption / peak / free pages) are diagnostics only. Define
// KICKALLOC_ENABLE_STATS to 0 in an RT build so they add no jitter to the hot
// path. The value changes FixedPool's layout: it must be uniform across every
// TU of a program (ODR).
#ifndef KICKALLOC_ENABLE_STATS
#define KICKALLOC_ENABLE_STATS 1
#endif

// Strongest alignment a tier may promise; page bases beyond it are only
// guaranteed modulo the OS page. Raise on 16 KiB-page platforms.
#ifndef KICKALLOC_MAX_TIER_ALIGN
#define KICKALLOC_MAX_TIER_ALIGN 4096
#endif

namespace kickalloc
{
    // Outcome of returning a pointer to a pool. Freed and Rejected both mean the
    // pool owns the address (the caller must never hand it to the system heap);
    // OutOfRange means it does not, so a multi-tier caller keeps searching.
    enum class FreeStatus
    {
        Freed,        // page returned to the free list
        OutOfRange,   // address not within this pool's range
        Rejected      // in range but refused: interior pointer, or double/invalid free
    };

    // Wait-free fixed-size pool. Always hands back a full page. MPSC: at most
    // one allocating thread (the consumer); any thread may free (producers).
    //
    // The free list is a wait-free MPSC index FIFO (MpscIndexQueue) whose links
    // live OUT OF BAND -- never inside the pages -- so a use-after-free write or
    // a buffer overrun into a pooled page cannot corrupt the free list. A
    // per-page allocation state makes a double or invalid free fail loud
    // (Rejected) instead of queuing a live page twice. Detection limits: a stale
    // pointer whose page was since reallocated passes the state check (inherent
    // to address reuse), and a pointer off by an exact multiple of PageSize
    // frees the neighbouring live page.
    //
    // WCET: both hot paths are wait-free with a hard constant bound -- deallocate
    // is one exchange plus two stores (no retry loop), try_allocate is at most
    // two link hops (no CAS: the consumer owns the queue head). The price is
    // visibility, not time: a freer preempted mid-push temporarily hides its
    // page (and pages freed after it), so try_allocate can report empty while
    // such frees are in flight -- see MpscIndexQueue. Pages recycle FIFO.
    //
    // Storage is caller-provided (BSS, mmap'd once, or a linker-placed section);
    // the pool owns no backing bytes. PageSize must be a multiple of every
    // alignment a page is asked to satisfy (enforced by alignment() + MultiPool
    // routing).
    template<size_t PageSize, size_t PageCount>
    class FixedPool
    {
        static_assert(PageSize > 0, "a zero-byte page is useless");
        static_assert(PageCount > 0, "an empty pool is useless");
        static_assert(PageCount <= 0xFFFFFFFDu,
                      "max index plus the free-list stub must not collide with the sentinel");
        static_assert(PageCount <= SIZE_MAX / PageSize, "pool size overflows size_t");

        // Largest power-of-two divisor of PageSize, capped at one OS page. A page
        // base sits at base + i*PageSize, so this is the strongest alignment every
        // page can guarantee when the base is aligned to it.
        static constexpr size_t lowest_set_bit(size_t v)
        {
            return v & (size_t{0} - v);
        }
        static constexpr size_t MAX_TIER_ALIGN = KICKALLOC_MAX_TIER_ALIGN;

        // Per-page allocation state, gating fail-loud double-free detection.
        static constexpr uint8_t PAGE_FREE      = 0;
        static constexpr uint8_t PAGE_ALLOCATED = 1;

    public:
        static constexpr size_t page_size()  { return PageSize;  }
        static constexpr size_t page_count() { return PageCount; }
        static constexpr size_t pool_size()  { return PageSize * PageCount; }

        static constexpr size_t alignment()
        {
            size_t a = lowest_set_bit(PageSize);
            if (a > MAX_TIER_ALIGN)
            {
                a = MAX_TIER_ALIGN;
            }
            return a;
        }

        static constexpr size_t required_bytes() { return pool_size(); }

        // Caller-provided backing store, aligned to what this tier promises.
        struct alignas(FixedPool::alignment()) Storage
        {
            unsigned char bytes[PageSize * PageCount];
        };

        explicit FixedPool(Storage& location) : FixedPool(&location) {}

        explicit FixedPool(Storage* location)
            : pool_{bytes_of(location)}
        {
            init();
        }

        ~FixedPool() = default;

        FixedPool(FixedPool const&)            = delete;
        FixedPool& operator=(FixedPool const&) = delete;

        // (Re)build the free list and mark every page free. Startup only, not
        // concurrency-safe; the pool must be quiescent. rejected_count() is
        // fault history and survives re-init.
        void init() noexcept
        {
            free_list_.init_full();
            for (index_t i = 0; i < PageCount; ++i)
            {
                state_[i].store(PAGE_FREE, std::memory_order_relaxed);
            }
#if KICKALLOC_ENABLE_STATS
            allocated_.store(0, std::memory_order_relaxed);
            peak_.store(0, std::memory_order_relaxed);
#endif
        }

        // Pop a page. Returns nullptr when empty -- never throws, never blocks.
        [[nodiscard]] void* try_allocate() noexcept
        {
            index_t idx;
            if (not free_list_.pop(idx))
            {
                return nullptr;
            }
            // Off the free list and owned solely by this (single) consumer until
            // handed out, so marking it cannot race a concurrent free. The
            // release is load-bearing beyond double-free detection: paired with
            // the freer's acquire CAS it is the pop->re-push synchronization the
            // queue's reuse contract requires (see MpscIndexQueue).
            state_[idx].store(PAGE_ALLOCATED, std::memory_order_release);
#if KICKALLOC_ENABLE_STATS
            record_allocated();
#endif
            return page_at(idx);
        }

        // Push a page back. OutOfRange if the address is foreign to this pool;
        // Rejected for an interior pointer or a double/invalid free. A rejected
        // free never touches the list, so a live page is never queued twice; it
        // is counted in rejected_count() so the fault is observable.
        [[nodiscard]] FreeStatus deallocate(void* address) noexcept
        {
            std::uintptr_t a    = reinterpret_cast<std::uintptr_t>(address);
            std::uintptr_t base = reinterpret_cast<std::uintptr_t>(pool_);
            if (a < base or a >= base + pool_size())
            {
                return FreeStatus::OutOfRange;
            }

            // Integer offset: the pointer may be foreign (every tier probes every
            // free), so pointer subtraction would be cross-object UB.
            size_t offset = static_cast<size_t>(a - base);
            if (offset % PageSize != 0)
            {
                // Interior pointer: not a valid page base. Rounding it down would
                // free a live page and hand it out twice.
                rejected_.fetch_add(1, std::memory_order_relaxed);
                return FreeStatus::Rejected;
            }

            index_t idx = static_cast<index_t>(offset / PageSize);

            // Claim the page: exactly one free of a live page wins this CAS. A
            // second (double) free, or a free of a never-allocated page, finds the
            // state already FREE and is refused before the list is touched.
            uint8_t expected = PAGE_ALLOCATED;
            if (not state_[idx].compare_exchange_strong(expected, PAGE_FREE,
                                                        std::memory_order_acq_rel, std::memory_order_relaxed))
            {
                rejected_.fetch_add(1, std::memory_order_relaxed);
                return FreeStatus::Rejected;
            }

            free_list_.push(idx);
#if KICKALLOC_ENABLE_STATS
            allocated_.fetch_sub(1, std::memory_order_relaxed);
#endif
            return FreeStatus::Freed;
        }

        bool is_address_in_pool(void const* address) const noexcept
        {
            // Integer comparison: relational operators on pointers into distinct
            // objects are UB, and this runs on every free across every tier.
            std::uintptr_t a    = reinterpret_cast<std::uintptr_t>(address);
            std::uintptr_t base = reinterpret_cast<std::uintptr_t>(pool_);
            return a >= base and a < (base + pool_size());
        }

        // PageSize when address is an exact page base of this pool; 0 for
        // foreign AND interior pointers (an interior pointer must never be
        // treated as a resizable/queryable block).
        size_t owning_page_size(void const* address) const noexcept
        {
            std::uintptr_t a    = reinterpret_cast<std::uintptr_t>(address);
            std::uintptr_t base = reinterpret_cast<std::uintptr_t>(pool_);
            if (a < base or a >= base + pool_size())
            {
                return 0;
            }
            if ((a - base) % PageSize != 0)
            {
                return 0;
            }
            return PageSize;
        }

        // Commit physical frames by first touch, for deployments that cannot
        // mlock (lock_memory commits AND pins, and is safe with live pages --
        // prefer it). Rebuilds the free list, so it refuses unless the pool is
        // provably quiescent: every page FREE *and* every page reachable in the
        // queue. The reachability walk is what catches a free preempted between
        // its state CAS and its push -- the state scan alone cannot see it.
        // Once both checks pass no legitimate free can arrive (no page is
        // owned), so the rebuild races nothing. Startup only.
        [[nodiscard]] bool prefault() noexcept
        {
            for (index_t i = 0; i < PageCount; ++i)
            {
                if (state_[i].load(std::memory_order_acquire) != PAGE_FREE)
                {
                    return false;
                }
            }
            if (not free_list_.holds_all())
            {
                return false;   // a free is still in flight
            }
            std::memset(pool_, 0, required_bytes());
            init();
            return true;
        }

        // Locks the backing store AND this control block (the free-list head,
        // links and page states live here, and are touched on every alloc/free).
        // mlock population commits the frames, so a successful lock also
        // prefaults -- without touching page contents, hence safe at any time.
        [[nodiscard]] bool lock_memory() noexcept
        {
            bool ok = os::lock_memory(pool_, required_bytes());
            ok = os::lock_memory(this, sizeof(*this)) and ok;
            return ok;
        }

        // Page-granular: may unpin neighbouring bytes locked by another range.
        void unlock_memory() noexcept
        {
            os::unlock_memory(pool_, required_bytes());
            os::unlock_memory(this, sizeof(*this));
        }

        // Detected double/interior frees. Always compiled: this is the fail-loud
        // safety signal, not a diagnostic.
        uint64_t rejected_count() const noexcept
        {
            return rejected_.load(std::memory_order_relaxed);
        }

#if KICKALLOC_ENABLE_STATS
        size_t consumption()      const noexcept { return allocated_.load(std::memory_order_relaxed) * PageSize; }
        size_t peak_consumption() const noexcept { return peak_.load(std::memory_order_relaxed) * PageSize; }
        size_t free_pages()       const noexcept { return PageCount - allocated_.load(std::memory_order_relaxed); }
#endif

    private:
        static unsigned char* bytes_of(Storage* location) noexcept
        {
            assert(location != nullptr);
            // Decayed element pointer: arithmetic must start from the array, not
            // from a reinterpret_cast of the enclosing Storage object.
            return location->bytes;
        }

        unsigned char* page_at(index_t idx) const noexcept
        {
            return pool_ + (static_cast<size_t>(idx) * PageSize);
        }

#if KICKALLOC_ENABLE_STATS
        void record_allocated() noexcept
        {
            size_t live = allocated_.fetch_add(1, std::memory_order_relaxed) + 1;
            // peak_ is single-writer (only the consumer allocates), so a plain
            // load/store max is race-free -- no CAS loop even with stats on.
            if (live > peak_.load(std::memory_order_relaxed))
            {
                peak_.store(live, std::memory_order_relaxed);
            }
        }
#endif

        // pool_ is read on every free (range check) and immutable after
        // construction; it precedes the cache-line-aligned stack so it never
        // shares a line with the contended head.
        unsigned char* pool_;
        std::atomic<uint64_t> rejected_{ 0 };

        // Free-list links and per-page allocation state are out of band: kept in
        // the pool object, never inside the pooled pages, so page corruption
        // stays local and a double free is detectable. ~5 bytes per page.
        MpscIndexQueue<static_cast<index_t>(PageCount)> free_list_;
        std::atomic<uint8_t> state_[PageCount] {};

#if KICKALLOC_ENABLE_STATS
        std::atomic<size_t> allocated_{ 0 };
        std::atomic<size_t> peak_{ 0 };
#endif
    };
}

#endif
