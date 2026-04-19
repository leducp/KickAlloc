#ifndef KICKALLOC_MPSC_INDEX_QUEUE_H
#define KICKALLOC_MPSC_INDEX_QUEUE_H

#include <atomic>
#include <cstdint>

#include "kickalloc/types.h"

namespace kickalloc
{
    // Wait-free MPSC intrusive FIFO of indices 0..Count-1 (Vyukov-style). The
    // "next" links live in an atomic side array (out of band, never inside the
    // indexed storage). A phantom stub index (== Count) circulates through the
    // queue so every real index is poppable down to the last one.
    //
    // WCET:
    //  - push (any thread): one relaxed store, one exchange, one release store.
    //    No loop, no CAS -- wait-free and population-oblivious.
    //  - pop (the single consumer): at most two link hops (one stub recycle).
    //    head_ is consumer-private, so there is no CAS on this side either.
    //
    // Visibility: an index becomes poppable when its pusher's final link store
    // lands. A pusher preempted between its exchange and that store temporarily
    // hides its index and any pushed after it -- never indices pushed before.
    // pop then reports empty; the caller treats it as exhaustion. This bounded,
    // self-resolving under-report is the price of a hard per-call bound on both
    // ends (the CAS-loop alternative retries unboundedly under churn instead).
    //
    // Reuse contract: an index popped on the consumer may only be re-pushed by
    // a thread that has synchronized with that pop (FixedPool provides this via
    // the page-state release/acquire pair). Without that edge, a stale link
    // from the index's previous life could be observed and corrupt the chain.
    //
    // init_full() must run before first use; the constructor leaves links
    // uninitialized.
    template<index_t Count>
    class MpscIndexQueue
    {
        static_assert(Count > 0, "an empty queue is useless");
        static_assert(Count <= INVALID_INDEX - 2,
                      "indices plus the stub must not collide with the sentinel");

        static constexpr index_t STUB = Count;

    public:
        // Chain every index in order, stub last: 0 -> 1 -> ... -> Count-1 ->
        // STUB. Startup only, not concurrency-safe.
        void init_full() noexcept
        {
            for (index_t i = 0; i < Count; ++i)
            {
                links_[i].store(i + 1, std::memory_order_relaxed);   // Count == STUB
            }
            links_[STUB].store(INVALID_INDEX, std::memory_order_relaxed);
            head_ = 0;
            tail_.store(STUB, std::memory_order_relaxed);
        }

        void push(index_t idx) noexcept
        {
            links_[idx].store(INVALID_INDEX, std::memory_order_relaxed);
            index_t prev = tail_.exchange(idx, std::memory_order_acq_rel);
            // This release store publishes everything the pushing thread wrote
            // before the push (payload, page state) to the consumer that later
            // acquire-loads this link.
            links_[prev].store(idx, std::memory_order_release);
        }

        // True iff every one of the Count indices is reachable from the head.
        // Detects a push still in flight (its link store not yet landed), which
        // a per-index state scan cannot see. Consumer-side only, O(Count);
        // meant for startup guards, not the hot path.
        [[nodiscard]] bool holds_all() const noexcept
        {
            index_t reachable = 0;
            index_t h = head_;
            for (index_t hops = 0; hops < Count + 1; ++hops)
            {
                if (h != STUB)
                {
                    ++reachable;
                }
                h = links_[h].load(std::memory_order_acquire);
                if (h == INVALID_INDEX)
                {
                    break;
                }
            }
            return reachable == Count;
        }

        [[nodiscard]] bool pop(index_t& out) noexcept
        {
            // At most two hops: the stub can be encountered once (there is only
            // one), and it is recycled to the tail before the second hop.
            for (int hop = 0; hop < 2; ++hop)
            {
                index_t h    = head_;
                index_t next = links_[h].load(std::memory_order_acquire);
                if (next == INVALID_INDEX)
                {
                    return false;   // empty, or the newest pushes are in flight
                }
                // h is detached: no pusher can obtain h from the exchange again
                // until h is re-pushed, so its link slot is quiescent.
                head_ = next;
                if (h == STUB)
                {
                    push(STUB);
                    continue;
                }
                out = h;
                return true;
            }
            return false;
        }

    private:
        // Consumer-private; only init_full and the single popper touch it.
        index_t head_{ 0 };

        // Producers exchange tail_ on every push; keep it off the consumer's
        // and the links' cache lines.
        alignas(CACHE_LINE_SIZE) std::atomic<index_t> tail_{ 0 };
        static_assert(std::atomic<index_t>::is_always_lock_free,
                      "target lacks a lock-free 32-bit atomic");
        unsigned char pad_[CACHE_LINE_SIZE - sizeof(std::atomic<index_t>)];

        // Value-initialized: C++17's atomic default ctor formally leaves the
        // object uninitialized, and even the first store would be citable.
        std::atomic<index_t> links_[Count + 1] {};
    };
}

#endif
