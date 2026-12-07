# CMake Minimum version
cmake_minimum_required(VERSION 3.17)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_LIST_DIR}/cmake)

SET(XKRT xkrt)

# Project name
project(${XKRT})

###############
# C++ version #
###############
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)  # Optional: disables compiler-specific extensions

#########
# RPATH #
#########

set(CMAKE_SKIP_BUILD_RPATH FALSE)
set(CMAKE_BUILD_WITH_INSTALL_RPATH FALSE)
set(CMAKE_INSTALL_RPATH_USE_LINK_PATH TRUE)
set(CMAKE_INSTALL_RPATH "${CMAKE_INSTALL_PREFIX}/lib")

###########
# OPTIONS #
###########

include(BooleanUtils)

# Miscelleanous options
xkoption(ENABLE_HEAVY_DEBUG "Heavy assertion tests in the khp-tree structure, setting this variable to 'ON' will considerably slowdown task insertion, but can help debugging the khp-trees" OFF)
xkoption(STRICT       "Enable strict compilation mode" OFF)
xkoption(BUILD_C_API  "Build the C API" ON)
xkoption(USE_AUTOTUNING "Measure launches to tune them: a program's variant (JIT or ahead-of-time) and launch size, and command durations for the cgir `critical-path` pass. Adds the tuning state to every command (command_t::tuning). If OFF, launches are never timed: the JIT'd code and recorded launch size are used, and commands have no duration." ON)

# Memory assistant options
xkoption(USE_MEMORY_REGISTER_OVERFLOW_PROTECTION "Enable the protection of memory copies over regions that are not continuously registered, by splitting into multiple copies, to avoid cuda crashes" ON)
xkoption(USE_MEMORY_REGISTER_PAGE "Align memory registration request to lower and upper pages." ON)
xkoption(USE_MEMORY_REGISTER_ASSISTED "Allow programmer register/unregister respectively already-registered and non-registered memory." ON)


# Tooling options
xkoption(USE_TOOLS    "Build the XKRT tooling interface (XKRT-T) so external tools can observe runtime events." OFF)
xkoption(USE_SHUT_UP  "Disable all logging activities" OFF)
xkoption(USE_STATS    "Whether to compile the built-in stat system." OFF)
xkoption(USE_JULIA    "Link with Julia to attach threads (needed for running host tasks from Julia)" OFF)
xkoption(USE_CAIRO    "Use Cairo to generate images (memory-tree debugging purposes mostly)." OFF)

# Where XKRT looks for driver plugins, relative to its library directory (see drivers/)
set(XKRT_DRIVERS_DIR "xkrt/drivers")

if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(DEBUG_BUILD ON)
else()
    set(DEBUG_BUILD OFF)
endif()
convert_bool(DEBUG_BUILD)

if (USE_MEMORY_REGISTER_ASSISTED AND (NOT USE_MEMORY_REGISTER_OVERFLOW_PROTECTION OR NOT USE_MEMORY_REGISTER_PAGE))
    message(FATAL_ERROR "`USE_MEMORY_REGISTER_ASSISTED` requires both `-DUSE_MEMORY_REGISTER_OVERFLOW_PROTECTION=ON` and `-DUSE_MEMORY_REGISTER_ASSISTED=ON`")
endif()

########
# XKRT #
########

