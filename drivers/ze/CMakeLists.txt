cmake_minimum_required(VERSION 3.17)
project(xkrt_driver_ze CXX)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_LIST_DIR}/cmake)

option(USE_ZES          "Use Intel's ZES management library (power counters, memory of each tile)" OFF)
option(USE_SYCL_INTEROP "Enable the SYCL interoperability (requires a SYCL compiler)" OFF)

find_package(XKRT REQUIRED)
find_package(ZE REQUIRED)

# in a header, so that users of driver-ze.h see the same structures
set(XKRT_DRIVER_ZE_USE_ZES          ${USE_ZES})
set(XKRT_DRIVER_ZE_USE_SYCL_INTEROP ${USE_SYCL_INTEROP})
configure_file(driver-ze-config.h.in include/xkrt/driver/driver-ze-config.h)

xkrt_add_driver(ze driver_ze.cc)
target_include_directories(xkrt_driver_ze PRIVATE include ${CMAKE_CURRENT_BINARY_DIR}/include)
target_link_libraries(xkrt_driver_ze PRIVATE ZE::ZE)
if (USE_SYCL_INTEROP)
    target_compile_options(xkrt_driver_ze PRIVATE -fsycl)
    target_link_options(xkrt_driver_ze PRIVATE -fsycl)
endif()

install(DIRECTORY include/ ${CMAKE_CURRENT_BINARY_DIR}/include/ DESTINATION include)
