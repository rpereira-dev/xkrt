cmake_minimum_required(VERSION 3.17)
project(xkrt_driver_cuda CXX)

option(USE_NVML "Use NVIDIA's NVML management library (power counters)" OFF)

find_package(XKRT REQUIRED)
find_package(CUDAToolkit REQUIRED)

xkrt_add_driver(cuda driver_cu.cc)
target_include_directories(xkrt_driver_cuda PRIVATE include)
target_link_libraries(xkrt_driver_cuda PRIVATE CUDA::cudart CUDA::cuda_driver CUDA::cublas CUDA::cusparse CUDA::cusolver)
target_compile_definitions(xkrt_driver_cuda PRIVATE XKRT_DRIVER_CU_USE_NVML=$<BOOL:${USE_NVML}>)
if (USE_NVML)
    target_link_libraries(xkrt_driver_cuda PRIVATE CUDA::nvml)
endif()

install(DIRECTORY include/ DESTINATION include)
