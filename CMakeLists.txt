cmake_minimum_required(VERSION 3.13)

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
add_library(runtime_diagnostics STATIC src/runtime/runtime_diagnostics.cpp)
target_include_directories(runtime_diagnostics PUBLIC include)
target_include_directories(runtime_diagnostics SYSTEM PRIVATE vendor/dagtest/deps/include)
target_link_libraries(runtime_diagnostics PUBLIC Threads::Threads)
add_executable(fpga_manager_loader src/device/fpga_manager_loader.c)
install(TARGETS fpga_manager_loader RUNTIME DESTINATION bin)
option(HC_BUILD_EO_DEVICE "Build localized AArch64 EO/Icraft hardware adapter" OFF)
option(HC_INSTALL_LOCAL_DATA "Include separately restored SAR/EO datasets in an install package" OFF)
if(HC_BUILD_EO_DEVICE)
    if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$" OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
        message(FATAL_ERROR "Localized EO SDK is AArch64 only; never link it into a host build")
    endif()
    set(EO_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/vendor/dagtest)
    set(EO_ARCHIVE_NAMES
        ittnotify libjpeg-turbo libopenjp2 libpng libtiff libwebp
        opencv_core opencv_imgcodecs opencv_imgproc tegra_hal zlib)
    set(EO_OPENCV_ARCHIVES)
    foreach(EO_ARCHIVE IN LISTS EO_ARCHIVE_NAMES)
        list(APPEND EO_OPENCV_ARCHIVES ${EO_ROOT}/deps/a/lib${EO_ARCHIVE}.a)
    endforeach()
    set(EO_RUNTIME_LIBRARY_NAMES
        libbz2.so.1.0 libdw.so.1 libebl_aarch64.so libelf.so.1 libgomp.so.1
        libicraft_buyibackend.so libicraft_hostbackend.so libicraft_ir.so
        libicraft_utils.so libicraft_xir.so libicraft_xrt.so liblzma.so.5 libz.so.1)
    set(EO_RUNTIME_LIBRARIES)
    foreach(EO_LIBRARY IN LISTS EO_RUNTIME_LIBRARY_NAMES)
        list(APPEND EO_RUNTIME_LIBRARIES ${EO_ROOT}/lib/${EO_LIBRARY})
    endforeach()
    foreach(EO_DEPENDENCY IN LISTS EO_OPENCV_ARCHIVES EO_RUNTIME_LIBRARIES)
        if(NOT EXISTS "${EO_DEPENDENCY}")
            message(FATAL_ERROR "Missing local AArch64 EO SDK asset: ${EO_DEPENDENCY}. Restore the eo-sdk package with tools/local_assets.py; see docs/repository_assets.md. Use HC_BUILD_EO_DEVICE=OFF only for builds that do not require this hardware adapter.")
        endif()
    endforeach()
    file(GLOB EO_HW_SOURCES ${EO_ROOT}/hw/*.c)
    list(REMOVE_ITEM EO_HW_SOURCES ${EO_ROOT}/hw/linux_w3.c
        ${EO_ROOT}/hw/protocol.c ${EO_ROOT}/hw/trace.c)
    add_library(eo_native_nodes STATIC ${EO_HW_SOURCES}
        ${EO_ROOT}/imagemake/protocol.c ${EO_ROOT}/dag/linux.c
        ${EO_ROOT}/dag/image_hw.c ${EO_ROOT}/dag/runtime.cpp
        ${EO_ROOT}/dag/nms.c ${EO_ROOT}/dag/nms_hw.c
        ${EO_ROOT}/dag/io.c ${EO_ROOT}/dag/trace.c ${EO_ROOT}/dag/resident_only.c)
    add_dependencies(eo_native_nodes fpga_manager_loader)
    target_sources(eo_native_nodes PRIVATE ${EO_ROOT}/dag/shared_device.c
        ${EO_ROOT}/dag/shared_dfx_transport.c ${EO_ROOT}/dag/shared_rp_protocol.c)
    set_target_properties(eo_native_nodes PROPERTIES C_EXTENSIONS YES CXX_EXTENSIONS YES)
    target_compile_definitions(eo_native_nodes PRIVATE
        RPTEST_FLEX_DMA_POOL=1 _FILE_OFFSET_BITS=64 HC_EO_NODE_LIBRARY=1
        now_ms=eo_native_now_ms read_num=eo_native_read_num
        read_text=eo_native_read_text write_text=eo_native_write_text
        jget=eo_native_jget jnum=eo_native_jnum sha256_fd=eo_native_sha256_fd)
    target_compile_options(eo_native_nodes PRIVATE -ffunction-sections -fdata-sections)
    target_include_directories(eo_native_nodes PRIVATE ${EO_ROOT}/hw ${EO_ROOT}/dag
        ${EO_ROOT}/imagemake ${EO_ROOT}/generated)
    target_include_directories(eo_native_nodes SYSTEM PRIVATE ${EO_ROOT}/deps/include)
    target_link_libraries(eo_native_nodes PUBLIC
        runtime_diagnostics
        ${EO_ROOT}/lib/libicraft_xir.so ${EO_ROOT}/lib/libicraft_xrt.so
        ${EO_ROOT}/lib/libicraft_buyibackend.so ${EO_ROOT}/lib/libicraft_utils.so
        ${EO_ROOT}/lib/libicraft_ir.so ${EO_ROOT}/lib/libicraft_hostbackend.so
        -Wl,--start-group ${EO_OPENCV_ARCHIVES} -Wl,--end-group dl Threads::Threads rt)
    target_link_options(eo_native_nodes INTERFACE -Wl,--gc-sections
        -Wl,--wrap=cache_sync,--wrap=dma_submit,--wrap=dma_wait
        "-Wl,-rpath-link,${EO_ROOT}/lib")
    add_executable(eo_cpu_adapter_check EXCLUDE_FROM_ALL validation/host/eo_cpu_adapter_check.cpp)
    target_include_directories(eo_cpu_adapter_check PRIVATE ${EO_ROOT}/dag)
    target_link_libraries(eo_cpu_adapter_check PRIVATE eo_native_nodes satellite_applications)
endif()

add_library(file_integrity STATIC vendor/ffttest/src/sha256.c)
target_include_directories(file_integrity PRIVATE vendor/ffttest/include)

add_library(task_model_layer
    src/model/task_model.cpp src/model/scheduling_contract.cpp src/model/frozen_deployment.cpp
)
target_include_directories(task_model_layer PUBLIC include)
target_include_directories(task_model_layer SYSTEM PRIVATE vendor/dagtest/deps/include)
target_link_libraries(task_model_layer PUBLIC file_integrity)

add_library(execution_backend
    src/backend/cpu_topology.cpp
    src/backend/npu_backend.cpp
    src/backend/npu_timing_backend.cpp
    src/backend/mock_backend.cpp
    src/backend/rp_state_manager.cpp
    src/backend/execution_payload.cpp
    src/backend/execution_registry.cpp
    src/backend/cpu_worker.cpp
    src/backend/cpu_backend.cpp
    src/device/fake_fpga_device_driver.cpp
    src/device/fpga_session_guard.c
    src/device/linux_fpga_manager_driver.cpp
    src/device/sar_fft_device_driver.cpp
    src/device/ffttest_hardware_executor.cpp
    vendor/ffttest/src/common.c
    vendor/ffttest/src/dma_mmio.c
    vendor/ffttest/src/udmabuf.c
    vendor/ffttest/src/gpio_ctrl.c
    vendor/ffttest/src/csa_2d_hw.c
    vendor/ffttest/src/fft_modes.c
    vendor/ffttest/src/fft_m2.c
    vendor/ffttest/src/m2.c
    vendor/ffttest/src/m2_gpio.c
    vendor/ffttest/src/axis_switch.c
    vendor/ffttest/src/batch_json.c
    src/backend/fpga_backend.cpp
)
target_link_libraries(execution_backend PUBLIC runtime_diagnostics)
target_include_directories(execution_backend
    PUBLIC include
    PRIVATE vendor/ffttest/include)
target_link_libraries(execution_backend PUBLIC file_integrity Threads::Threads)
if(HC_BUILD_EO_DEVICE)
    target_link_libraries(eo_native_nodes PUBLIC execution_backend)
endif()

add_library(scheduling_layer src/scheduling/scheduler.cpp
    src/scheduling/formal_scheduler.cpp
    src/scheduling/feedback_envelope.cpp
    src/scheduling/soft_policy.cpp
    src/scheduling/scheduling_trace.cpp)
target_include_directories(scheduling_layer PUBLIC include)
target_include_directories(scheduling_layer SYSTEM PRIVATE vendor/dagtest/deps/include)
target_link_libraries(scheduling_layer PUBLIC task_model_layer Threads::Threads)

add_library(runtime_layer
    src/runtime/runtime_manager.cpp
    src/runtime/formal_runtime.cpp
    src/runtime/logical_budget.cpp
    src/runtime/experiment.cpp
    src/runtime/dispatcher.cpp
    src/runtime/runtime_trace.cpp
    src/runtime/trace_archive.cpp
)
target_include_directories(runtime_layer PUBLIC include)
target_include_directories(runtime_layer SYSTEM PRIVATE vendor/dagtest/deps/include)
target_link_libraries(runtime_layer
    PUBLIC execution_backend scheduling_layer task_model_layer Threads::Threads)

add_executable(chapter4_runtime_inspect src/runtime/chapter4_inspect.cpp)
target_include_directories(chapter4_runtime_inspect SYSTEM PRIVATE vendor/dagtest/deps/include)
target_link_libraries(chapter4_runtime_inspect PRIVATE scheduling_layer)
install(TARGETS chapter4_runtime_inspect RUNTIME DESTINATION bin)
install(DIRECTORY config/scheduling config/runtime config/experiments DESTINATION config)
install(DIRECTORY references/chapter4/ DESTINATION references/chapter4)

add_library(csa_cpu_operators
    vendor/csa/src/csa_typed_dag.c
    vendor/csa/src/csa_cpu_fft.c
    vendor/csa/src/csa_kiss_fft.c
    vendor/csa/src/csa_cpu_m2.c
    vendor/csa/src/csa_cpu_gain.c
    vendor/csa/src/csa_gain16.c
    vendor/csa/src/csa_layout_core.c)
target_include_directories(csa_cpu_operators PUBLIC vendor/csa/include PRIVATE vendor/ffttest/include)
target_link_libraries(csa_cpu_operators PUBLIC m)

add_library(csa_fpga_adapter
    vendor/csa/src/csa_fpga_backend.c
    vendor/csa/src/csa_fpga_formal_bridge.c
    src/device/csa_fpga_device_driver.cpp)
target_include_directories(csa_fpga_adapter PUBLIC include
    PRIVATE vendor/csa/include vendor/ffttest/include)
target_link_libraries(csa_fpga_adapter PUBLIC execution_backend csa_cpu_operators)

add_library(soft_eo_cpu_operators STATIC vendor/dagtest/soft_cpu/src/numeric.c
    vendor/dagtest/soft_cpu/src/quantize.c vendor/dagtest/soft_cpu/src/error.c)
target_include_directories(soft_eo_cpu_operators PRIVATE vendor/dagtest/soft_cpu/include)
target_compile_definitions(soft_eo_cpu_operators PRIVATE errorf=soft_numeric_errorf
    b1_decode=soft_b1_decode b1_nms_oracle=soft_b1_nms_oracle
    imagemake_quantize=soft_imagemake_quantize b1_le32=soft_b1_le32 b1_put32=soft_b1_put32
    b1_nms_encode=soft_b1_nms_encode b1_nms_validate=soft_b1_nms_validate
    b1_cdma_range=soft_b1_cdma_range b1_cdma_status=soft_b1_cdma_status)
target_link_libraries(soft_eo_cpu_operators PUBLIC m)

add_library(satellite_applications
    src/applications/radarsat1_fft.cpp
    src/applications/csa.cpp
    src/applications/eo.cpp
    src/applications/formal_pilot.cpp
    src/device/eo_device_driver.cpp
)
target_include_directories(satellite_applications PUBLIC include PRIVATE vendor/dagtest/soft_cpu/include vendor/csa/include)
target_include_directories(satellite_applications SYSTEM PRIVATE vendor/dagtest/deps/include)
target_link_libraries(satellite_applications
    PUBLIC task_model_layer execution_backend csa_cpu_operators csa_fpga_adapter soft_eo_cpu_operators)
if(HC_BUILD_EO_DEVICE)
    target_compile_definitions(satellite_applications PRIVATE HC_HAS_EO_SDK=1)
    target_include_directories(satellite_applications PRIVATE ${EO_ROOT}/dag)
    target_link_libraries(satellite_applications PUBLIC eo_native_nodes)
endif()

add_executable(fpga_backend_board_test
    test/fpga_backend_board_test.cpp
)
target_link_libraries(fpga_backend_board_test PRIVATE execution_backend)

add_executable(sar_fft_runtime_board_test
    test/sar_fft_runtime_board_test.cpp
)
target_link_libraries(sar_fft_runtime_board_test
    PRIVATE runtime_layer satellite_applications)

add_executable(csa_fpga_node_board_test test/csa_fpga_node_board_test.cpp)
target_link_libraries(csa_fpga_node_board_test PRIVATE satellite_applications)
add_executable(fft_npu_overlap_board_test test/fft_npu_overlap_board_test.cpp)
target_compile_definitions(fft_npu_overlap_board_test PRIVATE HC_PROBE_EO_NATIVE=$<BOOL:${HC_BUILD_EO_DEVICE}>)
target_include_directories(fft_npu_overlap_board_test SYSTEM PRIVATE vendor/dagtest/deps/include)
target_link_libraries(fft_npu_overlap_board_test PRIVATE satellite_applications)
install(TARGETS fft_npu_overlap_board_test RUNTIME DESTINATION bin)
add_executable(dual_rp_handoff_board_test test/dual_rp_handoff_board_test.cpp vendor/dagtest/dag/nms.c)
target_compile_definitions(dual_rp_handoff_board_test PRIVATE HC_PROBE_EO_NATIVE=$<BOOL:${HC_BUILD_EO_DEVICE}>)
target_include_directories(dual_rp_handoff_board_test PRIVATE vendor/dagtest/dag)
target_include_directories(dual_rp_handoff_board_test SYSTEM PRIVATE vendor/dagtest/deps/include)
target_link_libraries(dual_rp_handoff_board_test PRIVATE satellite_applications)
install(TARGETS dual_rp_handoff_board_test RUNTIME DESTINATION bin)
install(FILES config/hardware/dual_rp_handoff.json config/hardware/w3_resource_constraints.json
    config/hardware/formal_joint_try9.json DESTINATION config/hardware)
install(DIRECTORY references/hardware/try9_resources DESTINATION references/hardware)
install(PROGRAMS tools/check_dual_rp_handoff_results.py tools/inspect_w3_resources.py DESTINATION tools)
install(FILES docs/dual_rp_handoff_board_commands.md docs/try9_resource_parallelism_review.md DESTINATION docs)
install(PROGRAMS tools/memory_diagnostics.py DESTINATION tools)
install(DIRECTORY data/radarsat1 DESTINATION data)
add_executable(sar_eo_runtime_board_test test/sar_eo_runtime_board_test.cpp)
target_link_libraries(sar_eo_runtime_board_test PRIVATE runtime_layer satellite_applications)
add_executable(formal_joint_board_test test/formal_joint_board_test.cpp)
add_executable(local_dpr_board_test test/local_dpr_board_test.cpp)
add_dependencies(local_dpr_board_test fpga_manager_loader)
target_include_directories(local_dpr_board_test SYSTEM PRIVATE vendor/dagtest/deps/include)
target_link_libraries(local_dpr_board_test PRIVATE runtime_layer satellite_applications)
set_target_properties(local_dpr_board_test PROPERTIES BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "$ORIGIN/../lib")
target_link_options(local_dpr_board_test PRIVATE -Wl,--disable-new-dtags)
install(TARGETS local_dpr_board_test RUNTIME DESTINATION bin)
target_include_directories(formal_joint_board_test SYSTEM PRIVATE vendor/dagtest/deps/include)
target_link_libraries(formal_joint_board_test PRIVATE runtime_layer satellite_applications)
install(TARGETS formal_joint_board_test RUNTIME DESTINATION bin)
add_executable(runtime_calibration_board_test test/runtime_calibration_board_test.cpp)
add_dependencies(runtime_calibration_board_test fpga_manager_loader)
target_include_directories(runtime_calibration_board_test SYSTEM PRIVATE vendor/dagtest/deps/include)
target_link_libraries(runtime_calibration_board_test PRIVATE runtime_layer satellite_applications)
install(TARGETS runtime_calibration_board_test RUNTIME DESTINATION bin)
install(DIRECTORY references/hardware/dual_model_aba DESTINATION references/hardware)
install(PROGRAMS tools/export_runtime_trace.py tools/local_assets.py tools/prepare_runtime_firmware.py
    tools/prepare_formal_joint_package.py tools/check_formal_joint_results.py
    DESTINATION tools)
install(FILES docs/stage10_single_job_runtime.md DESTINATION docs)
install(FILES docs/experimental_npu_dpr.md DESTINATION docs)
install(FILES docs/stage11_v2_dual_model.md DESTINATION docs)
install(FILES docs/formal_joint_single_job.md DESTINATION docs)
install(FILES docs/r20_finite_rp_handoff.md DESTINATION docs)
install(FILES docs/device_workers_calibration.md DESTINATION docs)
install(FILES docs/runtime_calibration_board_commands.md DESTINATION docs)
install(FILES docs/chapter453_actual_feedback.md DESTINATION docs)
install(FILES docs/four_rm_single_job_r4.md docs/w3_resource_audit.md
    docs/soft_overrun_build_milestone.md docs/four_rm_probe_validation.md DESTINATION docs)
install(FILES docs/calibration_r2_validation.md DESTINATION docs)
install(DIRECTORY config/calibration DESTINATION config)
install(FILES config/applications/eo_reference.json DESTINATION config/applications)
install(PROGRAMS tools/calibration_report.py DESTINATION tools)
install(FILES README.md DESTINATION .)
if(HC_BUILD_EO_DEVICE)
    set_target_properties(fft_npu_overlap_board_test PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "$ORIGIN/../lib")
    target_link_options(fft_npu_overlap_board_test PRIVATE -Wl,--disable-new-dtags)
    set_target_properties(dual_rp_handoff_board_test PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "$ORIGIN/../lib")
    target_link_options(dual_rp_handoff_board_test PRIVATE -Wl,--disable-new-dtags)
    set_target_properties(sar_eo_runtime_board_test PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "$ORIGIN/../lib")
    set_target_properties(formal_joint_board_test PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "$ORIGIN/../lib")
    target_link_options(sar_eo_runtime_board_test PRIVATE -Wl,--disable-new-dtags)
    target_link_options(formal_joint_board_test PRIVATE -Wl,--disable-new-dtags)
    set_target_properties(runtime_calibration_board_test PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "$ORIGIN/../lib")
    target_link_options(runtime_calibration_board_test PRIVATE -Wl,--disable-new-dtags)
    install(TARGETS sar_eo_runtime_board_test RUNTIME DESTINATION bin)
    install(DIRECTORY vendor/dagtest/lib/ DESTINATION lib FILES_MATCHING PATTERN "*.so*")
    if(HC_INSTALL_LOCAL_DATA)
        install(DIRECTORY data/eo data/sar data/sar_reference DESTINATION data)
    endif()
    install(DIRECTORY config/ DESTINATION config PATTERN "frames.csv" EXCLUDE)
    install(FILES docs/sar_eo_runtime.md DESTINATION docs)
endif()

option(HC_BUILD_HOST_TESTS "Build isolated software-only regression tests" OFF)
if(HC_BUILD_HOST_TESTS)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64" OR CMAKE_CXX_COMPILER MATCHES "aarch64")
        message(FATAL_ERROR "Configure host regression separately under build/host with native compilers")
    endif()
    enable_testing()
    add_executable(buffer_range_test validation/host/buffer_range_test.cpp)
    target_link_libraries(buffer_range_test PRIVATE execution_backend)
    add_test(NAME buffer_ranges COMMAND buffer_range_test)
    add_executable(execution_foundation_test validation/host/execution_foundation_test.cpp)
    target_link_libraries(execution_foundation_test PRIVATE runtime_layer)
    add_test(NAME execution_foundation COMMAND execution_foundation_test)
    add_executable(csa_cpu_adapter_test validation/host/csa_cpu_adapter_test.cpp)
    target_link_libraries(csa_cpu_adapter_test PRIVATE runtime_layer satellite_applications)
    add_test(NAME csa_cpu_adapter COMMAND csa_cpu_adapter_test)
    add_executable(csa_fpga_adapter_test validation/host/csa_fpga_adapter_test.cpp)
    target_include_directories(csa_fpga_adapter_test PRIVATE vendor/csa/include vendor/ffttest/include)
    target_link_libraries(csa_fpga_adapter_test PRIVATE runtime_layer satellite_applications)
    add_test(NAME csa_fpga_adapter COMMAND csa_fpga_adapter_test)
    add_executable(sar_eo_runtime_test validation/host/sar_eo_runtime_test.cpp)
    target_link_libraries(sar_eo_runtime_test PRIVATE runtime_layer satellite_applications)
    add_test(NAME sar_eo_runtime COMMAND sar_eo_runtime_test)
    add_executable(formal_scheduler_test validation/host/formal_scheduler_test.cpp)
    target_include_directories(formal_scheduler_test SYSTEM PRIVATE vendor/dagtest/deps/include)
    target_link_libraries(formal_scheduler_test PRIVATE scheduling_layer)
    add_test(NAME formal_scheduler COMMAND formal_scheduler_test ${CMAKE_CURRENT_SOURCE_DIR})
    add_executable(runtime_release_test validation/host/runtime_release_test.cpp)
    target_link_libraries(runtime_release_test PRIVATE runtime_layer)
    add_test(NAME runtime_release COMMAND runtime_release_test)
    add_executable(sar_reference_replay_test validation/host/sar_reference_replay_test.cpp)
    target_include_directories(sar_reference_replay_test SYSTEM PRIVATE vendor/dagtest/deps/include)
    target_link_libraries(sar_reference_replay_test PRIVATE runtime_layer satellite_applications)
    add_test(NAME sar_reference_replay COMMAND sar_reference_replay_test ${CMAKE_CURRENT_SOURCE_DIR})
    add_executable(online_runtime_test validation/host/online_runtime_test.cpp)
    target_link_libraries(online_runtime_test PRIVATE runtime_layer satellite_applications)
    add_test(NAME online_runtime COMMAND online_runtime_test)
    add_executable(formal_device_runtime_test validation/host/formal_device_runtime_test.cpp)
    target_link_libraries(formal_device_runtime_test PRIVATE runtime_layer)
    add_test(NAME formal_device_runtime COMMAND formal_device_runtime_test)
    add_executable(runtime_feedback_test validation/host/runtime_feedback_test.cpp)
    target_link_libraries(runtime_feedback_test PRIVATE runtime_layer)
    add_test(NAME runtime_feedback COMMAND runtime_feedback_test)
    add_executable(reserved_demands_test validation/host/reserved_demands_test.cpp)
    target_link_libraries(reserved_demands_test PRIVATE task_model_layer)
    add_test(NAME reserved_demands COMMAND reserved_demands_test)
    set_tests_properties(runtime_feedback PROPERTIES TIMEOUT 20)
    add_executable(frozen_deployment_test validation/host/frozen_deployment_test.cpp)
    target_include_directories(frozen_deployment_test SYSTEM PRIVATE vendor/dagtest/deps/include)
    target_link_libraries(frozen_deployment_test PRIVATE scheduling_layer)
    add_test(NAME frozen_deployment COMMAND frozen_deployment_test ${CMAKE_CURRENT_SOURCE_DIR})
    add_executable(trace_archive_test validation/host/trace_archive_test.cpp)
    target_include_directories(trace_archive_test SYSTEM PRIVATE vendor/dagtest/deps/include)
    target_link_libraries(trace_archive_test PRIVATE runtime_layer)
    add_test(NAME trace_archive COMMAND trace_archive_test)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME trace_export COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/validation/host/trace_export_test.py ${CMAKE_CURRENT_SOURCE_DIR})
    add_executable(logical_budget_test validation/host/logical_budget_test.cpp)
    target_link_libraries(logical_budget_test PRIVATE runtime_layer)
    add_test(NAME logical_budget COMMAND logical_budget_test)
    add_executable(formal_pilot_test validation/host/formal_pilot_test.cpp)
    add_executable(npu_timing_backend_test validation/host/npu_timing_backend_test.cpp)
    target_link_libraries(npu_timing_backend_test PRIVATE execution_backend)
    add_test(NAME npu_timing_backend COMMAND npu_timing_backend_test)
    set_tests_properties(npu_timing_backend PROPERTIES TIMEOUT 10)
    target_link_libraries(formal_pilot_test PRIVATE runtime_layer satellite_applications)
    add_test(NAME formal_pilot COMMAND formal_pilot_test ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME formal_pilot_four_rm COMMAND formal_pilot_test ${CMAKE_CURRENT_SOURCE_DIR} --four-rm)
    add_test(NAME formal_pilot_two_jobs COMMAND formal_pilot_test ${CMAKE_CURRENT_SOURCE_DIR} --two-jobs)
    add_test(NAME formal_pilot_three_rm COMMAND formal_pilot_test ${CMAKE_CURRENT_SOURCE_DIR} --three-rm)
    add_test(NAME formal_pilot_window COMMAND formal_pilot_test ${CMAKE_CURRENT_SOURCE_DIR} --window)
    add_test(NAME formal_pilot_qha93608 COMMAND formal_pilot_test ${CMAKE_CURRENT_SOURCE_DIR} --qha93608)
    add_test(NAME formal_pilot_qha93608_early_failure COMMAND formal_pilot_test ${CMAKE_CURRENT_SOURCE_DIR} --qha93608-early-fail)
    set_tests_properties(formal_pilot_qha93608 PROPERTIES TIMEOUT 40)
    set_tests_properties(formal_pilot_window PROPERTIES TIMEOUT 40)
    set_tests_properties(formal_pilot_two_jobs PROPERTIES TIMEOUT 40)
    add_test(NAME formal_pilot_four_rm_timer COMMAND formal_pilot_test ${CMAKE_CURRENT_SOURCE_DIR} --timer)
    set_tests_properties(formal_pilot_four_rm_timer PROPERTIES TIMEOUT 40)
    add_test(NAME formal_pilot_initialize COMMAND formal_pilot_test ${CMAKE_CURRENT_SOURCE_DIR} --initialize)
    add_test(NAME formal_pilot_first_submit COMMAND formal_pilot_test ${CMAKE_CURRENT_SOURCE_DIR} --first-submit)
    set_tests_properties(formal_pilot formal_pilot_four_rm formal_pilot_initialize formal_pilot_first_submit PROPERTIES TIMEOUT 40)
    add_executable(fpga_preparation_test validation/host/fpga_preparation_test.cpp)
    target_link_libraries(fpga_preparation_test PRIVATE execution_backend)
    add_test(NAME fpga_preparation COMMAND fpga_preparation_test)
    add_executable(experimental_dpr_test validation/host/experimental_dpr_test.cpp)
    target_link_libraries(experimental_dpr_test PRIVATE execution_backend)
    add_test(NAME experimental_dpr COMMAND experimental_dpr_test)
    add_test(NAME experimental_dpr_timeout COMMAND experimental_dpr_test --timeout)
    add_executable(dual_session_policy_test validation/host/dual_session_policy_test.cpp vendor/dagtest/hw/dual_session.c)
    target_include_directories(dual_session_policy_test PRIVATE vendor/dagtest/hw)
    add_test(NAME dual_session_policy COMMAND dual_session_policy_test)
    add_executable(joint_rp_protocol_test validation/host/joint_rp_protocol_test.cpp
        vendor/dagtest/dag/shared_rp_protocol.c vendor/dagtest/imagemake/protocol.c vendor/dagtest/hw/json.c)
    target_compile_options(joint_rp_protocol_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(joint_rp_protocol_test PRIVATE -Wl,--gc-sections)
    target_include_directories(joint_rp_protocol_test PRIVATE vendor/dagtest/hw)
    target_link_libraries(joint_rp_protocol_test PRIVATE satellite_applications)
    add_test(NAME joint_rp_protocol COMMAND joint_rp_protocol_test)
    add_executable(device_workers_test validation/host/device_workers_test.cpp)
    target_link_libraries(device_workers_test PRIVATE satellite_applications)
    add_test(NAME device_workers COMMAND device_workers_test)
    add_executable(eo_reference_test validation/host/eo_reference_test.cpp)
    target_link_libraries(eo_reference_test PRIVATE satellite_applications)
    add_test(NAME eo_reference COMMAND eo_reference_test)
    set_tests_properties(device_workers PROPERTIES TIMEOUT 20)
    set_tests_properties(experimental_dpr experimental_dpr_timeout PROPERTIES TIMEOUT 10)
    add_test(NAME firmware_preparation COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/validation/host/firmware_preparation_test.py ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME calibration_report COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/validation/host/calibration_report_test.py ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME final_calibration_report COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/validation/host/final_calibration_report_test.py ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME w3_resource_contract COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/validation/host/w3_resource_contract_test.py ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME calibration_runner_cli COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/validation/host/calibration_runner_cli_test.py
        $<TARGET_FILE:runtime_calibration_board_test> ${CMAKE_CURRENT_SOURCE_DIR})
    add_executable(calibration_backend_test validation/host/calibration_backend_test.cpp)
    target_link_libraries(calibration_backend_test PRIVATE satellite_applications)
    add_test(NAME calibration_backend COMMAND calibration_backend_test)
    add_executable(shared_m2_protocol_test validation/host/shared_m2_protocol_test.c)
    target_include_directories(shared_m2_protocol_test PRIVATE vendor/dagtest/hw vendor/dagtest/dag)
    target_compile_options(shared_m2_protocol_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(shared_m2_protocol_test PRIVATE -Wl,--gc-sections)
    add_test(NAME shared_m2_protocol COMMAND shared_m2_protocol_test)
    add_executable(local_dpr_protocol_test validation/host/local_dpr_protocol_test.c)
    target_include_directories(local_dpr_protocol_test PRIVATE vendor/dagtest/hw vendor/dagtest/dag)
    target_compile_options(local_dpr_protocol_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(local_dpr_protocol_test PRIVATE -Wl,--gc-sections)
    add_test(NAME local_dpr_protocol COMMAND local_dpr_protocol_test)
    add_executable(lease_checkpoint_test validation/host/lease_checkpoint_test.c)
    target_include_directories(lease_checkpoint_test PRIVATE vendor/dagtest/hw vendor/dagtest/dag)
    target_compile_options(lease_checkpoint_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(lease_checkpoint_test PRIVATE -Wl,--gc-sections)
    add_test(NAME lease_checkpoint COMMAND lease_checkpoint_test)
    add_executable(dual_rp_handoff_protocol_test validation/host/dual_rp_handoff_test.c vendor/dagtest/dag/nms.c)
    target_include_directories(dual_rp_handoff_protocol_test PRIVATE vendor/dagtest/hw vendor/dagtest/dag)
    target_compile_options(dual_rp_handoff_protocol_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(dual_rp_handoff_protocol_test PRIVATE -Wl,--gc-sections)
    add_test(NAME dual_rp_handoff_protocol COMMAND dual_rp_handoff_protocol_test)
    set_tests_properties(dual_rp_handoff_protocol PROPERTIES TIMEOUT 10)
    add_test(NAME dual_rp_handoff_cli COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/validation/host/dual_rp_handoff_cli_test.py
        $<TARGET_FILE:dual_rp_handoff_board_test> ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME dual_rp_handoff_results COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/validation/host/dual_rp_results_test.py ${CMAKE_CURRENT_SOURCE_DIR})
    add_executable(fft_npu_probe_protocol_test validation/host/fft_npu_probe_test.c)
    target_include_directories(fft_npu_probe_protocol_test PRIVATE vendor/dagtest/hw vendor/dagtest/dag)
    target_compile_options(fft_npu_probe_protocol_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(fft_npu_probe_protocol_test PRIVATE -Wl,--gc-sections)
    target_link_libraries(fft_npu_probe_protocol_test PRIVATE Threads::Threads)
    add_test(NAME fft_npu_probe_protocol COMMAND fft_npu_probe_protocol_test)
    add_executable(fft_npu_evidence_test validation/host/fft_npu_evidence_test.cpp)
    target_link_libraries(fft_npu_evidence_test PRIVATE satellite_applications)
    add_test(NAME fft_npu_evidence COMMAND fft_npu_evidence_test)
    set_tests_properties(fft_npu_probe_protocol PROPERTIES TIMEOUT 10)
    add_test(NAME fft_npu_probe_cli COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/validation/host/fft_npu_probe_cli_test.py
        $<TARGET_FILE:fft_npu_overlap_board_test> ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME formal_results COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_CURRENT_SOURCE_DIR}/validation/host/formal_results_test.py ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME budget_audit COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_CURRENT_SOURCE_DIR}/validation/host/budget_audit_test.py ${CMAKE_CURRENT_SOURCE_DIR})
    add_executable(device_handoff_test validation/host/device_handoff_test.cpp)
    target_include_directories(device_handoff_test PRIVATE include)
    target_link_libraries(device_handoff_test PRIVATE Threads::Threads)
    add_test(NAME device_handoff COMMAND device_handoff_test)
    set_tests_properties(device_handoff PROPERTIES TIMEOUT 10)
    add_executable(fpga_manager_spawn_test validation/host/fpga_manager_spawn_test.c)
    target_include_directories(fpga_manager_spawn_test PRIVATE vendor/dagtest/hw)
    target_compile_options(fpga_manager_spawn_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(fpga_manager_spawn_test PRIVATE -Wl,--gc-sections)
    target_link_libraries(fpga_manager_spawn_test PRIVATE Threads::Threads)
    add_dependencies(fpga_manager_spawn_test fpga_manager_loader)
    add_test(NAME fpga_manager_spawn COMMAND fpga_manager_spawn_test)
    set_tests_properties(fpga_manager_spawn PROPERTIES TIMEOUT 10)
    add_test(NAME pilot_cli COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/validation/host/pilot_cli_test.py $<TARGET_FILE:formal_joint_board_test>
        ${CMAKE_CURRENT_SOURCE_DIR} $<TARGET_FILE:chapter4_runtime_inspect>)
endif()
