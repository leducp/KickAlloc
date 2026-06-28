# Install rules, pkg-config, and CMake find_package support.
# Included from the top-level CMakeLists.txt.

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# --- Headers ---
install(DIRECTORY lib/include/kickalloc
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

# --- Library targets + export ---
set_target_properties(kickalloc PROPERTIES EXPORT_NAME kickalloc)
set_target_properties(kickalloc_override PROPERTIES EXPORT_NAME kickalloc_override)
set_target_properties(kickalloc_global PROPERTIES EXPORT_NAME kickalloc_global)
set(KICKALLOC_INSTALL_TARGETS kickalloc kickalloc_override kickalloc_global)
if(KICKALLOC_OVERRIDE_MALLOC)
    set_target_properties(kickalloc_malloc PROPERTIES EXPORT_NAME kickalloc_malloc)
    list(APPEND KICKALLOC_INSTALL_TARGETS kickalloc_malloc)
endif()
install(TARGETS ${KICKALLOC_INSTALL_TARGETS} EXPORT kickallocTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
)

# --- pkg-config ---
if(KICKALLOC_ENABLE_STATS)
    set(KICKALLOC_PC_STATS 1)
else()
    set(KICKALLOC_PC_STATS 0)
endif()
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/kickalloc.pc.in
    ${CMAKE_CURRENT_BINARY_DIR}/kickalloc.pc
    @ONLY
)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/kickalloc.pc
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)

# --- CMake find_package support ---
configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/kickalloc-config.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/kickallocConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/kickalloc
)

write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/kickallocConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

install(EXPORT kickallocTargets
    FILE kickallocTargets.cmake
    NAMESPACE kickalloc::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/kickalloc
)

install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/kickallocConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/kickallocConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/kickalloc
)
