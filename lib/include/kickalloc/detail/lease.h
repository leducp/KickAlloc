#ifndef KICKALLOC_DETAIL_LEASE_H
#define KICKALLOC_DETAIL_LEASE_H

#include "kickalloc/types.h"

namespace kickalloc
{
    namespace detail
    {
        // Per-thread lease state. TRIVIALLY destructible on purpose: the
        // lifetime of a trivially-destructible thread_local persists until the
        // thread's storage is released, so reads from late-running TLS
        // destructors are DEFINED behavior -- no reliance on reading an object
        // whose destructor already ran. Constant-initialized (all NSDMIs are
        // constants), so there is no dynamic TLS init either: a re-entrant
        // allocation during glibc's destructor-registration calloc finds a
        // usable object.
        template<typename Registry>
        struct ThreadLeaseState
        {
            Registry* registry{ nullptr };
            index_t   idx{ INVALID_INDEX };
            bool      leased{ false };
            bool      retired{ false };
        };

        // Companion guard, the only non-trivially-destructible piece: its
        // destructor latches the state and retires the lease at thread exit.
        // The guard object itself is never read after its destructor runs --
        // only the trivially-destructible state is.
        template<typename Registry>
        struct ThreadLeaseGuard
        {
            ThreadLeaseState<Registry>* state{ nullptr };

            ~ThreadLeaseGuard()
            {
                if (state == nullptr)
                {
                    return;
                }
                state->retired = true;
                if (state->leased and state->idx != INVALID_INDEX)
                {
                    state->registry->retire(state->idx);
                }
                state->leased = false;
                state->idx    = INVALID_INDEX;
            }
        };

        // Lease on first use; on exhaustion return INVALID_INDEX WITHOUT
        // latching, so the next allocation retries and a transient exhaustion
        // does not banish the thread permanently. The guard is armed on the
        // first successful lease (its odr-use here registers the thread-exit
        // destructor).
        template<typename Registry>
        index_t current_index(Registry& reg,
                              ThreadLeaseState<Registry>& state,
                              ThreadLeaseGuard<Registry>& guard) noexcept
        {
            if (state.retired)
            {
                // Allocations after the lease's TLS destructor live on the
                // system heap; count them so the degradation is observable.
                reg.note_retired_thread_alloc();
                return INVALID_INDEX;
            }
            if (not state.leased)
            {
                index_t idx = reg.lease();
                if (idx == INVALID_INDEX)
                {
                    return INVALID_INDEX;
                }
                state.registry = &reg;
                state.idx      = idx;
                state.leased   = true;
                guard.state    = &state;
            }
            return state.idx;
        }
    }
}

#endif