SET(SOURCE_FILES
    ${CMAKE_SOURCE_DIR}/src/access.cc
    ${CMAKE_SOURCE_DIR}/src/command/command-graph.cc
    ${CMAKE_SOURCE_DIR}/src/conf/conf.cc
    ${CMAKE_SOURCE_DIR}/src/debug/cairo.cc
    ${CMAKE_SOURCE_DIR}/src/distribution/distribution.cc
    ${CMAKE_SOURCE_DIR}/src/driver.cc
    ${CMAKE_SOURCE_DIR}/src/driver/device.cc
    ${CMAKE_SOURCE_DIR}/src/driver/driver.cc
    ${CMAKE_SOURCE_DIR}/src/driver/driver_host.cc
    ${CMAKE_SOURCE_DIR}/src/driver/queue.cc
    ${CMAKE_SOURCE_DIR}/src/driver/tuning.cc
    ${CMAKE_SOURCE_DIR}/src/file/readwrite.cc
    ${CMAKE_SOURCE_DIR}/src/logger/logger.cc
    ${CMAKE_SOURCE_DIR}/src/logger/metric.cc
    ${CMAKE_SOURCE_DIR}/src/memory.cc
    ${CMAKE_SOURCE_DIR}/src/memory/access.cc
    ${CMAKE_SOURCE_DIR}/src/memory/access/handle/dependency-map.cc
    ${CMAKE_SOURCE_DIR}/src/memory/access/interval/dependency-tree.cc
    ${CMAKE_SOURCE_DIR}/src/memory/allocator/buddy.cc
    ${CMAKE_SOURCE_DIR}/src/memory/allocator/freelist.cc
    ${CMAKE_SOURCE_DIR}/src/memory/coherent.cc
    ${CMAKE_SOURCE_DIR}/src/memory/copy.cc
    ${CMAKE_SOURCE_DIR}/src/memory/distribute.cc
    ${CMAKE_SOURCE_DIR}/src/memory/invalidate.cc
    ${CMAKE_SOURCE_DIR}/src/memory/register.cc
    ${CMAKE_SOURCE_DIR}/src/power.cc
    ${CMAKE_SOURCE_DIR}/src/runtime.cc
    ${CMAKE_SOURCE_DIR}/src/sched.cc
    ${CMAKE_SOURCE_DIR}/src/stats/stats.cc
    ${CMAKE_SOURCE_DIR}/src/task.cc
    ${CMAKE_SOURCE_DIR}/src/task/format.cc
    ${CMAKE_SOURCE_DIR}/src/task/task-dependency-graph.cc
    ${CMAKE_SOURCE_DIR}/src/task/task.cc
    ${CMAKE_SOURCE_DIR}/src/thread/deque.cc
    ${CMAKE_SOURCE_DIR}/src/thread/thread.cc
)

# XKRT tooling interface (XKRT-T)
if (USE_TOOLS)
    list(APPEND SOURCE_FILES ${CMAKE_SOURCE_DIR}/src/tool/tool.cc)
endif()

if (BUILD_C_API)
    list(APPEND SOURCE_FILES ${CMAKE_SOURCE_DIR}/api/c/src/xkrt.cc)
    include_directories(${CMAKE_SOURCE_DIR}/api/c/src)
    include_directories(${CMAKE_SOURCE_DIR}/api/c/include)
    install(DIRECTORY ${CMAKE_SOURCE_DIR}/api/c/include/ DESTINATION include FILES_MATCHING PATTERN "*.h")
endif()

