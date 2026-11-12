cmake_minimum_required(VERSION 3.10)

project(hc_dag_runtime LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED YES)
set(CMAKE_C_EXTENSIONS NO)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

set(FFTTEST_USERSPACE_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/../FFTTest_UserSpace"
    CACHE PATH "Path to the validated FFTTest_UserSpace project")
if(NOT EXISTS "${FFTTEST_USERSPACE_DIR}/include/ffttest.h")
    message(FATAL_ERROR "FFTTest_UserSpace not found: ${FFTTEST_USERSPACE_DIR}")
endif()

add_library(task_model_layer
    src/task_model.cpp
)
target_include_directories(task_model_layer PUBLIC include)

add_library(execution_backend
    src/mock_backend.cpp
    src/rp_state_manager.cpp
    src/fake_fpga_device_driver.cpp
    src/device/linux_fpga_manager_driver.cpp
    src/device/sar_fft_device_driver.cpp
    src/device/ffttest_hardware_executor.cpp
    ${FFTTEST_USERSPACE_DIR}/src/common.c
    ${FFTTEST_USERSPACE_DIR}/src/dma_mmio.c
    ${FFTTEST_USERSPACE_DIR}/src/udmabuf.c
    ${FFTTEST_USERSPACE_DIR}/src/gpio_ctrl.c
    src/fpga_backend.cpp
)
target_include_directories(execution_backend
    PUBLIC include
    PRIVATE ${FFTTEST_USERSPACE_DIR}/include)
target_link_libraries(execution_backend PUBLIC Threads::Threads)

add_library(runtime_layer
    src/runtime_manager.cpp
    src/scheduler.cpp
    src/dispatcher.cpp
)
target_include_directories(runtime_layer PUBLIC include)
target_link_libraries(runtime_layer
    PUBLIC execution_backend task_model_layer Threads::Threads)

add_library(satellite_applications
    src/applications/radarsat1_fft.cpp
)
target_include_directories(satellite_applications PUBLIC include)
target_link_libraries(satellite_applications
    PUBLIC task_model_layer execution_backend)

add_executable(fpga_backend_board_test
    test/fpga_backend_board_test.cpp
)
target_link_libraries(fpga_backend_board_test PRIVATE execution_backend)

add_executable(sar_fft_runtime_board_test
    test/sar_fft_runtime_board_test.cpp
)
target_link_libraries(sar_fft_runtime_board_test
    PRIVATE runtime_layer satellite_applications)
