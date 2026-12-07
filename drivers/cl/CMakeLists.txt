cmake_minimum_required(VERSION 3.17)
project(xkrt_driver_cl CXX)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_LIST_DIR}/cmake)

find_package(XKRT REQUIRED)
find_package(CL REQUIRED)

xkrt_add_driver(cl driver_cl.cc)
target_include_directories(xkrt_driver_cl PRIVATE include ${CL_INCLUDE_DIRS})
target_link_libraries(xkrt_driver_cl PRIVATE ${CL_LIBRARIES})

install(DIRECTORY include/ DESTINATION include)
