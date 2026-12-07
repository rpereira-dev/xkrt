# xkrt_add_driver(<name> <source>...)
#
#   Build the plugin of the XKRT driver `<name>` (see XKRT_DRIVER_PLUGIN in
#   <xkrt/driver/driver.h>) as the target `xkrt_driver_<name>`, installed in
#   `<prefix>/${XKRT_DRIVERS_INSTALL_DIR}`. The prefix defaults to XKRT's, where
#   XKRT finds its drivers; with another prefix, add that directory to the
#   `XKRT_DRIVERS_PATH` environment variable.

set(_XKRT_CMAKE_DIR "${CMAKE_CURRENT_LIST_DIR}")

function(xkrt_add_driver name)
    set(target xkrt_driver_${name})
    add_library(${target} MODULE ${ARGN})

    # XKRT headers include hwloc
    if (NOT TARGET hwloc::hwloc)
        set(CMAKE_MODULE_PATH "${_XKRT_CMAKE_DIR}" ${CMAKE_MODULE_PATH})
        find_package(hwloc REQUIRED)
    endif()

    target_link_libraries(${target} PRIVATE XKRT::xkrt hwloc::hwloc)
    set_target_properties(${target} PROPERTIES INSTALL_RPATH_USE_LINK_PATH TRUE)

    if (CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
        set(CMAKE_INSTALL_PREFIX "${XKRT_PREFIX}" CACHE PATH "Install path prefix" FORCE)
    endif()
    install(TARGETS ${target} LIBRARY DESTINATION "${XKRT_DRIVERS_INSTALL_DIR}")
endfunction()
