# Core unit tests use the system heap; only the override suites link
# kickalloc_global / kickalloc_malloc so the replacements are scoped to those
# binaries.
add_executable(kickalloc_unit
    unit/fixed_pool-t.cc
    unit/multi_pool-t.cc
    unit/pool_allocator-t.cc
    unit/concurrency-t.cc
)
target_link_libraries(kickalloc_unit PRIVATE kickalloc GTest::gmock_main)
set_target_properties(kickalloc_unit PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME kickalloc COMMAND kickalloc_unit WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# The same suite at KICKALLOC_ENABLE_STATS=0 -- the hard-RT ship configuration.
# The macro changes FixedPool's layout (ODR), so this binary compiles the lib
# sources itself instead of linking the stats-on kickalloc archive.
find_package(Threads REQUIRED)
add_executable(kickalloc_unit_nostats
    unit/fixed_pool-t.cc
    unit/multi_pool-t.cc
    unit/pool_allocator-t.cc
    unit/concurrency-t.cc
    ${CMAKE_SOURCE_DIR}/lib/src/os.cc
    ${CMAKE_SOURCE_DIR}/lib/src/pool_allocator.cc
)
target_include_directories(kickalloc_unit_nostats PRIVATE ${CMAKE_SOURCE_DIR}/lib/include)
target_compile_definitions(kickalloc_unit_nostats PRIVATE KICKALLOC_ENABLE_STATS=0)
target_link_libraries(kickalloc_unit_nostats PRIVATE GTest::gmock_main Threads::Threads)
set_target_properties(kickalloc_unit_nostats PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME kickalloc_nostats COMMAND kickalloc_unit_nostats WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

add_executable(kickalloc_global_unit
    unit/global_new-t.cc
)
target_link_libraries(kickalloc_global_unit PRIVATE kickalloc_global GTest::gmock_main)
set_target_properties(kickalloc_global_unit PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME kickalloc_global COMMAND kickalloc_global_unit WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

if(KICKALLOC_OVERRIDE_MALLOC)
    add_executable(kickalloc_malloc_unit
        unit/malloc_override-t.cc
    )
    # The test TU's own malloc/free calls force extraction of the interposer
    # object from the archive.
    target_link_libraries(kickalloc_malloc_unit PRIVATE kickalloc_malloc GTest::gmock_main)
    set_target_properties(kickalloc_malloc_unit PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
    add_test(NAME kickalloc_malloc COMMAND kickalloc_malloc_unit WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
endif()
