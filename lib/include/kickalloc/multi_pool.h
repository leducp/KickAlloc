#ifndef KICKALLOC_MULTI_POOL_H
#define KICKALLOC_MULTI_POOL_H

#include <atomic>
#include <cassert>
#include <initializer_list>
#include <tuple>
#include <utility>

#include "kickalloc/fixed_pool.h"
#include "kickalloc/os.h"
#include "kickalloc/types.h"

// The debug single-consumer check needs a thread identity, which freestanding
// toolchains may not provide.
#if !defined(NDEBUG) && __has_include(<thread>)
#define KICKALLOC_CONSUMER_CHECK 1
#include <thread>
#else
#define KICKALLOC_CONSUMER_CHECK 0
#endif

namespace kickalloc
{
    // What happens when the tier that fits a request is full.
    enum class Exhaustion
    {
        Strict,    // fail immediately
        Cascade    // spill into the next-larger tier of THIS pool
    };

    // What happens when no tier can serve a request.
    enum class Fallback
    {
        Off,       // report failure (caller throws bad_alloc)
        On         // defer to the system heap (counted in spill_count())
    };

    // Composes several FixedPool tiers of increasing page size. Routes a request
    // to the smallest tier whose page fits the size AND satisfies the alignment;
    // frees by address range back to the owning tier. Storage-agnostic: the
    // caller provides one aggregated buffer.
    //
    // The whole MultiPool is owned by a single allocating thread (the consumer);
    // this is the MPSC invariant FixedPool's lock-free reasoning needs. A debug
    // build asserts that invariant (compiled out in release).
    template<Exhaustion EXH, Fallback FB, typename ... Tiers>
    class MultiPool
    {
        static_assert(sizeof...(Tiers) > 0, "at least one tier is required");

        using TierTuple = std::tuple<Tiers...>;

        template<size_t I>
        using TierAt = std::tuple_element_t<I, TierTuple>;

        static constexpr size_t TIER_COUNT = sizeof...(Tiers);

        // Tiers must be declared by strictly increasing page size so routing picks
        // the smallest fit first.
        static constexpr bool is_ascending()
        {
            constexpr size_t sizes[] = { Tiers::page_size()... };
            for (size_t i = 0; i + 1 < TIER_COUNT; ++i)
            {
                if (sizes[i] >= sizes[i + 1])
                {
                    return false;
                }
            }
            return true;
        }
        static_assert(is_ascending(), "tiers must be declared in strictly increasing page size order");

    public:
        struct Storage
        {
            std::tuple<typename Tiers::Storage...> parts;
        };

        explicit MultiPool(Storage& location) : MultiPool(&location) {}

        explicit MultiPool(Storage* location)
            : MultiPool(checked(location), std::index_sequence_for<Tiers...>{})
        {
        }

        ~MultiPool() = default;

        MultiPool(MultiPool const&)            = delete;
        MultiPool& operator=(MultiPool const&) = delete;

        static constexpr size_t required_bytes()  { return (Tiers::required_bytes() + ...); }
        static constexpr size_t max_page_size()    { return max_of({ Tiers::page_size()... }); }
        static constexpr size_t max_alignment()    { return max_of({ Tiers::alignment()... }); }
        static constexpr bool   system_fallback()  { return FB == Fallback::On; }

        // Returns nullptr on failure (Strict+Off, or a request larger than any
        // tier). Never throws, never blocks. A system-heap spill is counted in
        // spill_count() -- it is a loss of the pool guarantee, never silent.
        [[nodiscard]] void* allocate(size_t size, size_t align) noexcept
        {
#if KICKALLOC_CONSUMER_CHECK
            check_consumer();
#endif
            void* page = allocate_from<0>(size, align);
            if (page == nullptr and FB == Fallback::On)
            {
                spill_.fetch_add(1, std::memory_order_relaxed);
                page = os::system_aligned_alloc(size, align);
            }
            return page;
        }

        // Frees a pooled page and reports the outcome. Freed/Rejected both mean a
        // tier owns the address; OutOfRange means no tier does (e.g. a system-heap
        // fallback pointer, which the caller frees itself).
        [[nodiscard]] FreeStatus deallocate(void* address) noexcept
        {
            return deallocate_from<0>(address);
        }

        bool owns_address(void const* address) const noexcept
        {
            return owns_from<0>(address);
        }

        // Page size when address is an exact page base of a tier; 0 for
        // foreign and interior pointers alike.
        size_t owning_page_size(void const* address) const noexcept
        {
            return owning_size_from<0>(address);
        }

        static void system_free(void* address) noexcept { os::system_free(address); }

        // Clear the recorded consumer identity. The owner (e.g. a ThreadRegistry)
        // calls this when re-leasing the pool to a new thread. No-op in release.
        void reset_consumer_check() noexcept
        {
#if KICKALLOC_CONSUMER_CHECK
            owned_ = false;
#endif
        }

