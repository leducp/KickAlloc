# Core library. The allocator templates (FixedPool/MultiPool/PoolAllocator) are
# header-only; os.cc carries the platform seam (mlock + system heap).
find_package(Threads REQUIRED)

add_library(kickalloc STATIC
    src/os.cc
    src/pool_allocator.cc
)
add_library(kickalloc::kickalloc ALIAS kickalloc)

target_include_directories(kickalloc
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

target_link_libraries(kickalloc PUBLIC Threads::Threads)

# Stats flag is part of the ABI (it changes FixedPool's layout), so propagate it
# PUBLICly -- every consumer of the target compiles with the same value.
target_compile_definitions(kickalloc
    PUBLIC KICKALLOC_ENABLE_STATS=$<BOOL:${KICKALLOC_ENABLE_STATS}>)

# Shared machinery of the override targets: one registry, one lease per thread,
# one unknown-pointer handler -- so operator delete and free() agree on who owns
# a pointer when both overrides are linked.
add_library(kickalloc_override STATIC
    src/override_registry.cc
)
add_library(kickalloc::kickalloc_override ALIAS kickalloc_override)
target_link_libraries(kickalloc_override PUBLIC kickalloc)

# Optional, opt-in transparent swap-in: overrides the global operator new/delete
# family. A consumer links this target only when it wants every allocation routed
# through the pools.
#
# NOTE: it is a static archive that defines replaceable global new/delete. Link it
# with --whole-archive (or reference a kickalloc::global symbol) or the linker may
# not extract global_new.cc.o and the override silently does nothing. Verify with
# kickalloc::global::pool_owns on a fresh allocation.
add_library(kickalloc_global STATIC
    src/global_new.cc
)
add_library(kickalloc::kickalloc_global ALIAS kickalloc_global)
target_link_libraries(kickalloc_global PUBLIC kickalloc_override)

# Optional malloc/calloc/realloc/free/posix_memalign/aligned_alloc override
# (glibc only). The core's system-heap seam must bypass the interposed symbols,
# hence the KICKALLOC_USE_LIBC_ALLOC backend switch on os.cc -- which is why the
# option gates the build tree, not just this target.
if(KICKALLOC_OVERRIDE_MALLOC)
    target_compile_definitions(kickalloc PRIVATE KICKALLOC_USE_LIBC_ALLOC=1)

    add_library(kickalloc_malloc STATIC
        src/malloc_override.cc
    )
    add_library(kickalloc::kickalloc_malloc ALIAS kickalloc_malloc)
    # CMAKE_DL_LIBS: malloc_usable_size resolves glibc's real implementation
    # via dlsym (pre-2.34 glibc keeps dlsym in libdl).
    target_link_libraries(kickalloc_malloc PUBLIC kickalloc_override ${CMAKE_DL_LIBS})
endif()
