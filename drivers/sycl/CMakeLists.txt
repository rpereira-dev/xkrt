cmake_minimum_required(VERSION 3.17)
project(xkrt_driver_sycl CXX)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_LIST_DIR}/cmake)

find_package(XKRT REQUIRED)
find_package(SYCL REQUIRED)

xkrt_add_driver(sycl driver_sycl.cc)
target_include_directories(xkrt_driver_sycl PRIVATE include ${SYCL_INCLUDE_DIRS})
target_compile_options(xkrt_driver_sycl PRIVATE -fsycl)
target_link_libraries(xkrt_driver_sycl PRIVATE ${SYCL_LIBRARIES} -fsycl)

install(DIRECTORY include/ DESTINATION include)
