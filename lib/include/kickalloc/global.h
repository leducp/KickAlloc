#ifndef KICKALLOC_GLOBAL_H
#define KICKALLOC_GLOBAL_H

#include "kickalloc/types.h"

// Public control surface for the optional overrides: the global operator
// new/delete family (kickalloc_global) and the malloc family (kickalloc_malloc).
// Both route every allocation through one shared per-thread pool registry; this
// header tunes the escape hatches and reads the fault/exhaustion metrics.
//
// As with malloc itself (POSIX: not async-signal-safe), allocating from a
// signal handler is unsupported.
namespace kickalloc
{
    namespace global
    {
        // Called when a free receives a pointer no pool owns (system-heap spill,
        // or memory not allocated through the overrides). Default (nullptr):
        // route to the system heap's free. A robot stack must not abort here.
        using UnknownPointerHandler = PointerHandler;

        void set_unknown_pointer_handler(UnknownPointerHandler handler);

        // Called on the freeing thread when a pool detects and refuses a double
        // or interior free. The fault is also counted (rejected_free_count) with
        // or without a handler. nullptr disables the callback. The handler must
        // not free the reported pointer (it is still owned by its pool); nested
        // reports from inside a handler are suppressed.
        using RejectedFreeHandler = PointerHandler;

        void set_rejected_free_handler(RejectedFreeHandler handler);

        // Failed lease attempts (all pools leased; the allocation went to the
        // system heap). Retried on every allocation, so under sustained
        // exhaustion this counts allocations, not threads.
        uint64_t exhausted_count();

        // Pools currently pinned by a buffer that outlived its allocating thread
        // (retired but not yet drained). A growing value warns of the index leak.
        uint64_t retired_undrained_count();

        // Allocations served by the system heap because every fitting tier of
        // the leased pool reported empty. Non-zero means either undersized
        // geometry OR a transient false-empty (a freer preempted mid-push
        // briefly hides its page -- see FixedPool): the allocation left the
        // pools either way.
        uint64_t spill_count();

        // Detected double/interior frees refused by the pools.
        uint64_t rejected_free_count();

        // Allocations made by a thread AFTER its lease's TLS destructor ran
        // (late TLS-destructor allocations): they live on the system heap for
        // the rest of that thread's life. Growing value -> some thread
        // allocates during teardown.
        uint64_t retired_thread_alloc_count();

        // Whether a pool of the override registry owns the address. Diagnostics
        // and startup canaries (e.g. asserting the override is actually linked).
        bool pool_owns(void const* address);

        // Commit + mlock every pool page and all allocator control state, up
        // front and without touching contents -- safe even after allocations
        // happened (static initializers allocate before main under the
        // overrides). false means the memory is NOT pinned: the RT residency
        // guarantee is absent; treat as a startup failure.
        //
        // Calling this also constructs the registry, so the one-time guarded
        // init cost is paid here rather than on a first RT-section allocation.
        //
        // Not covered: per-thread TLS lease bookkeeping (use
        // mlockall(MCL_CURRENT | MCL_FUTURE) if the deployment has swap). Also
        // have each RT thread allocate once before its RT section: a thread's
        // first allocation leases a pool and registers TLS cleanup, which
        // touches the system heap once.
        [[nodiscard]] bool prefault_and_lock();
    }
}

#endif
