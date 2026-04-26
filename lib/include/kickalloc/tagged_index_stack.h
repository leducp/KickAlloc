#ifndef KICKALLOC_TAGGED_INDEX_STACK_H
#define KICKALLOC_TAGGED_INDEX_STACK_H

#include <atomic>
#include <cstdint>

#include "kickalloc/types.h"

namespace kickalloc
{
    // Lock-free Treiber stack of indices 0..Count-1. The "next" links live in an
    // atomic side array (out of band, never inside the indexed storage), so it is
    // MPMC-correct: any thread may push or pop concurrently.
    //
    // The head packs a 32-bit ABA tag with the top index; the tag can alias only
    // after 2^32 head commits during one stalled operation. With a single popper
    // (MPSC use) aliasing is impossible: pushes during the popper's stall are
    // bounded by Count.
    //
    // WCET: lock-free, not wait-free. A CAS retry happens only when another
    // thread commits a push or pop first, so a call's retry count is bounded by
    // the number of head commits by OTHER threads during the call -- ALL commits,
    // including a single consumer's own churn, not just competing pushers. A hard
    // per-call bound therefore requires bounding total concurrent activity on
    // this stack.
    //
    // init_full() must run before first use; the constructor leaves links
    // uninitialized.
    template<index_t Count>
    class TaggedIndexStack
    {
        static_assert(Count > 0, "an empty stack is useless");
        static_assert(Count <= INVALID_INDEX - 1,
                      "max valid index must not collide with the sentinel");

    public:
        // Link every index: 0 -> 1 -> ... -> Count-1 -> sentinel; reset the tag.
        // Startup only, not concurrency-safe.
        void init_full() noexcept
        {
            for (index_t i = 0; i + 1 < Count; ++i)
            {
                links_[i].store(i + 1, std::memory_order_relaxed);
            }
            links_[Count - 1].store(INVALID_INDEX, std::memory_order_relaxed);
            head_.store(pack(0, 0), std::memory_order_relaxed);
        }

        [[nodiscard]] bool pop(index_t& out) noexcept
        {
            uint64_t h = head_.load(std::memory_order_acquire);
            for (;;)
            {
                index_t idx = index_of(h);
                if (idx == INVALID_INDEX)
                {
                    return false;
                }
                // Re-read the link from the freshly loaded head every iteration:
                // compare_exchange_weak may fail spuriously, so a stale link must
                // never reach the CAS.
                index_t next = links_[idx].load(std::memory_order_acquire);
                uint64_t nh  = pack(tag_of(h) + 1, next);
                if (head_.compare_exchange_weak(h, nh,
                                                std::memory_order_acq_rel, std::memory_order_acquire))
                {
                    out = idx;
                    return true;
                }
            }
        }

        void push(index_t idx) noexcept
        {
            uint64_t h = head_.load(std::memory_order_acquire);
            for (;;)
            {
                links_[idx].store(index_of(h), std::memory_order_relaxed);
                uint64_t nh = pack(tag_of(h) + 1, idx);
                // The release CAS publishes the link store above and everything
                // the pushing thread wrote before the push (payload visibility
                // for a popper that acquires the head).
                if (head_.compare_exchange_weak(h, nh,
                                                std::memory_order_release, std::memory_order_relaxed))
                {
                    return;
                }
            }
        }

    private:
        static constexpr uint64_t pack(uint32_t tag, index_t idx)
        {
            return (static_cast<uint64_t>(tag) << 32) | static_cast<uint64_t>(idx);
        }
        static constexpr uint32_t tag_of(uint64_t h)   { return static_cast<uint32_t>(h >> 32); }
        static constexpr index_t  index_of(uint64_t h) { return static_cast<index_t>(h & INVALID_INDEX); }

        alignas(CACHE_LINE_SIZE) std::atomic<uint64_t> head_{ 0 };
        static_assert(std::atomic<uint64_t>::is_always_lock_free,
                      "target lacks a lock-free 64-bit atomic; the stack would not be lock-free");
        // Keep the contended head off the links' cache lines.
        unsigned char pad_[CACHE_LINE_SIZE - sizeof(std::atomic<uint64_t>)];

        // Value-initialized: C++17's atomic default ctor formally leaves the
        // object uninitialized, and even the first store would be citable.
        std::atomic<index_t> links_[Count] {};
    };
}

#endif
