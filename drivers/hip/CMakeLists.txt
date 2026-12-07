cmake_minimum_required(VERSION 3.17)
project(xkrt_driver_hip CXX)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_LIST_DIR}/cmake)

find_package(XKRT REQUIRED)
find_package(hip REQUIRED)
find_package(hipblas REQUIRED)
find_package(RSMI REQUIRED)

xkrt_add_driver(hip driver_hip.cc)
target_include_directories(xkrt_driver_hip PRIVATE include ${RSMI_INCLUDE_DIRS})
target_link_libraries(xkrt_driver_hip PRIVATE hip::host roc::hipblas ${RSMI_LIBRARIES})

install(DIRECTORY include/ DESTINATION include)