        // First-touch commit for no-mlock deployments; refuses (false) on any
        // tier with live pages. Prefer lock_memory on Linux.
        [[nodiscard]] bool prefault() noexcept
        {
            bool ok = true;
            std::apply([&ok](auto&... tier) { ((ok = tier.prefault() and ok), ...); }, tiers_);
            return ok;
        }

        // Locks tier storage and all control state (this object contains the
        // tiers). Safe with allocations live; false means the residency
        // guarantee is NOT in place.
        [[nodiscard]] bool lock_memory() noexcept
        {
            bool ok = os::lock_memory(this, sizeof(*this));
            std::apply([&ok](auto&... tier) { ((ok = tier.lock_memory() and ok), ...); }, tiers_);
            return ok;
        }

        void unlock_memory() noexcept
        {
            std::apply([](auto&... tier) { (tier.unlock_memory(), ...); }, tiers_);
            os::unlock_memory(this, sizeof(*this));
        }

        // Allocations the tiers could not serve (exhausted, transiently hidden
        // by an in-flight free, or unfittable size/alignment), counted whether
        // or not the system heap then succeeded. Always compiled: safety signal.
        uint64_t spill_count() const noexcept
        {
            return spill_.load(std::memory_order_relaxed);
        }

        // Detected double/interior frees across all tiers. Always compiled.
        uint64_t rejected_count() const noexcept
        {
            uint64_t total = 0;
            std::apply([&total](auto const&... tier) { ((total += tier.rejected_count()), ...); }, tiers_);
            return total;
        }

#if KICKALLOC_ENABLE_STATS
        size_t consumption() const noexcept
        {
            size_t total = 0;
            std::apply([&total](auto const&... tier) { ((total += tier.consumption()), ...); }, tiers_);
            return total;
        }

        // Sum of per-tier peaks: an upper bound, since tiers need not peak
        // simultaneously.
        size_t peak_consumption() const noexcept
        {
            size_t total = 0;
            std::apply([&total](auto const&... tier) { ((total += tier.peak_consumption()), ...); }, tiers_);
            return total;
        }
#endif

    private:
        static Storage* checked(Storage* location) noexcept
        {
            assert(location != nullptr);
            return location;
        }

        template<size_t... I>
        MultiPool(Storage* location, std::index_sequence<I...>)
            : tiers_(&std::get<I>(location->parts)...)
        {
        }

        static constexpr size_t max_of(std::initializer_list<size_t> values)
        {
            size_t m = 0;
            for (size_t v : values)
            {
                if (v > m)
                {
                    m = v;
                }
            }
            return m;
        }

        template<size_t I>
        void* allocate_from(size_t size, size_t align) noexcept
        {
            if constexpr (I < TIER_COUNT)
            {
                bool fits = (size <= TierAt<I>::page_size()) and (align <= TierAt<I>::alignment());
                if (fits)
                {
                    void* page = std::get<I>(tiers_).try_allocate();
                    if (page != nullptr)
                    {
                        return page;
                    }
                    if constexpr (EXH == Exhaustion::Cascade)
                    {
                        return allocate_from<I + 1>(size, align);
                    }
                    else
                    {
                        return nullptr;
                    }
                }
                return allocate_from<I + 1>(size, align);
            }
            else
            {
                (void)size;
                (void)align;
                return nullptr;
            }
        }

        template<size_t I>
        FreeStatus deallocate_from(void* address) noexcept
        {
            if constexpr (I < TIER_COUNT)
            {
                FreeStatus status = std::get<I>(tiers_).deallocate(address);
                if (status == FreeStatus::OutOfRange)
                {
                    return deallocate_from<I + 1>(address);
                }
                return status;
            }
            else
            {
                (void)address;
                return FreeStatus::OutOfRange;
            }
        }

        template<size_t I>
        bool owns_from(void const* address) const noexcept
        {
            if constexpr (I < TIER_COUNT)
            {
                if (std::get<I>(tiers_).is_address_in_pool(address))
                {
                    return true;
                }
                return owns_from<I + 1>(address);
            }
            else
            {
                (void)address;
                return false;
            }
        }

        template<size_t I>
        size_t owning_size_from(void const* address) const noexcept
        {
            if constexpr (I < TIER_COUNT)
            {
                size_t page = std::get<I>(tiers_).owning_page_size(address);
                if (page != 0)
                {
                    return page;
                }
                return owning_size_from<I + 1>(address);
            }
            else
            {
                (void)address;
                return 0;
            }
        }

#if KICKALLOC_CONSUMER_CHECK
        void check_consumer()
        {
            std::thread::id self = std::this_thread::get_id();
            if (not owned_)
            {
                owner_ = self;
                owned_ = true;
            }
            // A pool has exactly one allocating thread; a second consumer would
            // race the free list (plain UB under the MPSC design).
            assert(owner_ == self and "MultiPool used by more than one allocating thread");
        }

        std::thread::id owner_{};
        bool owned_{ false };
#endif

        TierTuple tiers_;
        std::atomic<uint64_t> spill_{ 0 };
    };
}

#endif
