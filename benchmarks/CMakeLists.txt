add_executable(kickalloc_microbench microbench.cc)
target_link_libraries(kickalloc_microbench PRIVATE kickalloc benchmark::benchmark)
set_target_properties(kickalloc_microbench PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