# XKRT Lib
add_library(${XKRT} SHARED ${SOURCE_FILES})
set_target_properties(${XKRT} PROPERTIES BUILD_RPATH "${CMAKE_SOURCE_DIR}/lib")
set_target_properties(${XKRT} PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")

# Include directory
include_directories(${CMAKE_SOURCE_DIR}/include/)
include_directories(${CMAKE_BINARY_DIR}/include/)
include_directories(${CMAKE_SOURCE_DIR}/src/)

# targets to install (lib)
set(XKRT_TARGETS ${XKRT})

###############
# DEPENDENCES #
###############

# C++
target_link_libraries(xkrt PUBLIC stdc++)
target_compile_features(${XKRT} PUBLIC cxx_std_20)

# CGIR
find_package(CGIR REQUIRED)
target_link_libraries(${XKRT} PUBLIC CGIR::cgir)

# add_subdirectory(cgir/)
# target_link_libraries(${XKRT} PUBLIC cgir)
# include_directories(${CMAKE_SOURCE_DIR}/cgir/include/)

# PTHREAD
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
target_link_libraries(${XKRT} PRIVATE Threads::Threads)

# HWLOC
find_package(hwloc REQUIRED)
target_link_libraries(${XKRT} PRIVATE hwloc::hwloc)

# libdl, to load driver plugins and tools (XKRT_TOOL_PATH)
target_link_libraries(${XKRT} PRIVATE ${CMAKE_DL_LIBS})

# Cairo
if (USE_CAIRO)
    find_package(CAIRO REQUIRED)
    include_directories("${CAIRO_INCLUDE_DIRS}")
    target_link_libraries(${XKRT} PRIVATE ${CAIRO_LIBRARIES})
endif()

if (STRICT)
    target_compile_options(${XKRT} PRIVATE
        -Wall          # Common warnings
        -Wextra        # Extra warnings
        -Werror        # Treat warnings as errors
        -Wshadow       # Warn if a variable hides another
        -Wconversion   # Implicit type conversions
        -Wsign-conversion
        -Wformat=2     # Strict format checking
        -Wfloat-equal  # Detect floating point equality checks
        -Wundef        # Warn on undefined macros
        #-Wcast-align   # Warn about pointer alignment
        -Wpointer-arith
        -Wstrict-overflow=5
        -fno-common
        -ftrapv
        -Werror=conversion
        -fstack-protector-strong
        -fstrict-aliasing
        -Wstack-protector
        -Wundef
        #-Wpedantic     # Enforce strict ISO compliance
        #-Wfatal-errors
        -Wmissing-declarations
        -Wmissing-prototypes
        -Wold-style-definition
        -Wno-gnu-anonymous-struct
        -Wno-shadow
        -Wno-nested-anon-types
        -Wno-sign-conversion
        -Wno-int-to-void-pointer-cast
        -Wno-unused-function
        -Wno-unused-parameter
    )
endif()

# JULIA
if (USE_JULIA)
    find_package(Julia REQUIRED)
    include_directories(${Julia_INCLUDE_DIRS})
    target_link_libraries(${XKRT} PRIVATE ${Julia_LIBRARIES})
endif()

if (USE_PROTHEUS)
    find_package(proteus CONFIG REQUIRED)
    add_proteus(${XKRT})
endif()

################
# INSTALLATION #
################

# Header file generated
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/include/xkrt")
configure_file(
    ${CMAKE_SOURCE_DIR}/include/xkrt/support.h.in
    ${CMAKE_BINARY_DIR}/include/xkrt/support.h
)
install(
    FILES "${CMAKE_BINARY_DIR}/include/xkrt/support.h"
    DESTINATION include/xkrt
)

# Installation - lib and include files
install(TARGETS ${XKRT_TARGETS} LIBRARY DESTINATION lib ARCHIVE DESTINATION lib)
install(DIRECTORY ${CMAKE_SOURCE_DIR}/include/ DESTINATION include FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp")

# Installation - cmake files
target_include_directories(${XKRT} PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
message(STATUS "Targets are ${XKRT_TARGETS}")
install(TARGETS ${XKRT_TARGETS}
        EXPORT XKRTTargets
        ARCHIVE DESTINATION lib
        LIBRARY DESTINATION lib
        RUNTIME DESTINATION bin
        INCLUDES DESTINATION include)
install(DIRECTORY include/ DESTINATION include)
install(EXPORT XKRTTargets
        FILE XKRTTargets.cmake
        NAMESPACE XKRT::
        DESTINATION lib/cmake/XKRT)

include(CMakePackageConfigHelpers)
configure_package_config_file(
    cmake/XKRTConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/XKRTConfig.cmake"
    INSTALL_DESTINATION lib/cmake/XKRT
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/XKRTConfig.cmake"
    "${CMAKE_SOURCE_DIR}/cmake/XKRTDriver.cmake"
    "${CMAKE_SOURCE_DIR}/cmake/Findhwloc.cmake"
    DESTINATION lib/cmake/XKRT
)

##################
# UTILITY BINARY #
##################

add_executable(xkrt_info ${CMAKE_SOURCE_DIR}/src/xkrt_info.cc)
target_link_libraries(xkrt_info PRIVATE ${XKRT})
if (STRICT)
    target_compile_options(xkrt_info PRIVATE ${STRICT_OPTIONS})
endif()
install(TARGETS xkrt_info RUNTIME DESTINATION bin)

################
# Sub projects #
################

add_subdirectory(tests/)
enable_testing()
