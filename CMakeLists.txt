cmake_minimum_required(VERSION 3.24)

project(XRFrameGenerationBridge VERSION 0.1386.0 LANGUAGES CXX)

if(MSVC)
    # The standalone layer is injected into hosts that
    # can preload an older game-local MSVCP140.dll. Initialize mutex/CV storage
    # through that loaded runtime instead of relying on the newer toolset's
    # constexpr representation.
    add_compile_definitions(_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)
endif()

# Standalone layer and API harnesses use the same optimized Release DLL.
set(XRFG_TEST_LAYER_DLL "${CMAKE_CURRENT_BINARY_DIR}/Release/XR_APILAYER_XRFrameBridge_diagnostic.dll" CACHE FILEPATH "Autonomous DLL tested by layer harnesses")
set(XRFG_LAYER_KIND SHARED)
set(XRFG_LAYER_SOURCE src/layer/openxr_layer.cpp)
set(XRFG_SYNTHESIS_SOURCE src/d3d12/d3d12_frame_synthesizer.cpp)
set(XRFG_SYNTHESIS_SHADER "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/frame_synthesis.hlsl")
set(XRFG_TEST_NVIDIA_ROUTE "new" CACHE STRING "Runtime route exercised by renderer fixtures")
set_property(CACHE XRFG_TEST_NVIDIA_ROUTE PROPERTY STRINGS new djules)
if(NOT XRFG_TEST_NVIDIA_ROUTE MATCHES "^(new|djules)$")
    message(FATAL_ERROR "Unknown test runtime route")
endif()


option(XRFG_BUILD_LAYER "Build the Windows OpenXR API layer" ON)
option(XRFG_BUILD_TESTS "Build the core test executable" ON)
option(XRFG_TEST_RIFE_GPU "Enable portable RIFE tests (requires shared runtime and CUDA GPU)" OFF)
option(XRFG_BUILD_STANDALONE "Build the Windows standalone tray launcher" ON)

# 0.2 V576: a Win32 configure builds the 32-bit layer alone, for 32-bit D3D11
# games. The tray stays 64-bit and arms both layers. AMD ships FidelityFX and
# NVIDIA the NGX library for x64 only: the 32-bit layer has NVIDIA optical
# flow alone, with stand-ins for both libraries that fail at initialisation.
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(XRFG_X86 ON)
    set(XRFG_BUILD_STANDALONE OFF CACHE BOOL "" FORCE)
    set(XRFG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
else()
    set(XRFG_X86 OFF)
endif()
set(XRFG_DEPENDENCY_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.local/ofxr-autonomous-deps" CACHE PATH "Standalone vendor SDK and runtime store")
set(XRFG_DLSS_SDK_ROOT "${XRFG_DEPENDENCY_ROOT}/DLSS" CACHE PATH "NVIDIA DLSS SDK")
set(XRFG_FSR_RUNTIME "${XRFG_DEPENDENCY_ROOT}/runtime/fsr-optiscaler/ofxr_amd_fidelityfx_framegeneration_dx12.dll" CACHE FILEPATH "Private FSR FG provider")
set(XRFG_AFW_RUNTIME "${XRFG_DEPENDENCY_ROOT}/runtime/afw-beta6/PDAFWPlugin.dll" CACHE FILEPATH "Official AFW beta6 provider")
set(XRFG_OPENVR_INCLUDE_DIR "${XRFG_DEPENDENCY_ROOT}/OpenVR/include" CACHE PATH "OpenVR headers")
set(XRFG_VULKAN_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/Vulkan-Headers/include" CACHE PATH "Vulkan headers")


set(XRFG_OPENXR_SDK_ROOT
    "${CMAKE_CURRENT_SOURCE_DIR}/external/OpenXR-SDK"
    CACHE PATH
    "Path to Khronos OpenXR-SDK containing include/openxr/openxr.h")

set(XRFG_FIDELITYFX_SDK_ROOT
    "${XRFG_DEPENDENCY_ROOT}/FidelityFX/sdk"
    CACHE PATH
    "Path to the pinned AMD FidelityFX SDK v1.1.4 source tree")

set(XRFG_NVIDIA_OPTICAL_FLOW_SDK_ROOT
    "${CMAKE_CURRENT_SOURCE_DIR}/external/NVIDIA-Optical-Flow-SDK-5.0.7/Optical_Flow_SDK_5.0.7"
    CACHE PATH
    "Path to the NVIDIA Optical Flow SDK 5.0.7 root")

set(XRFG_FIDELITYFX_API_INCLUDE_DIR
    "${XRFG_DEPENDENCY_ROOT}/FidelityFX/ffx-api/include/ffx_api"
    CACHE PATH
    "Path to the modular FidelityFX API headers used by FSR frame generation")

add_library(xrfg_core STATIC
    src/core/interface_metrics.cpp
    src/core/fps_overlay_model.cpp
    src/core/elliott_meter.cpp
    src/core/image.cpp
    src/core/optical_flow.cpp
    src/core/pose.cpp)
target_include_directories(xrfg_core PUBLIC include)
target_compile_features(xrfg_core PUBLIC cxx_std_20)

add_executable(xrfg_reference src/reference/main.cpp)
target_link_libraries(xrfg_reference PRIVATE xrfg_core)

# Separate-process consumer for V30006's RAM-only frame cadence capture.
# The injected layer never performs a disk write or starts a worker thread.
add_executable(xrfg_pose_cadence_watch
    src/reference/pose_cadence_watch.cpp
    src/common/ram_timing.cpp)
target_include_directories(xrfg_pose_cadence_watch PRIVATE include)
target_compile_features(xrfg_pose_cadence_watch PRIVATE cxx_std_20)

if(MSVC)
    foreach(target xrfg_core xrfg_reference xrfg_pose_cadence_watch)
        target_compile_options(${target} PRIVATE /W4 /permissive- /EHsc)
        target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    endforeach()
endif()

if(XRFG_BUILD_TESTS)
    enable_testing()
    if(WIN32)
        add_executable(xrfg_optiscaler_module_tests tests/optiscaler_module_tests.cpp)
        target_include_directories(xrfg_optiscaler_module_tests PRIVATE include)
        target_compile_features(xrfg_optiscaler_module_tests PRIVATE cxx_std_20)
        target_link_libraries(xrfg_optiscaler_module_tests PRIVATE version)
    endif()
    if(WIN32)
        add_library(xrfg_luke_marker_custom SHARED tests/luke_detection_marker.cpp)
        add_library(xrfg_luke_marker_named SHARED tests/luke_detection_marker.cpp)
        set_target_properties(xrfg_luke_marker_named PROPERTIES OUTPUT_NAME RealVR64)
        add_executable(xrfg_luke_detection_tests tests/luke_detection_tests.cpp src/ingress/luke_detection.cpp)
        target_include_directories(xrfg_luke_detection_tests PRIVATE include)
        target_compile_features(xrfg_luke_detection_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_luke_detection_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN XRFG_LUKE_DETECTION_TESTS)
        add_dependencies(xrfg_luke_detection_tests xrfg_luke_marker_custom xrfg_luke_marker_named)
        foreach(game DOOMTheDarkAges TheGreatCircle)
            add_test(NAME xrfg_luke_detection_legacy_${game} COMMAND "${CMAKE_COMMAND}"
                "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_detection_tests>"
                "-DCUSTOM_MARKER=$<TARGET_FILE:xrfg_luke_marker_custom>"
                "-DNAMED_MARKER=$<TARGET_FILE:xrfg_luke_marker_named>"
                "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/legacy-recognition-${game}"
                "-DGAME_EXE=${game}.exe"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_legacy_luke_detection.cmake")
        endforeach()

        add_test(NAME xrfg_luke_detection_lifecycle COMMAND xrfg_luke_detection_tests
            "$<TARGET_FILE:xrfg_luke_marker_custom>" "$<TARGET_FILE:xrfg_luke_marker_named>")
        add_test(NAME xrfg_luke_detection_preloaded COMMAND xrfg_luke_detection_tests
            "$<TARGET_FILE:xrfg_luke_marker_custom>" "$<TARGET_FILE:xrfg_luke_marker_named>" --preloaded)
        add_executable(xrfg_streamline_native_interface_tests tests/streamline_native_interface_tests.cpp)
        target_link_libraries(xrfg_streamline_native_interface_tests PRIVATE d3d12)
        target_include_directories(xrfg_streamline_native_interface_tests PRIVATE include "${CMAKE_CURRENT_SOURCE_DIR}/include/xrfg/native_ingress")
        target_compile_features(xrfg_streamline_native_interface_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_streamline_native_interface_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        if(MSVC)
            target_compile_options(xrfg_streamline_native_interface_tests PRIVATE /W4 /permissive- /EHsc)
        endif()
        add_test(NAME xrfg_streamline_native_interface_tests COMMAND xrfg_streamline_native_interface_tests)
    endif()
    add_executable(xrfg_compositor_presentation_rate_tests tests/compositor_presentation_rate_tests.cpp)
    target_include_directories(xrfg_compositor_presentation_rate_tests PRIVATE include)
    target_compile_features(xrfg_compositor_presentation_rate_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_compositor_presentation_rate_tests COMMAND xrfg_compositor_presentation_rate_tests)
    add_executable(xrfg_private_output_distributor_tests tests/private_output_distributor_tests.cpp)
    target_include_directories(xrfg_private_output_distributor_tests PRIVATE include)
    target_compile_features(xrfg_private_output_distributor_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_private_output_distributor_tests COMMAND xrfg_private_output_distributor_tests)
    add_executable(xrfg_independent_pacing_tests tests/independent_pacing_tests.cpp)
    target_include_directories(xrfg_independent_pacing_tests PRIVATE include)
    target_compile_features(xrfg_independent_pacing_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_independent_pacing_tests COMMAND xrfg_independent_pacing_tests)
    add_executable(xrfg_auto_multiplier_tests tests/auto_multiplier_tests.cpp)
    target_include_directories(xrfg_auto_multiplier_tests PRIVATE include)
    target_compile_features(xrfg_auto_multiplier_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_auto_multiplier_tests COMMAND xrfg_auto_multiplier_tests)
    add_executable(xrfg_registry_teardown_tests tests/registry_teardown_tests.cpp)
    target_include_directories(xrfg_registry_teardown_tests PRIVATE include)
    target_compile_features(xrfg_registry_teardown_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_registry_teardown_tests COMMAND xrfg_registry_teardown_tests)
    set_tests_properties(xrfg_registry_teardown_tests PROPERTIES
        PASS_REGULAR_EXPRESSION "static teardown clean" FAIL_REGULAR_EXPRESSION "FAIL")
    add_executable(xrfg_half_rate_guide_cadence_tests tests/half_rate_guide_cadence_tests.cpp)
    target_include_directories(xrfg_half_rate_guide_cadence_tests PRIVATE include)
    target_compile_features(xrfg_half_rate_guide_cadence_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_half_rate_guide_cadence_tests COMMAND xrfg_half_rate_guide_cadence_tests)
    add_executable(xrfg_independent_startup_replay_tests tests/independent_startup_replay_tests.cpp)
    target_include_directories(xrfg_independent_startup_replay_tests PRIVATE include)
    target_compile_features(xrfg_independent_startup_replay_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_independent_startup_replay COMMAND xrfg_independent_startup_replay_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/pimax_r15_startup_recovery.csv")
    add_executable(xrfg_independent_receipt_freshness_tests tests/independent_receipt_freshness_tests.cpp)
    target_include_directories(xrfg_independent_receipt_freshness_tests PRIVATE include)
    target_compile_features(xrfg_independent_receipt_freshness_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_independent_receipt_freshness COMMAND xrfg_independent_receipt_freshness_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/pimax_r16_phase_receipts.csv")

    add_executable(xrfg_rife_handoff_schedule_tests tests/rife_handoff_schedule_tests.cpp)
    target_include_directories(xrfg_rife_handoff_schedule_tests PRIVATE include)
    target_compile_features(xrfg_rife_handoff_schedule_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_rife_handoff_schedule_tests COMMAND xrfg_rife_handoff_schedule_tests)
    add_executable(xrfg_two_output_schedule_tests tests/two_output_schedule_tests.cpp)
    target_include_directories(xrfg_two_output_schedule_tests PRIVATE include)
    target_compile_features(xrfg_two_output_schedule_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_two_output_schedule_tests COMMAND xrfg_two_output_schedule_tests)
    add_executable(xrfg_midpoint_schedule_tests tests/midpoint_schedule_tests.cpp)
    target_include_directories(xrfg_midpoint_schedule_tests PRIVATE include)
    target_compile_features(xrfg_midpoint_schedule_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_midpoint_schedule_tests COMMAND xrfg_midpoint_schedule_tests)
    add_executable(xrfg_horizon_motion_interval_tests tests/horizon_motion_interval_tests.cpp)
    target_include_directories(xrfg_horizon_motion_interval_tests PRIVATE include)
    target_compile_features(xrfg_horizon_motion_interval_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_horizon_motion_interval COMMAND xrfg_horizon_motion_interval_tests)
    add_executable(xrfg_dlss_input_region_tests tests/dlss_input_region_tests.cpp)
    target_include_directories(xrfg_dlss_input_region_tests PRIVATE include)
    target_compile_features(xrfg_dlss_input_region_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_dlss_input_region_tests COMMAND xrfg_dlss_input_region_tests)
    add_executable(xrfg_luke_color_token_tests tests/luke_color_token_tests.cpp)
    target_include_directories(xrfg_luke_color_token_tests PRIVATE include)
    target_compile_features(xrfg_luke_color_token_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_luke_color_token_tests COMMAND xrfg_luke_color_token_tests)
    add_executable(xrfg_fsr_cadence_probe_tests tests/fsr_cadence_probe_tests.cpp)
    target_include_directories(xrfg_fsr_cadence_probe_tests PRIVATE include)
    target_compile_features(xrfg_fsr_cadence_probe_tests PRIVATE cxx_std_20)
    target_compile_definitions(xrfg_fsr_cadence_probe_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    add_test(NAME xrfg_fsr_cadence_probe_tests COMMAND xrfg_fsr_cadence_probe_tests)
    add_executable(xrfg_three_slot_buffer_tests tests/three_slot_buffer_tests.cpp)
    target_include_directories(xrfg_three_slot_buffer_tests PRIVATE include)
    target_compile_features(xrfg_three_slot_buffer_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_three_slot_buffer_tests COMMAND xrfg_three_slot_buffer_tests)
    add_executable(xrfg_luke_counter_probe_tests tests/luke_counter_probe_tests.cpp)
    target_include_directories(xrfg_luke_counter_probe_tests PRIVATE include)
    target_compile_features(xrfg_luke_counter_probe_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_luke_counter_probe_tests COMMAND xrfg_luke_counter_probe_tests)
    add_executable(xrfg_luke_eye_canvas_tests tests/luke_eye_canvas_tests.cpp)
    target_include_directories(xrfg_luke_eye_canvas_tests PRIVATE include)
    target_compile_features(xrfg_luke_eye_canvas_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_luke_eye_canvas_tests COMMAND xrfg_luke_eye_canvas_tests)
    add_executable(xrfg_gta_headlock_tests tests/luke_gta_headlock_tests.cpp)
    target_include_directories(xrfg_gta_headlock_tests PRIVATE include)
    target_compile_features(xrfg_gta_headlock_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_gta_headlock_tests COMMAND xrfg_gta_headlock_tests)
    add_executable(xrfg_gta_runtime_binding_tests tests/gta_runtime_binding_tests.cpp)
    target_include_directories(xrfg_gta_runtime_binding_tests PRIVATE include)
    target_compile_features(xrfg_gta_runtime_binding_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_gta_runtime_binding_tests COMMAND xrfg_gta_runtime_binding_tests)
    add_executable(xrfg_osr_source_timing_tests tests/osr_source_timing_tests.cpp)
    target_include_directories(xrfg_osr_source_timing_tests PRIVATE include)
    target_compile_features(xrfg_osr_source_timing_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_osr_source_timing COMMAND xrfg_osr_source_timing_tests)
    add_executable(xrfg_rdr2_runtime_binding_tests tests/rdr2_runtime_binding_tests.cpp)
    target_include_directories(xrfg_rdr2_runtime_binding_tests PRIVATE include)
    target_compile_features(xrfg_rdr2_runtime_binding_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_rdr2_runtime_binding_tests COMMAND xrfg_rdr2_runtime_binding_tests)
    add_executable(xrfg_gta_eye_reference_tests tests/luke_gta_eye_reference_tests.cpp)
    target_include_directories(xrfg_gta_eye_reference_tests PRIVATE include)
    target_compile_features(xrfg_gta_eye_reference_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_gta_eye_reference_tests COMMAND xrfg_gta_eye_reference_tests)
    add_executable(xrfg_luke_origin_continuity_tests tests/luke_origin_continuity_tests.cpp)
    target_include_directories(xrfg_luke_origin_continuity_tests PRIVATE include)
    target_compile_features(xrfg_luke_origin_continuity_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_luke_origin_continuity_tests COMMAND xrfg_luke_origin_continuity_tests)
    add_executable(xrfg_core_tests tests/core_tests.cpp)
    target_link_libraries(xrfg_core_tests PRIVATE xrfg_core)
    if(MSVC)
        target_compile_options(xrfg_core_tests PRIVATE /W4 /permissive- /EHsc)
        target_compile_definitions(xrfg_core_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    add_test(NAME xrfg_core_tests COMMAND xrfg_core_tests)
    if(WIN32)
        add_executable(xrfg_luke_world_scale_config_tests tests/luke_world_scale_config_tests.cpp)
        target_include_directories(xrfg_luke_world_scale_config_tests PRIVATE include)
        target_compile_features(xrfg_luke_world_scale_config_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_luke_world_scale_config_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_luke_world_scale_config COMMAND xrfg_luke_world_scale_config_tests)
        add_executable(xrfg_osr_hole_fill_tests tests/osr_hole_fill_tests.cpp)
        target_include_directories(xrfg_osr_hole_fill_tests PRIVATE include)
        target_compile_features(xrfg_osr_hole_fill_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_osr_hole_fill_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_osr_hole_fill COMMAND xrfg_osr_hole_fill_tests)
        add_executable(xrfg_osr_full_warp_tests tests/osr_full_warp_tests.cpp)
        target_include_directories(xrfg_osr_full_warp_tests PRIVATE include)
        target_compile_features(xrfg_osr_full_warp_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_osr_full_warp_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_osr_full_warp COMMAND xrfg_osr_full_warp_tests)
        add_executable(xrfg_uevr_afr_osr_tests tests/uevr_afr_osr_tests.cpp)
        target_include_directories(xrfg_uevr_afr_osr_tests PRIVATE include)
        target_compile_features(xrfg_uevr_afr_osr_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_uevr_afr_osr_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_uevr_afr_osr COMMAND xrfg_uevr_afr_osr_tests)
        add_executable(xrfg_reframework_afr_osr_tests tests/reframework_afr_osr_tests.cpp)
        target_include_directories(xrfg_reframework_afr_osr_tests PRIVATE include)
        target_compile_features(xrfg_reframework_afr_osr_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_reframework_afr_osr_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_reframework_afr_osr COMMAND xrfg_reframework_afr_osr_tests)
    endif()
    add_executable(xrfg_fps_overlay_tests tests/fps_overlay_tests.cpp)
    target_link_libraries(xrfg_fps_overlay_tests PRIVATE xrfg_core)
    add_test(NAME xrfg_fps_overlay_tests COMMAND xrfg_fps_overlay_tests)

    add_executable(xrfg_optical_flow_tests tests/optical_flow_tests.cpp)
    target_link_libraries(xrfg_optical_flow_tests PRIVATE xrfg_core)
    if(MSVC)
        target_compile_options(xrfg_optical_flow_tests PRIVATE /W4 /permissive- /EHsc)
        target_compile_definitions(xrfg_optical_flow_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    add_test(NAME xrfg_optical_flow_tests COMMAND xrfg_optical_flow_tests)
endif()

if(WIN32 AND XRFG_BUILD_LAYER)
    if(NOT EXISTS "${XRFG_OPENXR_SDK_ROOT}/include/openxr/openxr.h" OR
       NOT EXISTS "${XRFG_OPENXR_SDK_ROOT}/include/openxr/openxr_platform_defines.h" OR
       NOT EXISTS "${XRFG_OPENXR_SDK_ROOT}/include/openxr/openxr_loader_negotiation.h" OR
       NOT EXISTS "${XRFG_OPENXR_SDK_ROOT}/include/openxr/openxr_platform.h")
        message(FATAL_ERROR
            "XRFG_OPENXR_SDK_ROOT must point to the required Khronos OpenXR-SDK generated headers")
    endif()

    find_program(XRFG_FXC_EXECUTABLE fxc.exe
        HINTS
            "C:/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64")
    if(NOT XRFG_FXC_EXECUTABLE)
        message(FATAL_ERROR "fxc.exe from the Windows SDK is required for frame-synthesis shaders")
    endif()

    set(XRFG_FIDELITYFX_INCLUDE_DIR
        "${XRFG_FIDELITYFX_SDK_ROOT}/include")
    set(XRFG_FIDELITYFX_LIBRARY_DIR
        "${XRFG_FIDELITYFX_SDK_ROOT}/bin/ffx_sdk")
    set(XRFG_FIDELITYFX_OPTICALFLOW_LIBRARY
        "${XRFG_FIDELITYFX_LIBRARY_DIR}/ofxr_ffx_opticalflow_x64.lib")
    set(XRFG_FIDELITYFX_DX12_LIBRARY
        "${XRFG_FIDELITYFX_LIBRARY_DIR}/ofxr_ffx_backend_dx12_x64.lib")
    if(NOT EXISTS "${XRFG_FIDELITYFX_INCLUDE_DIR}/FidelityFX/host/ffx_opticalflow.h" OR
       NOT EXISTS "${XRFG_FIDELITYFX_INCLUDE_DIR}/FidelityFX/host/backends/dx12/ffx_dx12.h")
        message(FATAL_ERROR "Pinned FidelityFX SDK v1.1.4 headers are required")
    endif()
    if(XRFG_X86)
        # The 32-bit layer: stand-ins for the x64-only FidelityFX and NGX
        # libraries, which fail at initialisation (see the sources).
        set(XRFG_X86_UNAVAILABLE_SOURCES
            src/d3d12/fidelityfx_unavailable.cpp
            src/d3d12/ngx_unavailable.cpp)
        set(XRFG_FIDELITYFX_LIBRARIES)
    else()
        if(NOT EXISTS "${XRFG_FIDELITYFX_OPTICALFLOW_LIBRARY}" OR
           NOT EXISTS "${XRFG_FIDELITYFX_DX12_LIBRARY}")
            message(FATAL_ERROR
                "Pinned FidelityFX SDK v1.1.4 Release DX12/Optical Flow libraries are required")
        endif()
        set(XRFG_X86_UNAVAILABLE_SOURCES)
        set(XRFG_FIDELITYFX_LIBRARIES
            "${XRFG_FIDELITYFX_OPTICALFLOW_LIBRARY}"
            "${XRFG_FIDELITYFX_DX12_LIBRARY}")
    endif()

    set(XRFG_NVIDIA_OPTICAL_FLOW_INCLUDE_DIR
        "${XRFG_NVIDIA_OPTICAL_FLOW_SDK_ROOT}/NvOFInterface")
    if(NOT EXISTS "${XRFG_NVIDIA_OPTICAL_FLOW_INCLUDE_DIR}/nvOpticalFlowCommon.h" OR
       NOT EXISTS "${XRFG_NVIDIA_OPTICAL_FLOW_INCLUDE_DIR}/nvOpticalFlowD3D12.h")
        message(FATAL_ERROR
            "NVIDIA Optical Flow SDK 5.0.7 interface headers are required")
    endif()

    set(XRFG_GENERATED_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated-shaders")
    set(XRFG_GAME_MOTION_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/game_motion_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_PACK_INPUT_HEADER "${XRFG_GENERATED_SHADER_DIR}/pack_flow_input_shader.hpp")
    set(XRFG_FULLSCREEN_VERTEX_HEADER "${XRFG_GENERATED_SHADER_DIR}/fullscreen_vertex_shader.hpp")
    set(XRFG_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_REPROJECT_GENERATED_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/reproject_generated_pixel_shader.hpp")
    set(XRFG_REPROJECT_LATE_HUD_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/reproject_late_hud_pixel_shader.hpp")
    set(XRFG_FSR_CINEMA_VERTEX_HEADER "${XRFG_GENERATED_SHADER_DIR}/fsr_cinema_vertex_shader.hpp")
    set(XRFG_FSR_CINEMA_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/fsr_cinema_pixel_shader.hpp")
    set(XRFG_CINEMA_FLATTEN_VERTEX_HEADER "${XRFG_GENERATED_SHADER_DIR}/cinema_flatten_vertex_shader.hpp")
    set(XRFG_CINEMA_FLATTEN_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/cinema_flatten_pixel_shader.hpp")
    set(XRFG_NVIDIA_LUMA_INPUT_HEADER "${XRFG_GENERATED_SHADER_DIR}/nvidia_pack_luma_input_shader.hpp")
    set(XRFG_HYBRID_PACK_INPUT_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_pack_flow_input_shader.hpp")
    set(XRFG_HYBRID_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_HYBRID_DEPTH_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_depth_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_HYBRID_FOVEATED_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_foveated_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_DEPTH_SPLAT_CLEAR_HEADER "${XRFG_GENERATED_SHADER_DIR}/depth_splat_clear_shader.hpp")
    set(XRFG_DEPTH_SPLAT_BUILD_HEADER "${XRFG_GENERATED_SHADER_DIR}/depth_splat_build_shader.hpp")
    set(XRFG_STILL_MASK_BUILD_HEADER "${XRFG_GENERATED_SHADER_DIR}/still_mask_build_shader.hpp")
    set(XRFG_STILL_MASK_DILATE_HEADER "${XRFG_GENERATED_SHADER_DIR}/still_mask_dilate_shader.hpp")
    set(XRFG_STILL_MASK_COARSE_HEADER "${XRFG_GENERATED_SHADER_DIR}/still_mask_coarse_shader.hpp")
    set(XRFG_STILL_MASK_GLOBAL_HEADER "${XRFG_GENERATED_SHADER_DIR}/still_mask_global_shader.hpp")
    set(XRFG_CURSOR_FIX_DETECT_HEADER "${XRFG_GENERATED_SHADER_DIR}/cursor_fix_detect_shader.hpp")
    set(XRFG_CURSOR_FIX_BLOBS_HEADER "${XRFG_GENERATED_SHADER_DIR}/cursor_fix_blobs_shader.hpp")
    set(XRFG_CURSOR_FIX_MATCH_HEADER "${XRFG_GENERATED_SHADER_DIR}/cursor_fix_match_shader.hpp")
    set(XRFG_CURSOR_FIX_APPLY_VS_HEADER "${XRFG_GENERATED_SHADER_DIR}/cursor_fix_apply_vs_shader.hpp")
    set(XRFG_CURSOR_FIX_APPLY_PS_HEADER "${XRFG_GENERATED_SHADER_DIR}/cursor_fix_apply_ps_shader.hpp")
    set(XRFG_EYE_ORDER_CLEAR_HEADER "${XRFG_GENERATED_SHADER_DIR}/eye_order_clear_shader.hpp")
    set(XRFG_EYE_ORDER_MEASURE_HEADER "${XRFG_GENERATED_SHADER_DIR}/eye_order_measure_shader.hpp")
    set(XRFG_HYBRID_NVIDIA_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_nvidia_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_HYBRID_NVIDIA_DEPTH_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_nvidia_depth_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_HYBRID_NVIDIA_FOVEATED_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_nvidia_foveated_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_HYBRID_NVIDIA_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_nvidia_bidirectional_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_HYBRID_NVIDIA_BIDIRECTIONAL_DEPTH_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_nvidia_bidirectional_depth_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_HYBRID_NVIDIA_BIDIRECTIONAL_FOVEATED_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_nvidia_bidirectional_foveated_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_HYBRID_NVIDIA_FAST_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_nvidia_fast_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_HYBRID_NVIDIA_FAST_DEPTH_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_nvidia_fast_depth_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_HYBRID_NVIDIA_FAST_FOVEATED_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_nvidia_fast_foveated_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_HYBRID_NVIDIA_FAST_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_HYBRID_NVIDIA_FAST_BIDIRECTIONAL_DEPTH_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_nvidia_fast_bidirectional_depth_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_HYBRID_NVIDIA_FAST_BIDIRECTIONAL_FOVEATED_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_nvidia_fast_bidirectional_foveated_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_HYBRID_NVIDIA_PACK_INPUT_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_nvidia_pack_flow_input_shader.hpp")
    set(XRFG_HYBRID_NVIDIA_LUMA_INPUT_HEADER "${XRFG_GENERATED_SHADER_DIR}/hybrid_nvidia_pack_luma_input_shader.hpp")
    set(XRFG_NVIDIA_PACK_INPUT_HEADER "${XRFG_GENERATED_SHADER_DIR}/nvidia_pack_flow_input_shader.hpp")
    set(XRFG_NVIDIA_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/nvidia_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_NVIDIA_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/nvidia_bidirectional_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_NVIDIA_FAST_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/nvidia_fast_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_NVIDIA_FAST_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER "${XRFG_GENERATED_SHADER_DIR}/nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader.hpp")
    set(XRFG_LUKE_DEPTH_CONVERT_HEADER "${XRFG_GENERATED_SHADER_DIR}/luke_depth_convert_shader.hpp")
    set(XRFG_LUKE_DEPTH_CALIBRATE_HEADER "${XRFG_GENERATED_SHADER_DIR}/luke_depth_calibrate_shader.hpp")
    set(XRFG_LUKE_AFW_COLOR_SCALE_HEADER "${XRFG_GENERATED_SHADER_DIR}/luke_afw_color_scale_shader.hpp")
    set(XRFG_LUKE_COMPOSE_MOTION_HEADER "${XRFG_GENERATED_SHADER_DIR}/luke_compose_motion_shader.hpp")
    set(XRFG_OSR_CLEAR_HEADER "${XRFG_GENERATED_SHADER_DIR}/osr_clear_shader.hpp")
    set(XRFG_OSR_SPLAT_HEADER "${XRFG_GENERATED_SHADER_DIR}/osr_splat_shader.hpp")
    set(XRFG_OSR_FILL_HEADER "${XRFG_GENERATED_SHADER_DIR}/osr_fill_shader.hpp")
    set(XRFG_OSR_FULL_CLEAR_HEADER "${XRFG_GENERATED_SHADER_DIR}/osr_full_clear_shader.hpp")
    set(XRFG_OSR_FULL_SPLAT_HEADER "${XRFG_GENERATED_SHADER_DIR}/osr_full_splat_shader.hpp")
    set(XRFG_OSR_FULL_SPLAT_HISTORY_HEADER "${XRFG_GENERATED_SHADER_DIR}/osr_full_splat_history_shader.hpp")
    set(XRFG_OSR_FULL_SPLAT_OFFSET_HEADER "${XRFG_GENERATED_SHADER_DIR}/osr_full_splat_offset_shader.hpp")
    set(XRFG_OSR_FULL_RESOLVE_HEADER "${XRFG_GENERATED_SHADER_DIR}/osr_full_resolve_shader.hpp")
    set(XRFG_OSR_FULL_INPAINT_HEADER "${XRFG_GENERATED_SHADER_DIR}/osr_full_inpaint_shader.hpp")
    set(XRFG_UEVR_OSR_INPUT_HEADER "${XRFG_GENERATED_SHADER_DIR}/uevr_osr_input_shader.hpp")
    set(XRFG_UEVR_OSR_GUIDE_HEADER "${XRFG_GENERATED_SHADER_DIR}/uevr_osr_guide_shader.hpp")
    set(XRFG_VULKAN_D24_DECODE_HEADER "${XRFG_GENERATED_SHADER_DIR}/vulkan_d24_decode_shader.hpp")
    set(XRFG_D3D11_DEPTH_UNPACK_HEADER "${XRFG_GENERATED_SHADER_DIR}/d3d11_depth_unpack_shader.hpp")
    add_custom_command(
        OUTPUT
            "${XRFG_GAME_MOTION_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_PACK_INPUT_HEADER}"
            "${XRFG_FULLSCREEN_VERTEX_HEADER}"
            "${XRFG_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_REPROJECT_GENERATED_PIXEL_HEADER}"
            "${XRFG_REPROJECT_LATE_HUD_PIXEL_HEADER}"
            "${XRFG_FSR_CINEMA_VERTEX_HEADER}"
            "${XRFG_FSR_CINEMA_PIXEL_HEADER}"
            "${XRFG_CINEMA_FLATTEN_VERTEX_HEADER}"
            "${XRFG_CINEMA_FLATTEN_PIXEL_HEADER}"
            "${XRFG_HYBRID_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_DEPTH_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_FOVEATED_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_DEPTH_SPLAT_CLEAR_HEADER}"
            "${XRFG_DEPTH_SPLAT_BUILD_HEADER}"
            "${XRFG_STILL_MASK_BUILD_HEADER}"
            "${XRFG_STILL_MASK_DILATE_HEADER}"
            "${XRFG_STILL_MASK_COARSE_HEADER}"
            "${XRFG_CURSOR_FIX_DETECT_HEADER}"
            "${XRFG_CURSOR_FIX_BLOBS_HEADER}"
            "${XRFG_CURSOR_FIX_MATCH_HEADER}"
            "${XRFG_CURSOR_FIX_APPLY_VS_HEADER}"
            "${XRFG_CURSOR_FIX_APPLY_PS_HEADER}"
            "${XRFG_STILL_MASK_GLOBAL_HEADER}"
            "${XRFG_EYE_ORDER_CLEAR_HEADER}"
            "${XRFG_EYE_ORDER_MEASURE_HEADER}"
            "${XRFG_HYBRID_NVIDIA_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_NVIDIA_DEPTH_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_NVIDIA_FOVEATED_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_NVIDIA_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_NVIDIA_BIDIRECTIONAL_DEPTH_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_NVIDIA_BIDIRECTIONAL_FOVEATED_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_NVIDIA_FAST_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_NVIDIA_FAST_DEPTH_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_NVIDIA_FAST_FOVEATED_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_NVIDIA_FAST_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_NVIDIA_FAST_BIDIRECTIONAL_DEPTH_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_NVIDIA_FAST_BIDIRECTIONAL_FOVEATED_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_PACK_INPUT_HEADER}"
            "${XRFG_HYBRID_NVIDIA_PACK_INPUT_HEADER}"
            "${XRFG_HYBRID_NVIDIA_LUMA_INPUT_HEADER}"
            "${XRFG_NVIDIA_PACK_INPUT_HEADER}"
            "${XRFG_NVIDIA_LUMA_INPUT_HEADER}"
            "${XRFG_NVIDIA_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_NVIDIA_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_NVIDIA_FAST_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_NVIDIA_FAST_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_LUKE_DEPTH_CONVERT_HEADER}"
            "${XRFG_LUKE_DEPTH_CALIBRATE_HEADER}"
            "${XRFG_LUKE_COMPOSE_MOTION_HEADER}"
            "${XRFG_LUKE_AFW_COLOR_SCALE_HEADER}"
            "${XRFG_OSR_CLEAR_HEADER}"
            "${XRFG_OSR_SPLAT_HEADER}"
            "${XRFG_OSR_FILL_HEADER}"
            "${XRFG_OSR_FULL_CLEAR_HEADER}"
            "${XRFG_OSR_FULL_SPLAT_HEADER}"
            "${XRFG_OSR_FULL_SPLAT_HISTORY_HEADER}"
            "${XRFG_OSR_FULL_SPLAT_OFFSET_HEADER}"
            "${XRFG_OSR_FULL_RESOLVE_HEADER}"
            "${XRFG_OSR_FULL_INPAINT_HEADER}"
            "${XRFG_UEVR_OSR_INPUT_HEADER}"
            "${XRFG_UEVR_OSR_GUIDE_HEADER}"
            "${XRFG_VULKAN_D24_DECODE_HEADER}"
            "${XRFG_D3D11_DEPTH_UNPACK_HEADER}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${XRFG_GENERATED_SHADER_DIR}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeGameMotionMidpointPS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_GAME_MOTION_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_game_motion_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E PackFlowInput
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_PACK_INPUT_HEADER}" /Vn g_xrfg_pack_flow_input_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T vs_5_1 /E FullscreenTriangleVS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_FULLSCREEN_VERTEX_HEADER}" /Vn g_xrfg_fullscreen_vertex_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeMidpointPS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E ReprojectGeneratedPS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_REPROJECT_GENERATED_PIXEL_HEADER}" /Vn g_xrfg_reproject_generated_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E ReprojectGeneratedWithLateHudPS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_REPROJECT_LATE_HUD_PIXEL_HEADER}" /Vn g_xrfg_reproject_late_hud_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T vs_5_1 /E CinemaPanelVS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_FSR_CINEMA_VERTEX_HEADER}" /Vn g_xrfg_fsr_cinema_vertex_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/fsr_cinema_projection.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E CinemaPanelPS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_FSR_CINEMA_PIXEL_HEADER}" /Vn g_xrfg_fsr_cinema_pixel_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/fsr_cinema_projection.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E PackFlowInput
            /D XRFG_HYBRID_QUARTER_INPUT=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_PACK_INPUT_HEADER}" /Vn g_xrfg_hybrid_pack_flow_input_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /D XRFG_HYBRID_NO_FOVEATED_INSET=1 /D XRFG_HYBRID_NO_DEPTH_SEARCH=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /D XRFG_HYBRID_NO_FOVEATED_INSET=1 /D XRFG_HYBRID_DEPTH_ONLY=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_DEPTH_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_depth_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_FOVEATED_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_foveated_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E ClearDepthSplat
            /D XRFG_DEPTH_SPLAT=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_DEPTH_SPLAT_CLEAR_HEADER}" /Vn g_xrfg_depth_splat_clear_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E BuildDepthSplat
            /D XRFG_DEPTH_SPLAT=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_DEPTH_SPLAT_BUILD_HEADER}" /Vn g_xrfg_depth_splat_build_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E BuildStillMask
            /D XRFG_STILL_MASK=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_STILL_MASK_BUILD_HEADER}" /Vn g_xrfg_still_mask_build_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E DilateStillMask
            /D XRFG_STILL_MASK=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_STILL_MASK_DILATE_HEADER}" /Vn g_xrfg_still_mask_dilate_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E BuildStillMaskCoarse
            /D XRFG_STILL_MASK=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_STILL_MASK_COARSE_HEADER}" /Vn g_xrfg_still_mask_coarse_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E ReduceStillMaskGlobal
            /D XRFG_STILL_MASK=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_STILL_MASK_GLOBAL_HEADER}" /Vn g_xrfg_still_mask_global_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E CursorDetectCS
            /D XRFG_CURSOR_COMPUTE=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_CURSOR_FIX_DETECT_HEADER}" /Vn g_xrfg_cursor_fix_detect_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/cursor_fix.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E CursorBlobsCS
            /D XRFG_CURSOR_COMPUTE=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_CURSOR_FIX_BLOBS_HEADER}" /Vn g_xrfg_cursor_fix_blobs_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/cursor_fix.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E CursorMatchCS
            /D XRFG_CURSOR_COMPUTE=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_CURSOR_FIX_MATCH_HEADER}" /Vn g_xrfg_cursor_fix_match_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/cursor_fix.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T vs_5_1 /E CursorApplyVS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_CURSOR_FIX_APPLY_VS_HEADER}" /Vn g_xrfg_cursor_fix_apply_vs_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/cursor_fix.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E CursorApplyPS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_CURSOR_FIX_APPLY_PS_HEADER}" /Vn g_xrfg_cursor_fix_apply_ps_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/cursor_fix.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E ClearEyeOrder
            /D XRFG_EYE_ORDER=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_EYE_ORDER_CLEAR_HEADER}" /Vn g_xrfg_eye_order_clear_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E MeasureEyeOrder
            /D XRFG_EYE_ORDER=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_EYE_ORDER_MEASURE_HEADER}" /Vn g_xrfg_eye_order_measure_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridNvidiaMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /D XRFG_HYBRID_NO_FOVEATED_INSET=1 /D XRFG_HYBRID_NO_DEPTH_SEARCH=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_NVIDIA_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_nvidia_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridNvidiaMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /D XRFG_HYBRID_NO_FOVEATED_INSET=1 /D XRFG_HYBRID_DEPTH_ONLY=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_NVIDIA_DEPTH_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_nvidia_depth_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridNvidiaMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_NVIDIA_FOVEATED_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_nvidia_foveated_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridNvidiaBidirectionalMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /D XRFG_HYBRID_NO_FOVEATED_INSET=1 /D XRFG_HYBRID_NO_DEPTH_SEARCH=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_NVIDIA_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_nvidia_bidirectional_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridNvidiaBidirectionalMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /D XRFG_HYBRID_NO_FOVEATED_INSET=1 /D XRFG_HYBRID_DEPTH_ONLY=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_NVIDIA_BIDIRECTIONAL_DEPTH_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_nvidia_bidirectional_depth_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridNvidiaBidirectionalMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_NVIDIA_BIDIRECTIONAL_FOVEATED_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_nvidia_bidirectional_foveated_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridNvidiaFastMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /D XRFG_HYBRID_NO_FOVEATED_INSET=1 /D XRFG_HYBRID_NO_DEPTH_SEARCH=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_NVIDIA_FAST_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_nvidia_fast_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridNvidiaFastMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /D XRFG_HYBRID_NO_FOVEATED_INSET=1 /D XRFG_HYBRID_DEPTH_ONLY=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_NVIDIA_FAST_DEPTH_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_nvidia_fast_depth_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridNvidiaFastMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_NVIDIA_FAST_FOVEATED_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_nvidia_fast_foveated_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridNvidiaFastBidirectionalMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /D XRFG_HYBRID_NO_FOVEATED_INSET=1 /D XRFG_HYBRID_NO_DEPTH_SEARCH=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_NVIDIA_FAST_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridNvidiaFastBidirectionalMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /D XRFG_HYBRID_NO_FOVEATED_INSET=1 /D XRFG_HYBRID_DEPTH_ONLY=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_NVIDIA_FAST_BIDIRECTIONAL_DEPTH_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_nvidia_fast_bidirectional_depth_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeHybridNvidiaFastBidirectionalMidpointPS
            /D XRFG_HYBRID_EXPLAINED_SCORING=1 /D XRFG_HYBRID_MAX_SURFACE_SOLVES=1 /D XRFG_HYBRID_SINGLE_MOTION_LOAD=1 /D XRFG_HYBRID_RELAXED_AGREE=1 /D XRFG_HYBRID_FAST_AGREE=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_NVIDIA_FAST_BIDIRECTIONAL_FOVEATED_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_hybrid_nvidia_fast_bidirectional_foveated_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E PackNvidiaFlowInput
            /D XRFG_NVIDIA_LUMA_INPUT=1 /D XRFG_HYBRID_PACK_LINEAR=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_NVIDIA_LUMA_INPUT_HEADER}" /Vn g_xrfg_hybrid_nvidia_pack_luma_input_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E PackNvidiaFlowInput
            /D XRFG_HYBRID_PACK_LINEAR=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_HYBRID_NVIDIA_PACK_INPUT_HEADER}" /Vn g_xrfg_hybrid_nvidia_pack_flow_input_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E PackNvidiaFlowInput
            /D XRFG_NVIDIA_LUMA_INPUT=1 /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_NVIDIA_LUMA_INPUT_HEADER}" /Vn g_xrfg_nvidia_pack_luma_input_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E PackNvidiaFlowInput
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_NVIDIA_PACK_INPUT_HEADER}" /Vn g_xrfg_nvidia_pack_flow_input_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T vs_5_1 /E CinemaFlattenVS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_CINEMA_FLATTEN_VERTEX_HEADER}" /Vn g_xrfg_cinema_flatten_vertex_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/fsr_cinema_projection.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E CinemaFlattenPS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_CINEMA_FLATTEN_PIXEL_HEADER}" /Vn g_xrfg_cinema_flatten_pixel_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/fsr_cinema_projection.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeNvidiaMidpointPS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_NVIDIA_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_nvidia_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeNvidiaBidirectionalMidpointPS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_NVIDIA_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_nvidia_bidirectional_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeNvidiaFastMidpointPS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_NVIDIA_FAST_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_nvidia_fast_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ps_5_1 /E SynthesizeNvidiaFastBidirectionalMidpointPS
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_NVIDIA_FAST_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER}" /Vn g_xrfg_nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader
            "${XRFG_SYNTHESIS_SHADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E ConvertLukeDepth
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_LUKE_DEPTH_CONVERT_HEADER}" /Vn g_xrfg_luke_depth_convert_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/luke_depth_convert.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E CalibrateLukeDepth
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_LUKE_DEPTH_CALIBRATE_HEADER}" /Vn g_xrfg_luke_depth_calibrate_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/luke_depth_convert.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E DecodeDepth
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_VULKAN_D24_DECODE_HEADER}" /Vn g_xrfg_vulkan_d24_decode_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/ingress/vulkan_d24_decode.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E ScaleColor
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_LUKE_AFW_COLOR_SCALE_HEADER}" /Vn g_xrfg_luke_afw_color_scale_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/luke_afw_color_scale.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E ComposeLukeSameEyeMotion
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_LUKE_COMPOSE_MOTION_HEADER}" /Vn g_xrfg_luke_compose_motion_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/luke_compose_motion.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E OsrClearCoverage
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_OSR_CLEAR_HEADER}" /Vn g_xrfg_osr_clear_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_hole_fill.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E OsrSplatCoverage
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_OSR_SPLAT_HEADER}" /Vn g_xrfg_osr_splat_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_hole_fill.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E OsrFillHoles
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_OSR_FILL_HEADER}" /Vn g_xrfg_osr_fill_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_hole_fill.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E OsrFullClear
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_OSR_FULL_CLEAR_HEADER}" /Vn g_xrfg_osr_full_clear_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_full_warp.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E OsrFullSplat
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_OSR_FULL_SPLAT_HEADER}" /Vn g_xrfg_osr_full_splat_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_full_warp.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E OsrFullSplatHistory
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_OSR_FULL_SPLAT_HISTORY_HEADER}" /Vn g_xrfg_osr_full_splat_history_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_full_warp.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E OsrFullSplatOffset
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_OSR_FULL_SPLAT_OFFSET_HEADER}" /Vn g_xrfg_osr_full_splat_offset_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_full_warp.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E OsrFullResolve
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_OSR_FULL_RESOLVE_HEADER}" /Vn g_xrfg_osr_full_resolve_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_full_warp.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E OsrFullInpaint
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_OSR_FULL_INPAINT_HEADER}" /Vn g_xrfg_osr_full_inpaint_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_full_warp.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E UevrOsrInputs
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_UEVR_OSR_INPUT_HEADER}" /Vn g_xrfg_uevr_osr_input_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/uevr_osr_input.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E UevrOsrGuide
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_UEVR_OSR_GUIDE_HEADER}" /Vn g_xrfg_uevr_osr_guide_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/uevr_osr_guide.hlsl"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_0 /E UnpackDepth
            /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
            /Fh "${XRFG_D3D11_DEPTH_UNPACK_HEADER}" /Vn g_xrfg_d3d11_depth_unpack_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d11/d3d11_depth_unpack.hlsl"
        DEPENDS
            "${XRFG_SYNTHESIS_SHADER}"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/cursor_fix.hlsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/fsr_cinema_projection.hlsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/luke_depth_convert.hlsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/luke_compose_motion.hlsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_hole_fill.hlsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_full_warp.hlsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/motion_interval.hlsli"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/uevr_osr_input.hlsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/uevr_osr_guide.hlsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/ingress/vulkan_d24_decode.hlsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d11/d3d11_depth_unpack.hlsl"
        VERBATIM)

    add_library(xrfg_d3d12_history STATIC
        ${XRFG_X86_UNAVAILABLE_SOURCES}
        "${XRFG_GAME_MOTION_SYNTHESIZE_PIXEL_HEADER}"
        src/common/dlss_motion_vectors.cpp
        src/common/two_frame_capture.cpp
        src/common/fsr_frame_generation.cpp
        src/d3d11/d3d11_d3d12_interop.cpp
        src/d3d11/d3d11_bridge.cpp
        src/d3d11/d3d11_dlss_guides.cpp
        src/d3d11/d3d11_guide_transport.cpp
        src/vulkan/vulkan_session_bridge.cpp
        src/d3d11/d3d11_color_identity.cpp
        src/d3d12/d3d12_guide_composer.cpp
        src/d3d12/aer_motion_interval.cpp
        src/d3d12/d3d12_rife.cpp
        src/d3d12/rife_airframe_inproc.cpp
        src/d3d12/d3d12_history.cpp
        src/d3d12/d3d12_fsr_frame_generator.cpp
        ${XRFG_SYNTHESIS_SOURCE}
        src/d3d12/luke_afw.cpp
        src/d3d12/luke_color_origin.cpp
        src/d3d12/uevr_osr.cpp
        "${XRFG_PACK_INPUT_HEADER}"

        "${XRFG_HYBRID_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_HYBRID_DEPTH_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_HYBRID_FOVEATED_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_DEPTH_SPLAT_CLEAR_HEADER}"
        "${XRFG_DEPTH_SPLAT_BUILD_HEADER}"
        "${XRFG_STILL_MASK_BUILD_HEADER}"
        "${XRFG_STILL_MASK_DILATE_HEADER}"
        "${XRFG_STILL_MASK_COARSE_HEADER}"
        "${XRFG_STILL_MASK_GLOBAL_HEADER}"
        "${XRFG_CURSOR_FIX_DETECT_HEADER}"
        "${XRFG_CURSOR_FIX_BLOBS_HEADER}"
        "${XRFG_CURSOR_FIX_MATCH_HEADER}"
        "${XRFG_CURSOR_FIX_APPLY_VS_HEADER}"
        "${XRFG_CURSOR_FIX_APPLY_PS_HEADER}"
        "${XRFG_EYE_ORDER_CLEAR_HEADER}"
        "${XRFG_EYE_ORDER_MEASURE_HEADER}"
        "${XRFG_HYBRID_NVIDIA_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_HYBRID_NVIDIA_DEPTH_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_HYBRID_NVIDIA_FOVEATED_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_HYBRID_NVIDIA_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_HYBRID_NVIDIA_BIDIRECTIONAL_DEPTH_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_HYBRID_NVIDIA_BIDIRECTIONAL_FOVEATED_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_HYBRID_NVIDIA_FAST_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_HYBRID_NVIDIA_FAST_DEPTH_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_HYBRID_NVIDIA_FAST_FOVEATED_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_HYBRID_NVIDIA_FAST_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_HYBRID_NVIDIA_FAST_BIDIRECTIONAL_DEPTH_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_HYBRID_NVIDIA_FAST_BIDIRECTIONAL_FOVEATED_SYNTHESIZE_PIXEL_HEADER}"
            "${XRFG_HYBRID_PACK_INPUT_HEADER}"
        "${XRFG_HYBRID_NVIDIA_PACK_INPUT_HEADER}"
        "${XRFG_HYBRID_NVIDIA_LUMA_INPUT_HEADER}"
        "${XRFG_FULLSCREEN_VERTEX_HEADER}"
        "${XRFG_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_REPROJECT_GENERATED_PIXEL_HEADER}"
        "${XRFG_REPROJECT_LATE_HUD_PIXEL_HEADER}"
        "${XRFG_FSR_CINEMA_VERTEX_HEADER}"
        "${XRFG_FSR_CINEMA_PIXEL_HEADER}"
        "${XRFG_NVIDIA_PACK_INPUT_HEADER}"
        "${XRFG_NVIDIA_LUMA_INPUT_HEADER}"
        "${XRFG_NVIDIA_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_NVIDIA_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_NVIDIA_FAST_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_NVIDIA_FAST_BIDIRECTIONAL_SYNTHESIZE_PIXEL_HEADER}"
        "${XRFG_LUKE_DEPTH_CONVERT_HEADER}"
        "${XRFG_LUKE_DEPTH_CALIBRATE_HEADER}"
        "${XRFG_LUKE_COMPOSE_MOTION_HEADER}"
        "${XRFG_LUKE_AFW_COLOR_SCALE_HEADER}"
        "${XRFG_OSR_CLEAR_HEADER}"
        "${XRFG_OSR_SPLAT_HEADER}"
        "${XRFG_OSR_FILL_HEADER}"
        "${XRFG_OSR_FULL_CLEAR_HEADER}"
        "${XRFG_OSR_FULL_SPLAT_HEADER}"
        "${XRFG_OSR_FULL_SPLAT_HISTORY_HEADER}"
        "${XRFG_OSR_FULL_SPLAT_OFFSET_HEADER}"
        "${XRFG_OSR_FULL_RESOLVE_HEADER}"
        "${XRFG_OSR_FULL_INPAINT_HEADER}"
        "${XRFG_UEVR_OSR_INPUT_HEADER}"
        "${XRFG_UEVR_OSR_GUIDE_HEADER}"
        "${XRFG_VULKAN_D24_DECODE_HEADER}"
        "${XRFG_D3D11_DEPTH_UNPACK_HEADER}")
    set(XRFG_AER_INTERVAL_HEADER "${XRFG_GENERATED_SHADER_DIR}/aer_motion_interval_shader.hpp")
    add_custom_command(OUTPUT "${XRFG_AER_INTERVAL_HEADER}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E Classify /O3 /WX /Ges
            /Qstrip_debug /Qstrip_reflect /Fh "${XRFG_AER_INTERVAL_HEADER}" /Vn g_xrfg_aer_motion_interval_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/aer_motion_interval.hlsl"
        DEPENDS src/d3d12/aer_motion_interval.hlsl src/d3d12/motion_interval.hlsli VERBATIM)
    target_sources(xrfg_d3d12_history PRIVATE "${XRFG_AER_INTERVAL_HEADER}")
    foreach(stage decide compose)
        set(header "${XRFG_GENERATED_SHADER_DIR}/guide_composer_${stage}_shader.hpp")
        if(stage STREQUAL "decide")
            set(entry Decide)
        else()
            set(entry Compose)
        endif()
        add_custom_command(OUTPUT "${header}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${XRFG_GENERATED_SHADER_DIR}"
            COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E ${entry}
                /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect /Fh "${header}"
                /Vn g_xrfg_guide_composer_${stage}_shader "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/guide_composer.hlsl"
            DEPENDS src/d3d12/guide_composer.hlsl VERBATIM)
        target_sources(xrfg_d3d12_history PRIVATE "${header}")
    endforeach()
    include(FetchContent)
    set(SAFETYHOOK_FETCH_ZYDIS ON CACHE BOOL "" FORCE)
    FetchContent_Declare(ofxr_safetyhook
        GIT_REPOSITORY https://github.com/cursey/safetyhook.git
        GIT_TAG 8cad1a1d545dadfe2944377c35c9d3cb6218c9e2)
    FetchContent_MakeAvailable(ofxr_safetyhook)
    set(XRFG_DLSSG_RUNTIME "${XRFG_DLSS_SDK_ROOT}/lib/Windows_x86_64/rel/nvngx_dlssg.dll")
    if(NOT EXISTS "${XRFG_DLSS_SDK_ROOT}/include/nvsdk_ngx_helpers_dlssg.h" OR
       (NOT XRFG_X86 AND NOT EXISTS "${XRFG_DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib") OR
       (NOT XRFG_X86 AND NOT EXISTS "${XRFG_DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_d_dbg.lib") OR
       NOT EXISTS "${XRFG_DLSSG_RUNTIME}")
        message(FATAL_ERROR "XRFG_NATIVE_DLSSG requires a complete NVIDIA DLSS SDK at XRFG_DLSS_SDK_ROOT")
    endif()
    foreach(stage pack clear_splat splat_mv build_still_mask dilate_still_mask coarse_still_mask reduce_still_mask vertex unpack)
        set(header "${XRFG_GENERATED_SHADER_DIR}/rife_${stage}_shader.hpp")
        if(stage STREQUAL "pack")
            set(profile cs_5_1)
            set(entry pack)
        elseif(stage STREQUAL "clear_splat")
            set(profile cs_5_1)
            set(entry clearSplat)
        elseif(stage STREQUAL "splat_mv")
            set(profile cs_5_1)
            set(entry splatMv)
        elseif(stage STREQUAL "build_still_mask")
            set(profile cs_5_1)
            set(entry buildStillMask)
        elseif(stage STREQUAL "dilate_still_mask")
            set(profile cs_5_1)
            set(entry dilateStillMask)
        elseif(stage STREQUAL "coarse_still_mask")
            set(profile cs_5_1)
            set(entry buildStillMaskCoarse)
        elseif(stage STREQUAL "reduce_still_mask")
            set(profile cs_5_1)
            set(entry reduceStillMaskGlobal)
        elseif(stage STREQUAL "vertex")
            set(profile vs_5_1)
            set(entry vertex)
        else()
            set(profile ps_5_1)
            set(entry unpack)
        endif()
        set(rife_fxc_defines)
        if(profile STREQUAL "cs_5_1")
            set(rife_fxc_defines /D XRFG_RIFE_CS=1)
        endif()
        add_custom_command(OUTPUT "${header}"
            COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ${profile} /E ${entry}
                ${rife_fxc_defines}
                /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect /Fh "${header}"
                /Vn g_xrfg_rife_${stage}_shader "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/rife.hlsl"
            DEPENDS src/d3d12/rife.hlsl VERBATIM)
        target_sources(xrfg_d3d12_history PRIVATE "${header}")
    endforeach()
    foreach(stage pack seed vertex pixel)
        set(header "${XRFG_GENERATED_SHADER_DIR}/native_dlssg_${stage}_shader.hpp")
        if(stage STREQUAL "pack")
            set(profile cs_5_1)
            set(entry PackNativeDlssG)
        elseif(stage STREQUAL "seed")
            set(profile cs_5_1)
            set(entry SeedNativeDlssG)
        elseif(stage STREQUAL "vertex")
            set(profile vs_5_1)
            set(entry NativeDlssGVS)
        else()
            set(profile ps_5_1)
            set(entry NativeDlssGPS)
        endif()
        add_custom_command(OUTPUT "${header}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${XRFG_GENERATED_SHADER_DIR}"
            COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T ${profile} /E ${entry}
                /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect /Fh "${header}"
                /Vn g_xrfg_native_dlssg_${stage}_shader "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/native_dlssg.hlsl"
            DEPENDS src/d3d12/native_dlssg.hlsl VERBATIM)
        target_sources(xrfg_d3d12_history PRIVATE "${header}")
    endforeach()
    target_include_directories(xrfg_d3d12_history PUBLIC "${XRFG_DLSS_SDK_ROOT}/include")
    if(NOT XRFG_X86)
        target_link_libraries(xrfg_d3d12_history PUBLIC
            optimized "${XRFG_DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib"
            debug "${XRFG_DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_d_dbg.lib")
    endif()
    target_compile_definitions(xrfg_d3d12_history PUBLIC XRFG_NATIVE_DLSSG)
    target_sources(xrfg_d3d12_history PRIVATE src/d3d12/d3d12_native_dlssg.cpp)
    add_library(xrfg_dlssg_forwarder SHARED src/d3d12/dlssg_forwarder.cpp)
    target_compile_features(xrfg_dlssg_forwarder PRIVATE cxx_std_20)
    target_compile_definitions(xrfg_dlssg_forwarder PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_include_directories(xrfg_dlssg_forwarder PRIVATE "${XRFG_DLSS_SDK_ROOT}/include")
    set_target_properties(xrfg_dlssg_forwarder PROPERTIES OUTPUT_NAME "nvngx.dll_dlssg")
    add_custom_command(TARGET xrfg_dlssg_forwarder POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:xrfg_dlssg_forwarder>/ofxr"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:xrfg_dlssg_forwarder>"
            "$<TARGET_FILE_DIR:xrfg_dlssg_forwarder>/ofxr/nvngx.dll_dlssg.dll")
    add_dependencies(xrfg_d3d12_history xrfg_dlssg_forwarder)

    target_include_directories(xrfg_d3d12_history
        PUBLIC include
        PRIVATE
            "${XRFG_GENERATED_SHADER_DIR}"
            "${XRFG_FIDELITYFX_INCLUDE_DIR}"
            "${XRFG_FIDELITYFX_API_INCLUDE_DIR}"
            "${XRFG_NVIDIA_OPTICAL_FLOW_INCLUDE_DIR}")
    if(NOT EXISTS "${XRFG_VULKAN_INCLUDE_DIR}/vulkan/vk_layer.h")
        message(FATAL_ERROR "Provide the pinned Khronos Vulkan headers")
    endif()
    target_include_directories(xrfg_d3d12_history PUBLIC "${XRFG_VULKAN_INCLUDE_DIR}")
    if(NOT XRFG_X86)
    add_library(OFXR_vulkan_queue_layer SHARED src/vulkan_layer/vulkan_queue_layer.cpp)
    target_include_directories(OFXR_vulkan_queue_layer PRIVATE include "${XRFG_VULKAN_INCLUDE_DIR}")
    target_compile_features(OFXR_vulkan_queue_layer PRIVATE cxx_std_20)
    target_compile_definitions(OFXR_vulkan_queue_layer PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN VK_NO_PROTOTYPES)
    endif()
    if(XRFG_BUILD_TESTS)
        add_executable(xrfg_vulkan_queue_layer_tests tests/vulkan_queue_layer_tests.cpp)
        target_include_directories(xrfg_vulkan_queue_layer_tests PRIVATE include "${XRFG_VULKAN_INCLUDE_DIR}")
        target_compile_features(xrfg_vulkan_queue_layer_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_vulkan_queue_layer_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN VK_NO_PROTOTYPES)
        add_test(NAME xrfg_vulkan_queue_layer_tests COMMAND xrfg_vulkan_queue_layer_tests)
        add_executable(xrfg_vulkan_capture_suspended_tests tests/vulkan_capture_suspended_tests.cpp src/ingress/vulkan_native_ingress_disabled.cpp)
        target_include_directories(xrfg_vulkan_capture_suspended_tests PRIVATE include "${XRFG_VULKAN_INCLUDE_DIR}")
        target_compile_features(xrfg_vulkan_capture_suspended_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_vulkan_capture_suspended_tests PRIVATE VK_NO_PROTOTYPES NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_vulkan_capture_suspended_tests COMMAND xrfg_vulkan_capture_suspended_tests)
        add_executable(xrfg_vulkan_luke_camera_tests tests/vulkan_luke_camera_tests.cpp src/ingress/vulkan_command_stream.cpp)
        target_include_directories(xrfg_vulkan_luke_camera_tests PRIVATE include "${XRFG_VULKAN_INCLUDE_DIR}")
        target_compile_features(xrfg_vulkan_luke_camera_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_vulkan_luke_camera_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN VK_NO_PROTOTYPES XRFG_VULKAN_CAMERA_ENTRY_TESTS)
        target_link_libraries(xrfg_vulkan_luke_camera_tests PRIVATE safetyhook)
        add_test(NAME xrfg_vulkan_luke_camera COMMAND xrfg_vulkan_luke_camera_tests)

        set_tests_properties(xrfg_vulkan_queue_layer_tests PROPERTIES TIMEOUT 10)
    endif()
    if(MSVC AND TARGET OFXR_vulkan_queue_layer)
        target_compile_options(OFXR_vulkan_queue_layer PRIVATE /W4 /permissive- /EHsc)
    endif()
    target_compile_features(xrfg_d3d12_history PUBLIC cxx_std_20)
    target_compile_options(xrfg_d3d12_history PRIVATE "/FI${CMAKE_CURRENT_SOURCE_DIR}/ffx_private_symbols.h")
    target_link_libraries(xrfg_d3d12_history PUBLIC
        xrfg_core
        bcrypt
        d3d11
        d3dcompiler
        d3d12
        dxgi
        ${XRFG_FIDELITYFX_LIBRARIES})
    target_compile_definitions(xrfg_d3d12_history PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN)
    if(MSVC)
        target_compile_options(xrfg_d3d12_history PRIVATE
            /W4 /permissive- /EHsc)
    endif()

    add_library(xrfg_bridge_flight_logger STATIC
        src/layer/bridge_flight_logger.cpp
        src/layer/luke_counter_probe.cpp
        src/common/ram_timing.cpp
        include/xrfg/bridge_flight_logger.hpp)
    add_library(xrfg_frame_capture STATIC src/d3d11/frame_capture.cpp)
    target_include_directories(xrfg_frame_capture PUBLIC include)
    target_compile_features(xrfg_frame_capture PUBLIC cxx_std_20)
    target_compile_definitions(xrfg_frame_capture PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(xrfg_frame_capture PUBLIC d3d11 d3dcompiler user32)
    target_include_directories(xrfg_bridge_flight_logger PUBLIC include)
    add_library(xrfg_native_result STATIC src/d3d12/d3d12_native_result.cpp)
    target_include_directories(xrfg_native_result PUBLIC include)
    target_compile_features(xrfg_native_result PUBLIC cxx_std_20)
    target_compile_definitions(xrfg_native_result PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(xrfg_native_result PUBLIC xrfg_bridge_flight_logger d3d12)
    target_link_libraries(xrfg_d3d12_history PUBLIC xrfg_bridge_flight_logger xrfg_native_result)
    target_compile_features(xrfg_bridge_flight_logger PUBLIC cxx_std_20)
    target_compile_definitions(xrfg_bridge_flight_logger PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        XRFG_IMPLEMENTATION_VERSION=${PROJECT_VERSION_MINOR})
    if(MSVC)
        target_compile_options(xrfg_bridge_flight_logger PRIVATE
            /W4 /permissive- /EHsc)
    endif()

    add_library(xrfg_implicit_layer STATIC
        src/common/embedded_control.cpp
        src/common/implicit_layer.cpp
        include/xrfg/implicit_layer.hpp)
    target_include_directories(xrfg_implicit_layer PUBLIC include)
    target_compile_features(xrfg_implicit_layer PUBLIC cxx_std_20)
    target_compile_definitions(xrfg_implicit_layer PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        UNICODE
        _UNICODE)
    target_link_libraries(xrfg_implicit_layer PUBLIC advapi32)
    if(MSVC)
        target_compile_options(xrfg_implicit_layer PRIVATE
            /W4 /permissive- /EHsc)
    endif()

    add_library(xrfg_steamvr_delivery STATIC src/layer/steamvr_delivery.cpp src/layer/private_openxr_runtime.cpp)
    target_include_directories(xrfg_steamvr_delivery PUBLIC include PRIVATE "${XRFG_OPENVR_INCLUDE_DIR}")
    target_compile_features(xrfg_steamvr_delivery PUBLIC cxx_std_20)
    target_compile_definitions(xrfg_steamvr_delivery PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(xrfg_steamvr_delivery PUBLIC xrfg_bridge_flight_logger)
    target_include_directories(xrfg_steamvr_delivery PUBLIC "${XRFG_OPENXR_SDK_ROOT}/include")
    target_compile_definitions(xrfg_steamvr_delivery PUBLIC XR_USE_PLATFORM_WIN32 XR_USE_GRAPHICS_API_D3D11 XR_USE_GRAPHICS_API_D3D12 NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(xrfg_steamvr_delivery PUBLIC d3d11 d3d12 dxgi)
    if(XRFG_BUILD_TESTS)
        add_executable(xrfg_private_openxr_runtime_tests tests/private_openxr_runtime_tests.cpp)
        add_test(NAME xrfg_independent_startup_session COMMAND xrfg_private_openxr_runtime_tests independent-startup)
        set_tests_properties(xrfg_independent_startup_session PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        if(MSVC)
            target_compile_options(xrfg_steamvr_delivery PRIVATE /Zi)
            target_compile_options(xrfg_private_openxr_runtime_tests PRIVATE /Zi)
            target_link_options(xrfg_private_openxr_runtime_tests PRIVATE /DEBUG)
        endif()
        add_executable(xrfg_private_fg_capture_tests tests/private_fg_capture_tests.cpp)
        target_include_directories(xrfg_private_fg_capture_tests PRIVATE include "${XRFG_OPENXR_SDK_ROOT}/include")
        target_compile_definitions(xrfg_private_fg_capture_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_compile_features(xrfg_private_fg_capture_tests PRIVATE cxx_std_20)
        target_link_libraries(xrfg_private_fg_capture_tests PRIVATE xrfg_steamvr_delivery xrfg_d3d12_history)
        add_test(NAME xrfg_private_fg_capture COMMAND xrfg_private_fg_capture_tests)
        set_tests_properties(xrfg_private_fg_capture PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE)
        add_executable(xrfg_private_release_readiness_tests tests/private_release_readiness_tests.cpp)
        target_link_libraries(xrfg_private_release_readiness_tests PRIVATE xrfg_steamvr_delivery xrfg_d3d12_history)
        target_compile_features(xrfg_private_release_readiness_tests PRIVATE cxx_std_20)
        add_test(NAME xrfg_private_d11_release_readiness COMMAND xrfg_private_release_readiness_tests)
        set_tests_properties(xrfg_private_d11_release_readiness PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_paced COMMAND xrfg_private_openxr_runtime_tests independent-paced)
        add_test(NAME xrfg_private_independent_osr_content COMMAND xrfg_private_openxr_runtime_tests independent-osr-content)
        set_tests_properties(xrfg_private_independent_osr_content PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_expired_renewal COMMAND xrfg_private_openxr_runtime_tests independent-expired-renewal)
        set_tests_properties(xrfg_private_independent_expired_renewal PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_vdxr_window_extend COMMAND xrfg_private_openxr_runtime_tests independent-vdxr-window-extend)
        set_tests_properties(xrfg_private_independent_vdxr_window_extend PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_duplicate_prediction COMMAND xrfg_private_openxr_runtime_tests independent-duplicate-prediction)
        set_tests_properties(xrfg_private_independent_duplicate_prediction PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_steamvr_idle COMMAND xrfg_private_openxr_runtime_tests independent-steamvr-idle)
        set_tests_properties(xrfg_private_independent_steamvr_idle PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_superseded_expiry COMMAND xrfg_private_openxr_runtime_tests independent-superseded-expiry)
        set_tests_properties(xrfg_private_independent_superseded_expiry PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_d11_depth_swapchain COMMAND xrfg_private_openxr_runtime_tests independent-d11-depth-swapchain)
        set_tests_properties(xrfg_private_independent_d11_depth_swapchain PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_steamlink_serial COMMAND xrfg_private_openxr_runtime_tests independent-steamlink-serial)
        set_tests_properties(xrfg_private_independent_steamlink_serial PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_serial_pacing COMMAND xrfg_private_openxr_runtime_tests independent-serial-pacing)
        set_tests_properties(xrfg_private_independent_serial_pacing PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_phase2_gpu_handoff COMMAND xrfg_private_openxr_runtime_tests independent-phase2-gpu-handoff)
        set_tests_properties(xrfg_private_independent_phase2_gpu_handoff PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_phase3_runtime_polish COMMAND xrfg_private_openxr_runtime_tests independent-phase3-runtime-polish)
        set_tests_properties(xrfg_private_independent_phase3_runtime_polish PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_fast_wait_no_latch COMMAND xrfg_private_openxr_runtime_tests independent-fast-wait-no-latch)
        set_tests_properties(xrfg_private_independent_fast_wait_no_latch PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_steamframe_end_paced COMMAND xrfg_private_openxr_runtime_tests independent-steamframe-end-paced)
        set_tests_properties(xrfg_private_independent_steamframe_end_paced PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_v1350_pimax_and_grace COMMAND xrfg_private_openxr_runtime_tests independent-v1350-pimax-and-grace)
        set_tests_properties(xrfg_private_independent_v1350_pimax_and_grace PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_v1353_vdxr_grace COMMAND xrfg_private_openxr_runtime_tests independent-v1353-vdxr-blocking-grace)
        set_tests_properties(xrfg_private_independent_v1353_vdxr_grace PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_d11_pair_copies COMMAND xrfg_private_openxr_runtime_tests independent-d11-pair-copies)
        add_test(NAME xrfg_private_d11_binding_context_handoff COMMAND xrfg_private_openxr_runtime_tests d11-binding-context-handoff)
        add_test(NAME xrfg_private_d11_early_begin COMMAND xrfg_private_openxr_runtime_tests d11-early-begin)
        add_test(NAME xrfg_private_d11_copy_interruption COMMAND xrfg_private_openxr_runtime_tests d11-copy-interruption)
        set_tests_properties(xrfg_private_independent_d11_pair_copies xrfg_private_d11_binding_context_handoff
            xrfg_private_d11_early_begin PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        foreach(release_case release-tail completed-proof completed-control)
            add_test(NAME xrfg_private_independent_${release_case} COMMAND xrfg_private_openxr_runtime_tests independent-${release_case})
            set_tests_properties(xrfg_private_independent_${release_case} PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        endforeach()
        foreach(grid_case grid-d12 grid-d11 early-d12 early-d11)
            add_test(NAME xrfg_private_independent_${grid_case} COMMAND xrfg_private_openxr_runtime_tests independent-${grid_case})
            set_tests_properties(xrfg_private_independent_${grid_case} PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        endforeach()
        add_test(NAME xrfg_private_independent_late_guided_window COMMAND xrfg_private_openxr_runtime_tests independent-late-guided-window)
        add_test(NAME xrfg_private_independent_window_d12 COMMAND xrfg_private_openxr_runtime_tests independent-window-d12)
        add_test(NAME xrfg_private_independent_window_d11 COMMAND xrfg_private_openxr_runtime_tests independent-window-d11)
        set_tests_properties(xrfg_private_independent_window_d12 xrfg_private_independent_window_d11 PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_deadline_d12 COMMAND xrfg_private_openxr_runtime_tests independent-deadline-d12)
        add_test(NAME xrfg_private_independent_deadline_d11 COMMAND xrfg_private_openxr_runtime_tests independent-deadline-d11)
        set_tests_properties(xrfg_private_independent_deadline_d12 xrfg_private_independent_deadline_d11 PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_private_independent_paced PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent COMMAND xrfg_private_openxr_runtime_tests independent)
        add_test(NAME xrfg_private_independent_queued COMMAND xrfg_private_openxr_runtime_tests independent-queued)
        set_tests_properties(xrfg_private_independent xrfg_private_independent_queued PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_queued_publication COMMAND xrfg_private_openxr_runtime_tests queued-publication)
        set_tests_properties(xrfg_private_queued_publication PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_buffer_controls_gpu COMMAND xrfg_private_release_readiness_tests buffer)
        set_tests_properties(xrfg_private_buffer_controls_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        target_link_libraries(xrfg_private_openxr_runtime_tests PRIVATE xrfg_steamvr_delivery xrfg_d3d12_history)
        target_compile_features(xrfg_private_openxr_runtime_tests PRIVATE cxx_std_20)
        add_test(NAME xrfg_private_native_image_state_gpu COMMAND xrfg_private_openxr_runtime_tests native-image-state)
        set_tests_properties(xrfg_private_native_image_state_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_batch_accounting COMMAND xrfg_private_openxr_runtime_tests independent-batch-accounting)
        set_tests_properties(xrfg_independent_batch_accounting PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_openxr_runtime_gpu COMMAND xrfg_private_openxr_runtime_tests)
        add_test(NAME xrfg_private_optional_ui_retirement_gpu COMMAND xrfg_private_openxr_runtime_tests ui-destroy)
        set_tests_properties(xrfg_private_optional_ui_retirement_gpu PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
        add_test(NAME xrfg_private_optional_ui_creation_gpu COMMAND xrfg_private_openxr_runtime_tests ui-create)
        add_test(NAME xrfg_private_optional_ui_readiness_gpu COMMAND xrfg_private_openxr_runtime_tests ui-ready)
        add_test(NAME xrfg_independent_startup_learning COMMAND xrfg_private_openxr_runtime_tests startup-learning)
        add_test(NAME xrfg_independent_source_recovery_gpu COMMAND xrfg_private_openxr_runtime_tests source-recovery)
        set_tests_properties(xrfg_independent_source_recovery_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_generation_creation_gpu COMMAND xrfg_private_openxr_runtime_tests generation-create)
        add_test(NAME xrfg_vram_opt_runtime_gpu COMMAND xrfg_private_openxr_runtime_tests vram-opt)
        set_tests_properties(xrfg_vram_opt_runtime_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_vram_opt_direct_history_gpu COMMAND xrfg_d3d12_history_tests direct-history-no-current)
        set_tests_properties(xrfg_vram_opt_direct_history_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_vram_opt_rolling_rings COMMAND xrfg_private_runtime_layer_tests vram-opt-rolling-rings)
        set_tests_properties(xrfg_vram_opt_rolling_rings PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_async_generation COMMAND xrfg_private_runtime_layer_tests independent-async-generation)
        add_test(NAME xrfg_independent_panel_priority COMMAND xrfg_private_runtime_layer_tests independent-panel-priority)
        add_test(NAME xrfg_independent_required_ui_budget COMMAND xrfg_private_runtime_layer_tests independent-required-ui-budget)
        set_tests_properties(xrfg_independent_required_ui_budget PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_independent_budget_rearm COMMAND xrfg_private_runtime_layer_tests independent-budget-rearm-probe)
        set_tests_properties(xrfg_independent_panel_priority xrfg_independent_budget_rearm PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_independent_native_binding_handoff COMMAND xrfg_private_runtime_layer_tests independent-native-binding-handoff)
        set_tests_properties(xrfg_independent_native_binding_handoff PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_independent_async_generation PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_private_generation_creation_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_private_optional_ui_readiness_gpu xrfg_independent_startup_learning PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_private_optional_ui_creation_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_framework_bypass_gpu COMMAND xrfg_private_openxr_runtime_tests bypass)
        add_test(NAME xrfg_private_content_refusal_gpu COMMAND xrfg_private_openxr_runtime_tests content-refusal)
        add_test(NAME xrfg_private_framework_expired_clock_gpu COMMAND xrfg_private_openxr_runtime_tests bypass-expired)
        set_tests_properties(xrfg_private_framework_expired_clock_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_private_reclaim_policy COMMAND xrfg_private_runtime_layer_tests reclaim-policy)
        add_test(NAME xrfg_private_reclaim_sampling_gpu COMMAND xrfg_private_runtime_layer_tests reclaim-sampling)
        set_tests_properties(xrfg_private_reclaim_sampling_gpu PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
        foreach(reclaim_case IN ITEMS multi4-fidelity multi4-new fidelity new held-multi4-fidelity transport-multi4-fidelity transport-fidelity budget-multi4-fidelity budget-fidelity budget-multi4-new budget-new budget-multi3-fidelity budget-multi3-new)
            add_test(NAME xrfg_private_reclaim_${reclaim_case}_gpu COMMAND xrfg_private_runtime_layer_tests reclaim-${reclaim_case})
            set_tests_properties(xrfg_private_reclaim_${reclaim_case}_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        endforeach()
        foreach(late_provider IN ITEMS fidelity ref)
            add_test(NAME xrfg_private_late_shipping_${late_provider}_gpu COMMAND xrfg_private_runtime_layer_tests late-shipping-${late_provider})
            set_tests_properties(xrfg_private_late_shipping_${late_provider}_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        endforeach()
        foreach(late_case IN ITEMS worker-fidelity worker-reference worker-rife presenter cancel presenter-stop independent-worker independent-cancel)
            add_test(NAME xrfg_private_late2x_${late_case}_gpu COMMAND xrfg_private_runtime_layer_tests late-2x-${late_case})
            set_tests_properties(xrfg_private_late2x_${late_case}_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        endforeach()
        foreach(probe_case IN ITEMS prime-fidelity pair-fidelity prime-new pair-new)
            add_test(NAME xrfg_private_binding_${probe_case}_gpu COMMAND xrfg_private_runtime_layer_tests binding-probe-${probe_case})
            set_tests_properties(xrfg_private_binding_${probe_case}_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        endforeach()
        add_test(NAME xrfg_invalid_live_new_gpu COMMAND xrfg_private_runtime_layer_tests invalid-live-new)
        add_test(NAME xrfg_invalid_live_fidelity_gpu COMMAND xrfg_private_runtime_layer_tests invalid-live-fidelity)
        set_tests_properties(xrfg_invalid_live_new_gpu xrfg_invalid_live_fidelity_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_invalid_private_rect_gpu COMMAND xrfg_private_runtime_layer_tests invalid-private-rect)
        add_test(NAME xrfg_private_depth_trim_gpu COMMAND xrfg_private_runtime_layer_tests private-depth-trim)
        set_tests_properties(xrfg_invalid_private_rect_gpu xrfg_private_depth_trim_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_private_begin_renewal_gpu COMMAND xrfg_private_openxr_runtime_tests begin-renewal)
        set_tests_properties(xrfg_private_begin_renewal_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        add_test(NAME xrfg_private_stalled_renewal_gpu COMMAND xrfg_private_openxr_runtime_tests stalled-renewal)
        add_test(NAME xrfg_private_stalled_renewal_native_gpu COMMAND xrfg_private_openxr_runtime_tests stalled-renewal-native)
        set_tests_properties(xrfg_private_stalled_renewal_gpu xrfg_private_stalled_renewal_native_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        set_tests_properties(xrfg_private_framework_bypass_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_private_native_timing_gpu COMMAND xrfg_private_openxr_runtime_tests metrics)
        add_test(NAME xrfg_rife_handoff_matrix_gpu COMMAND xrfg_private_openxr_runtime_tests rife-handoff)
        add_test(NAME xrfg_rife_aer_handoff_gpu COMMAND xrfg_private_openxr_runtime_tests rife-aer-handoff)
        set_tests_properties(xrfg_rife_aer_handoff_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_rife_handoff_matrix_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_private_native_timing_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_private_publication_pool_gpu COMMAND xrfg_private_openxr_runtime_tests pool)
        set_tests_properties(xrfg_private_publication_pool_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_private_vram_pool_gpu COMMAND xrfg_private_openxr_runtime_tests vram)
        set_tests_properties(xrfg_private_vram_pool_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
        add_test(NAME xrfg_private_vram_pool_hdr_gpu COMMAND xrfg_private_openxr_runtime_tests vram-hdr)
        set_tests_properties(xrfg_private_vram_pool_hdr_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        add_test(NAME xrfg_private_owned_d11_output_alias COMMAND xrfg_private_openxr_runtime_tests owned-d11-alias)
        set_tests_properties(xrfg_private_owned_d11_output_alias PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_owned_completed COMMAND xrfg_private_openxr_runtime_tests owned-completed)
        set_tests_properties(xrfg_private_owned_completed PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_owned_d11_output_gpu COMMAND xrfg_private_openxr_runtime_tests owned-d11)
        set_tests_properties(xrfg_private_owned_d11_output_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        # This aggregate includes all ownership/clock cases plus D11/D12 single-source reuse.
        # Individual progress/cadence limits remain in the assertions.
        set_tests_properties(xrfg_private_openxr_runtime_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    endif()

    add_library(xrfg_fps_overlay STATIC src/layer/openxr_fps_overlay.cpp)
    target_include_directories(xrfg_fps_overlay PUBLIC include "${XRFG_OPENXR_SDK_ROOT}/include")
    target_compile_features(xrfg_fps_overlay PUBLIC cxx_std_20)
    target_compile_definitions(xrfg_fps_overlay PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN
        XR_USE_GRAPHICS_API_D3D11 XR_USE_GRAPHICS_API_D3D12 XR_USE_PLATFORM_WIN32)
    target_link_libraries(xrfg_fps_overlay PUBLIC xrfg_native_result xrfg_core xrfg_steamvr_delivery xrfg_d3d12_history d3d11 d3d12 dxgi)
    if(MSVC)
        target_compile_options(xrfg_fps_overlay PRIVATE /W4 /permissive- /EHsc)
    endif()
    if(XRFG_BUILD_TESTS)
        add_executable(xrfg_openxr_elliott_meter_tests tests/openxr_elliott_meter_tests.cpp)
        target_link_libraries(xrfg_openxr_elliott_meter_tests PRIVATE xrfg_fps_overlay xrfg_implicit_layer xrfg_d3d12_history)
        add_test(NAME xrfg_openxr_elliott_meter_d3d12 COMMAND xrfg_openxr_elliott_meter_tests)
        add_test(NAME xrfg_openxr_elliott_meter_d3d11 COMMAND xrfg_openxr_elliott_meter_tests d3d11)
        add_executable(xrfg_openxr_fps_overlay_tests tests/openxr_fps_overlay_tests.cpp)
        target_link_libraries(xrfg_openxr_fps_overlay_tests PRIVATE xrfg_fps_overlay)
        add_test(NAME xrfg_openxr_fps_overlay_d3d12 COMMAND xrfg_openxr_fps_overlay_tests)
        add_test(NAME xrfg_openxr_fps_overlay_d3d11 COMMAND xrfg_openxr_fps_overlay_tests d3d11)
        add_test(NAME xrfg_openxr_ui_small_limit_d3d12 COMMAND xrfg_openxr_fps_overlay_tests d3d12 limited)
        add_test(NAME xrfg_openxr_ui_small_limit_d3d11 COMMAND xrfg_openxr_fps_overlay_tests d3d11 limited)
        add_executable(xrfg_overlay_resource_lifetime_tests tests/overlay_resource_lifetime_tests.cpp)
        target_link_libraries(xrfg_overlay_resource_lifetime_tests PRIVATE xrfg_fps_overlay xrfg_autonomous_ui)
        add_test(NAME xrfg_overlay_resource_lifetime_d3d12 COMMAND xrfg_overlay_resource_lifetime_tests)
        add_test(NAME xrfg_overlay_resource_lifetime_d3d11 COMMAND xrfg_overlay_resource_lifetime_tests d3d11)
    endif()

    add_library(XR_APILAYER_XRFrameBridge_diagnostic ${XRFG_LAYER_KIND}
        ${XRFG_LAYER_SOURCE})
    # The 32-bit layer bridges D3D11 alone: no Vulkan capture (0.2 V576).
    if(XRFG_X86)
        set(XRFG_VULKAN_INGRESS_SOURCE src/ingress/vulkan_native_ingress_disabled.cpp)
    else()
        set(XRFG_VULKAN_INGRESS_SOURCE src/ingress/vulkan_native_ingress.cpp)
    endif()
    target_sources(XR_APILAYER_XRFrameBridge_diagnostic PRIVATE src/layer/ngx_guide_capture.cpp src/layer/reshade_dxgi_compat.cpp src/layer/provider_api.cpp src/ingress/native_ingress.cpp src/ingress/luke_detection.cpp src/ingress/streamline_camera.cpp src/ingress/d3d11_native_ingress.cpp ${XRFG_VULKAN_INGRESS_SOURCE} src/ingress/vulkan_command_stream.cpp src/ingress/vulkan_guide_ingress.cpp)
    target_link_libraries(XR_APILAYER_XRFrameBridge_diagnostic PRIVATE safetyhook version bcrypt)
    if(TARGET xrfg_vulkan_capture_suspended_tests)
        add_dependencies(xrfg_vulkan_capture_suspended_tests XR_APILAYER_XRFrameBridge_diagnostic)
        set_tests_properties(xrfg_vulkan_capture_suspended_tests PROPERTIES
            PASS_REGULAR_EXPRESSION "Shipping Vulkan capture stays suspended")
        add_test(NAME xrfg_shipping_vulkan_scope COMMAND xrfg_vulkan_capture_suspended_tests "$<TARGET_FILE:XR_APILAYER_XRFrameBridge_diagnostic>")
        foreach(game DOOMTheDarkAges TheGreatCircle RDR2)
            add_test(NAME xrfg_shipping_luke_bootstrap_${game} COMMAND "${CMAKE_COMMAND}"
                "-DTEST_EXE=$<TARGET_FILE:xrfg_vulkan_capture_suspended_tests>"
                "-DLAYER_DLL=$<TARGET_FILE:XR_APILAYER_XRFrameBridge_diagnostic>"
                "-DLUKE_FIXTURE=$<TARGET_FILE:xrfg_luke_runtime_fixture>" -DMODE=selected
                "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/shipping-luke-${game}"
                "-DGAME_EXE=${game}.exe"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_vulkan_shipping.cmake")
            set_tests_properties(xrfg_shipping_luke_bootstrap_${game} PROPERTIES TIMEOUT 25)
        endforeach()
        add_test(NAME xrfg_shipping_flat_doom_scope COMMAND "${CMAKE_COMMAND}"
            "-DTEST_EXE=$<TARGET_FILE:xrfg_vulkan_capture_suspended_tests>"
            "-DLAYER_DLL=$<TARGET_FILE:XR_APILAYER_XRFrameBridge_diagnostic>"
            "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/shipping-flat-doom"
            -DGAME_EXE=DOOMTheDarkAges.exe -DMODE=flat
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_vulkan_shipping.cmake")
        add_test(NAME xrfg_shipping_flat_rdr2_scope COMMAND "${CMAKE_COMMAND}"
            "-DTEST_EXE=$<TARGET_FILE:xrfg_vulkan_capture_suspended_tests>"
            "-DLAYER_DLL=$<TARGET_FILE:XR_APILAYER_XRFrameBridge_diagnostic>"
            "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/shipping-flat-rdr2"
            -DGAME_EXE=RDR2.exe -DMODE=flat
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_vulkan_shipping.cmake")
        set_tests_properties(xrfg_shipping_flat_rdr2_scope PROPERTIES TIMEOUT 25)
    endif()
    target_include_directories(XR_APILAYER_XRFrameBridge_diagnostic PRIVATE "${XRFG_DLSS_SDK_ROOT}/include" "${XRFG_DEPENDENCY_ROOT}/Streamline")
    target_include_directories(XR_APILAYER_XRFrameBridge_diagnostic PRIVATE
        include
        "${XRFG_GENERATED_SHADER_DIR}"
        "${XRFG_OPENXR_SDK_ROOT}/include")
    target_link_libraries(XR_APILAYER_XRFrameBridge_diagnostic PRIVATE
        xrfg_core
        xrfg_d3d12_history
        xrfg_bridge_flight_logger
        xrfg_fps_overlay
        xrfg_implicit_layer
        psapi xrfg_frame_capture)
    target_compile_features(XR_APILAYER_XRFrameBridge_diagnostic PRIVATE cxx_std_20)
    target_compile_definitions(XR_APILAYER_XRFrameBridge_diagnostic PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        XR_USE_GRAPHICS_API_D3D11
        XR_USE_GRAPHICS_API_D3D12
        XR_USE_PLATFORM_WIN32)
    if(MSVC)
        target_compile_options(XR_APILAYER_XRFrameBridge_diagnostic PRIVATE
            /W4 /permissive- /EHsc)
    endif()

    add_custom_command(TARGET XR_APILAYER_XRFrameBridge_diagnostic POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/layer/ofxr_bridge.ini"
            "$<TARGET_FILE_DIR:XR_APILAYER_XRFrameBridge_diagnostic>/ofxr_bridge.ini")

    if(XRFG_BUILD_STANDALONE)
        add_library(xrfg_standalone_core STATIC
            src/tray/standalone_launcher.cpp
            src/common/ram_timing.cpp
            include/xrfg/standalone_launcher.hpp)
        if(XRFG_BUILD_TESTS)
            add_test(NAME xrfg_crash_debug_config COMMAND powershell -NoProfile -ExecutionPolicy Bypass
                -File "${CMAKE_CURRENT_SOURCE_DIR}/tests/crash_debug_config_tests.ps1"
                -Helper "${CMAKE_CURRENT_SOURCE_DIR}/scripts/Set-CrashDebug.ps1")
            set_tests_properties(xrfg_crash_debug_config PROPERTIES TIMEOUT 20)
        endif()
        target_include_directories(xrfg_standalone_core PUBLIC include)
        target_compile_features(xrfg_standalone_core PUBLIC cxx_std_20)
        target_link_libraries(xrfg_standalone_core PUBLIC xrfg_implicit_layer xrfg_core)
        target_compile_definitions(xrfg_standalone_core PRIVATE
            NOMINMAX
            WIN32_LEAN_AND_MEAN
            UNICODE
            _UNICODE)
        if(MSVC)
            target_compile_options(xrfg_standalone_core PRIVATE
                /W4 /permissive- /EHsc)
        endif()

        enable_language(RC)
        add_executable(OFXRBridgeTray WIN32
            src/tray/main.cpp
            src/tray/resources.rc)
        add_custom_command(TARGET OFXRBridgeTray POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:OFXRBridgeTray>/scripts"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/scripts/Set-CrashDebug.ps1"
                "$<TARGET_FILE_DIR:OFXRBridgeTray>/scripts/Set-CrashDebug.ps1")
        target_link_libraries(OFXRBridgeTray PRIVATE
            xrfg_standalone_core
            comctl32
            gdi32
            ole32
            shell32
            user32)
        target_compile_features(OFXRBridgeTray PRIVATE cxx_std_20)
        target_compile_definitions(OFXRBridgeTray PRIVATE
            XRFG_IMPLEMENTATION_VERSION=${PROJECT_VERSION_MINOR}
            NOMINMAX
            WIN32_LEAN_AND_MEAN
            UNICODE
            _UNICODE)
        if(MSVC)
            target_compile_options(OFXRBridgeTray PRIVATE
                /W4 /permissive- /EHsc)
        endif()
        add_dependencies(OFXRBridgeTray
            XR_APILAYER_XRFrameBridge_diagnostic)
        add_custom_command(TARGET OFXRBridgeTray POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E make_directory
                "$<TARGET_FILE_DIR:OFXRBridgeTray>/ofxr"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "$<TARGET_FILE:XR_APILAYER_XRFrameBridge_diagnostic>"
                "$<TARGET_FILE_DIR:OFXRBridgeTray>/ofxr/XR_APILAYER_XRFrameBridge_diagnostic.dll"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "$<TARGET_FILE_DIR:XR_APILAYER_XRFrameBridge_diagnostic>/ofxr_bridge.ini"
                "$<TARGET_FILE_DIR:OFXRBridgeTray>/ofxr/ofxr_bridge.ini")

        if(XRFG_BUILD_TESTS)
            add_executable(xrfg_rife_runtime_locator_tests tests/rife_runtime_locator_tests.cpp)
            target_include_directories(xrfg_rife_runtime_locator_tests PRIVATE include)
            target_compile_features(xrfg_rife_runtime_locator_tests PRIVATE cxx_std_20)
            add_test(NAME xrfg_rife_runtime_locator_tests COMMAND xrfg_rife_runtime_locator_tests)
            add_executable(xrfg_standalone_launcher_tests
                tests/standalone_launcher_tests.cpp)
            target_link_libraries(xrfg_standalone_launcher_tests PRIVATE
                xrfg_standalone_core)
            target_compile_features(xrfg_standalone_launcher_tests PRIVATE
                cxx_std_20)
            if(MSVC)
                target_compile_options(xrfg_standalone_launcher_tests PRIVATE
                    /W4 /permissive- /EHsc)
                target_compile_definitions(xrfg_standalone_launcher_tests PRIVATE
                    NOMINMAX
                    WIN32_LEAN_AND_MEAN
                    UNICODE
                    _UNICODE)
            endif()
            add_test(NAME xrfg_standalone_launcher_tests
                COMMAND xrfg_standalone_launcher_tests)
            add_test(NAME xrfg_status_json_tests COMMAND xrfg_standalone_launcher_tests status-json)
            add_executable(xrfg_benchmark_log_tests tests/benchmark_log_tests.cpp)
            target_link_libraries(xrfg_benchmark_log_tests PRIVATE xrfg_autonomous_control xrfg_bridge_flight_logger)
            target_compile_features(xrfg_benchmark_log_tests PRIVATE cxx_std_20)
            add_test(NAME xrfg_benchmark_log_tests COMMAND xrfg_benchmark_log_tests)
            add_executable(xrfg_tray_lifecycle_tests tests/tray_lifecycle_tests.cpp src/tray/resources.rc)
            target_link_libraries(xrfg_tray_lifecycle_tests PRIVATE
                xrfg_standalone_core comctl32 ole32 shell32 user32)
            target_compile_definitions(xrfg_tray_lifecycle_tests PRIVATE
                XRFG_IMPLEMENTATION_VERSION=${PROJECT_VERSION_MINOR}
                NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
            if(MSVC)
                target_compile_options(xrfg_tray_lifecycle_tests PRIVATE /W4 /permissive- /EHsc)
            endif()
            add_test(NAME xrfg_tray_lifecycle_tests COMMAND xrfg_tray_lifecycle_tests)
            add_test(NAME xrfg_configure_keybinds COMMAND xrfg_tray_lifecycle_tests keybinds)
        endif()
    endif()

    if(XRFG_BUILD_TESTS)
        add_executable(xrfg_bridge_flight_logger_tests
            tests/bridge_flight_logger_tests.cpp)
        target_link_libraries(xrfg_bridge_flight_logger_tests PRIVATE
            xrfg_bridge_flight_logger)
        target_compile_features(xrfg_bridge_flight_logger_tests PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(xrfg_bridge_flight_logger_tests PRIVATE
                /W4 /permissive- /EHsc)
            target_compile_definitions(xrfg_bridge_flight_logger_tests PRIVATE
                NOMINMAX
                WIN32_LEAN_AND_MEAN)
        endif()
        add_test(NAME xrfg_bridge_flight_logger_tests
                COMMAND xrfg_bridge_flight_logger_tests)
        add_executable(xrfg_ram_timing_tests tests/ram_timing_tests.cpp)
        target_link_libraries(xrfg_ram_timing_tests PRIVATE xrfg_bridge_flight_logger)
        target_compile_features(xrfg_ram_timing_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_ram_timing_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_ram_timing_tests COMMAND xrfg_ram_timing_tests)
        add_test(NAME xrfg_ram_timing_disabled COMMAND xrfg_ram_timing_tests disabled)
        set_tests_properties(xrfg_ram_timing_tests PROPERTIES TIMEOUT 30)

        add_executable(xrfg_frame_capture_tests tests/frame_capture_tests.cpp)
        target_link_libraries(xrfg_frame_capture_tests PRIVATE xrfg_frame_capture)
        target_compile_definitions(xrfg_frame_capture_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_frame_capture_tests COMMAND xrfg_frame_capture_tests)
        set_tests_properties(xrfg_frame_capture_tests PROPERTIES TIMEOUT 30)
        add_executable(xrfg_frame_capture_ring_tests tests/frame_capture_ring_tests.cpp)
        target_link_libraries(xrfg_frame_capture_ring_tests PRIVATE xrfg_frame_capture)
        target_compile_definitions(xrfg_frame_capture_ring_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_frame_capture_ring_tests COMMAND xrfg_frame_capture_ring_tests)
        set_tests_properties(xrfg_frame_capture_ring_tests PROPERTIES TIMEOUT 30)

        add_executable(xrfg_three_slot_director_tests
            tests/three_slot_director_tests.cpp
            src/common/embedded_control.cpp)
        add_executable(xrfg_d3d11_bridge_tests tests/d3d11_bridge_tests.cpp)
        target_link_libraries(xrfg_d3d11_bridge_tests PRIVATE xrfg_d3d12_history)
        target_compile_definitions(xrfg_d3d11_bridge_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_d3d11_bridge_tests COMMAND xrfg_d3d11_bridge_tests)
        set_tests_properties(xrfg_d3d11_bridge_tests PROPERTIES SKIP_RETURN_CODE 77)
        add_test(NAME xrfg_release_bound_guides COMMAND xrfg_d3d12_history_tests release-bound-guides)
        add_test(NAME xrfg_aligned_packed_guides COMMAND xrfg_d3d12_history_tests aligned-packed-guides)
        add_test(NAME xrfg_pimax_ready_queue COMMAND xrfg_private_runtime_layer_tests pimax-ready-queue)
        set_tests_properties(xrfg_pimax_ready_queue PROPERTIES TIMEOUT 30)
        set_tests_properties(xrfg_aligned_packed_guides PROPERTIES TIMEOUT 45)
        set_tests_properties(xrfg_release_bound_guides PROPERTIES TIMEOUT 30)
        add_test(NAME xrfg_quarantine_history_recovery COMMAND xrfg_three_slot_director_tests quarantine-history-recovery)
        set_tests_properties(xrfg_quarantine_history_recovery PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_rife_layer_multiframe COMMAND xrfg_three_slot_director_tests rife-layer-multi)
        add_test(NAME xrfg_elliott_controller_layer COMMAND xrfg_three_slot_director_tests elliott-controller)
        add_test(NAME xrfg_v474_policy_lifecycle COMMAND xrfg_three_slot_director_tests v474-policy)
        add_test(NAME xrfg_v474_d3d11_bridge COMMAND xrfg_three_slot_director_tests v474-bridge)
        add_test(NAME xrfg_vulkan_deferred_release COMMAND xrfg_three_slot_director_tests vulkan-deferred-release)
        add_test(NAME xrfg_d3d12_reshade_deferred_release COMMAND xrfg_three_slot_director_tests d3d12-reshade-deferred-release)
        add_test(NAME xrfg_v474_history_wait COMMAND xrfg_d3d12_history_tests v474-wait)
        add_test(NAME xrfg_v474_vd_restore COMMAND xrfg_three_slot_director_tests v474-vd)
        set_tests_properties(xrfg_v474_vd_restore PROPERTIES TIMEOUT 30)
        set_tests_properties(xrfg_v474_policy_lifecycle xrfg_v474_d3d11_bridge xrfg_v474_history_wait xrfg_vulkan_deferred_release xrfg_d3d12_reshade_deferred_release PROPERTIES TIMEOUT 30)
        add_test(NAME xrfg_interface_cycle_layer COMMAND xrfg_three_slot_director_tests cycle-metrics)
        set_tests_properties(xrfg_interface_cycle_layer PROPERTIES TIMEOUT 30)
        add_test(NAME xrfg_fsr_release_identity COMMAND xrfg_three_slot_director_tests fsr-release-identity)
        set_tests_properties(xrfg_fsr_release_identity PROPERTIES TIMEOUT 30)
        add_test(NAME xrfg_msfs_vr_reentry_eye_order COMMAND xrfg_three_slot_director_tests msfs-vr-reentry-eye-order)
        set_tests_properties(xrfg_msfs_vr_reentry_eye_order PROPERTIES TIMEOUT 30)

        add_executable(xrfg_d3d11_dlss_guides_tests tests/d3d11_dlss_guides_tests.cpp)
        add_executable(xrfg_daysgone_camera_tests tests/daysgone_camera_tests.cpp)
        target_include_directories(xrfg_daysgone_camera_tests PRIVATE include)
        target_compile_features(xrfg_daysgone_camera_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_daysgone_camera_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_daysgone_exact_camera COMMAND xrfg_daysgone_camera_tests)
        add_executable(xrfg_daysgone_render_metadata_tests tests/daysgone_render_metadata_tests.cpp)
        target_include_directories(xrfg_daysgone_render_metadata_tests PRIVATE include)
        target_compile_features(xrfg_daysgone_render_metadata_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_daysgone_render_metadata_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_daysgone_render_metadata COMMAND xrfg_daysgone_render_metadata_tests)
        add_library(xrfg_daysgone_source_fixture SHARED tests/daysgone_source_fixture.cpp)
        set_target_properties(xrfg_daysgone_source_fixture PROPERTIES OUTPUT_NAME DaysGoneDLSS SUFFIX .addon64
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/daysgone-source-fixture")
        add_executable(xrfg_daysgone_native_source_tests tests/daysgone_native_source_tests.cpp)
        target_include_directories(xrfg_daysgone_native_source_tests PRIVATE include)
        target_compile_features(xrfg_daysgone_native_source_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_daysgone_native_source_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(xrfg_daysgone_native_source_tests PRIVATE safetyhook)
        add_dependencies(xrfg_daysgone_native_source_tests xrfg_daysgone_source_fixture)
        add_test(NAME xrfg_daysgone_native_camera_source COMMAND xrfg_daysgone_native_source_tests "$<TARGET_FILE:xrfg_daysgone_source_fixture>")
        target_link_libraries(xrfg_d3d11_dlss_guides_tests PRIVATE xrfg_d3d12_history)
        target_compile_definitions(xrfg_d3d11_dlss_guides_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_d3d11_dlss_guides_tests COMMAND xrfg_d3d11_dlss_guides_tests)
        set_tests_properties(xrfg_d3d11_dlss_guides_tests PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
        add_executable(xrfg_d3d11_color_identity_tests tests/d3d11_color_identity_tests.cpp)
        add_executable(xrfg_flow_input_encoding_tests tests/flow_input_encoding_tests.cpp)
        target_include_directories(xrfg_flow_input_encoding_tests PRIVATE
            include "${XRFG_GENERATED_SHADER_DIR}")
        target_compile_features(xrfg_flow_input_encoding_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_flow_input_encoding_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(xrfg_flow_input_encoding_tests PRIVATE d3d12 dxgi)
        add_dependencies(xrfg_flow_input_encoding_tests xrfg_d3d12_history)
        add_test(NAME xrfg_flow_input_encoding COMMAND xrfg_flow_input_encoding_tests)
        set_tests_properties(xrfg_flow_input_encoding PROPERTIES TIMEOUT 30)
        add_executable(xrfg_luke_color_origin_tests tests/luke_color_origin_tests.cpp src/d3d12/luke_color_origin.cpp)
        add_executable(xrfg_luke_origin_dark_marker_tests tests/luke_origin_dark_marker_tests.cpp)
        target_include_directories(xrfg_luke_origin_dark_marker_tests PRIVATE include)
        target_compile_features(xrfg_luke_origin_dark_marker_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_luke_origin_dark_marker_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_luke_origin_dark_marker COMMAND xrfg_luke_origin_dark_marker_tests)
        set_tests_properties(xrfg_luke_origin_dark_marker PROPERTIES TIMEOUT 15)
        add_executable(xrfg_luke_origin_brightness_tests tests/luke_origin_brightness_tests.cpp)
        target_include_directories(xrfg_luke_origin_brightness_tests PRIVATE include)
        target_compile_features(xrfg_luke_origin_brightness_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_luke_origin_brightness_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_luke_origin_brightness COMMAND xrfg_luke_origin_brightness_tests)
        set_tests_properties(xrfg_luke_origin_brightness PROPERTIES TIMEOUT 15)
        add_executable(xrfg_luke_origin_equivalence_tests tests/luke_origin_equivalence_tests.cpp)
        target_include_directories(xrfg_luke_origin_equivalence_tests PRIVATE include)
        target_compile_features(xrfg_luke_origin_equivalence_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_luke_origin_equivalence_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_luke_origin_equivalence COMMAND xrfg_luke_origin_equivalence_tests)
        set_tests_properties(xrfg_luke_origin_equivalence PROPERTIES TIMEOUT 25)
        target_include_directories(xrfg_luke_color_origin_tests PRIVATE include)
        target_compile_features(xrfg_luke_color_origin_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_luke_color_origin_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(xrfg_luke_color_origin_tests PRIVATE d3d12 dxgi xrfg_bridge_flight_logger)
        add_test(NAME xrfg_luke_color_origin COMMAND xrfg_luke_color_origin_tests)
        add_test(NAME xrfg_luke_origin_recovery COMMAND xrfg_luke_color_origin_tests recovery)
        set_tests_properties(xrfg_luke_origin_recovery PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_doom_hdr_origin COMMAND ${CMAKE_COMMAND}
            "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_color_origin_tests>"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/doom-hdr-origin"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_doom_hdr_origin_test.cmake")
        set_tests_properties(xrfg_doom_hdr_origin PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_rdr2_hdr_origin COMMAND ${CMAKE_COMMAND}
            "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_color_origin_tests>"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/rdr2-hdr-origin"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_rdr2_hdr_origin_test.cmake")
        set_tests_properties(xrfg_rdr2_hdr_origin PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)

        set_tests_properties(xrfg_luke_color_origin PROPERTIES TIMEOUT 30)
        add_test(NAME xrfg_outlaws_protected_origin COMMAND ${CMAKE_COMMAND}
            "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_color_origin_tests>"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/outlaws-protected-origin"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_outlaws_origin_test.cmake")
        set_tests_properties(xrfg_outlaws_protected_origin PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_gta_protected_origin COMMAND ${CMAKE_COMMAND}
            "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_color_origin_tests>"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/gta-protected-origin"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_gta_origin_test.cmake")
        set_tests_properties(xrfg_gta_protected_origin PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_executable(xrfg_ngx_feature_metadata_tests tests/ngx_feature_metadata_tests.cpp)
        target_include_directories(xrfg_ngx_feature_metadata_tests PRIVATE include "${XRFG_DLSS_SDK_ROOT}/include")
        target_compile_features(xrfg_ngx_feature_metadata_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_ngx_feature_metadata_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_ngx_feature_metadata COMMAND xrfg_ngx_feature_metadata_tests)
        add_library(xrfg_native_export_fixture SHARED tests/native_export_fixture.cpp)
        add_executable(xrfg_native_export_address_tests tests/native_export_address_tests.cpp)
        target_include_directories(xrfg_native_export_address_tests PRIVATE include)
        target_compile_features(xrfg_native_export_address_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_native_export_address_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_dependencies(xrfg_native_export_address_tests xrfg_native_export_fixture)
        add_test(NAME xrfg_native_export_address COMMAND xrfg_native_export_address_tests "$<TARGET_FILE:xrfg_native_export_fixture>")
        target_link_libraries(xrfg_d3d11_color_identity_tests PRIVATE xrfg_d3d12_history)
        target_compile_features(xrfg_d3d11_color_identity_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_d3d11_color_identity_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_d3d11_color_identity COMMAND xrfg_d3d11_color_identity_tests)
        set_tests_properties(xrfg_d3d11_color_identity PROPERTIES TIMEOUT 30)
        target_include_directories(xrfg_three_slot_director_tests PRIVATE
            include "${XRFG_OPENXR_SDK_ROOT}/include")
        target_compile_features(xrfg_three_slot_director_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_three_slot_director_tests PRIVATE
            NOMINMAX WIN32_LEAN_AND_MEAN XR_USE_GRAPHICS_API_D3D11
            XR_USE_GRAPHICS_API_D3D12 XR_USE_PLATFORM_WIN32 OFXR_PROVIDER_API_EXPORTS)
        target_link_libraries(xrfg_three_slot_director_tests PRIVATE
            xrfg_core xrfg_d3d12_history xrfg_bridge_flight_logger
            xrfg_fps_overlay xrfg_implicit_layer psapi xrfg_frame_capture)
        add_test(NAME xrfg_three_slot_director_tests COMMAND xrfg_three_slot_director_tests)
        add_test(NAME xrfg_native_dx11_guide_session COMMAND xrfg_three_slot_director_tests native-dx11-guides)
        add_test(NAME xrfg_daysgone_capture_context COMMAND xrfg_three_slot_director_tests daysgone-capture-context)
        add_test(NAME xrfg_daysgone_capture_color COMMAND xrfg_three_slot_director_tests daysgone-capture-color)
        add_test(NAME xrfg_daysgone_eye_metadata COMMAND ${CMAKE_COMMAND}
            "-DTEST_EXE=$<TARGET_FILE:xrfg_three_slot_director_tests>"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/daysgone-eye-metadata"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_daysgone_metadata_test.cmake")
        set_tests_properties(xrfg_daysgone_eye_metadata PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
        add_test(NAME xrfg_native_prediction_clock COMMAND xrfg_three_slot_director_tests native-prediction-clock)
        add_test(NAME xrfg_luke_route_prediction_clock COMMAND xrfg_three_slot_director_tests luke-route-prediction-clock)
        set_tests_properties(xrfg_native_dx11_guide_session PROPERTIES TIMEOUT 60)
        add_test(NAME xrfg_depth_history_routes COMMAND xrfg_three_slot_director_tests depth-history)
        add_test(NAME xrfg_blackbar_timing_layer COMMAND xrfg_three_slot_director_tests blackbar-timing)
        add_test(NAME xrfg_pipelined_route_handoff COMMAND xrfg_three_slot_director_tests route-handoff)
        add_test(NAME xrfg_pipelined_route_handoff_steamvr COMMAND xrfg_three_slot_director_tests route-handoff-steamvr)
        set_tests_properties(xrfg_pipelined_route_handoff PROPERTIES TIMEOUT 30)
        set_tests_properties(xrfg_pipelined_route_handoff_steamvr PROPERTIES TIMEOUT 30)
        add_test(NAME xrfg_djules_pipeline_preference COMMAND xrfg_three_slot_director_tests pipeline-preference)
        add_test(NAME xrfg_unified_route_policy COMMAND xrfg_three_slot_director_tests unified-routes)
        add_test(NAME xrfg_unified_route_shapes_gpu COMMAND xrfg_three_slot_d3d12_tests route-shapes)
        add_test(NAME xrfg_steamvr_queue_choice_gpu COMMAND xrfg_three_slot_d3d12_tests runtime-queue-policy)
        add_test(NAME xrfg_benchmark_configuration_revisions COMMAND xrfg_three_slot_d3d12_tests benchmark-revisions)
        add_test(NAME xrfg_native_delivery_observer_gpu COMMAND xrfg_three_slot_d3d12_tests delivery-observer)
        add_test(NAME xrfg_fsr_phase_scope_clock_gpu COMMAND xrfg_three_slot_d3d12_tests fsr-phase-scope)
        set_tests_properties(xrfg_fsr_phase_scope_clock_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        foreach(flags 00 10)
            add_test(NAME xrfg_fsr_phase_transport_${flags}_gpu COMMAND xrfg_three_slot_d3d12_tests transport-clock-fsr-steam-${flags})
            set_tests_properties(xrfg_fsr_phase_transport_${flags}_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        endforeach()
        foreach(probe scope starved progress)
            add_test(NAME xrfg_native_counted_${probe}_gpu COMMAND xrfg_three_slot_d3d12_tests native-counted-${probe})
            set_tests_properties(xrfg_native_counted_${probe}_gpu PROPERTIES TIMEOUT 15 RUN_SERIAL TRUE)
        endforeach()
        foreach(probe scope preparation publication admission consumer)
            add_test(NAME xrfg_bounded_publication_${probe}_gpu COMMAND xrfg_three_slot_d3d12_tests bounded-publication-${probe})
            set_tests_properties(xrfg_bounded_publication_${probe}_gpu PROPERTIES TIMEOUT 15 RUN_SERIAL TRUE)
        endforeach()

        foreach(route new djules fsr)
            foreach(flags 00 10)
                add_test(NAME xrfg_publication_${route}_${flags}_gpu COMMAND xrfg_three_slot_d3d12_tests transport-publication-${route}-steam-${flags})
                set_tests_properties(xrfg_publication_${route}_${flags}_gpu PROPERTIES TIMEOUT 30)
            endforeach()
        endforeach()
        foreach(proof ready missing acquire-pending source-pending)
            add_test(NAME xrfg_native_input_${proof}_gpu COMMAND xrfg_three_slot_d3d12_tests input-${proof})
            set_tests_properties(xrfg_native_input_${proof}_gpu PROPERTIES TIMEOUT 30)
        endforeach()
        set_tests_properties(xrfg_native_delivery_observer_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        set_tests_properties(xrfg_steamvr_queue_choice_gpu PROPERTIES TIMEOUT 30)
        add_test(NAME xrfg_steamvr_budget_recovery_gpu COMMAND xrfg_three_slot_d3d12_tests steamvr-budget-recovery)
        add_test(NAME xrfg_all_routes_resource_cleanup_gpu COMMAND xrfg_three_slot_d3d12_tests resource-cleanup)
        add_test(NAME xrfg_projection_layout_alternation_gpu COMMAND xrfg_three_slot_d3d12_tests projection-layout-alternation)
        add_test(NAME xrfg_projection_continuity_d11_gpu COMMAND xrfg_private_runtime_layer_tests layout-solo-d11-new)
        add_test(NAME xrfg_projection_continuity_d12_gpu COMMAND xrfg_private_runtime_layer_tests layout-solo-new)
        add_test(NAME xrfg_projection_continuity_hybrid_d11_gpu COMMAND xrfg_private_runtime_layer_tests layout-solo-d11-hybrid)
        add_test(NAME xrfg_projection_continuity_hybrid_d12_gpu COMMAND xrfg_private_runtime_layer_tests layout-solo-hybrid)
        set_tests_properties(xrfg_projection_continuity_d11_gpu xrfg_projection_continuity_d12_gpu
            xrfg_projection_continuity_hybrid_d11_gpu xrfg_projection_continuity_hybrid_d12_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        set_tests_properties(xrfg_projection_layout_alternation_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        set_tests_properties(xrfg_all_routes_resource_cleanup_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        set_tests_properties(xrfg_steamvr_budget_recovery_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        add_test(NAME xrfg_steamvr_djules_staged_gpu COMMAND xrfg_three_slot_d3d12_tests steamvr-djules-outputs)
        set_tests_properties(xrfg_steamvr_djules_staged_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        add_test(NAME xrfg_steamvr_djules_restart_gpu COMMAND xrfg_three_slot_d3d12_tests steamvr-djules-restart)
        add_test(NAME xrfg_steamvr_aux_retire_gpu COMMAND xrfg_three_slot_d3d12_tests steamvr-output-retire)
        add_test(NAME xrfg_steamvr_new_bounded_outputs_gpu COMMAND xrfg_three_slot_d3d12_tests steamvr-new-bounded)
        add_test(NAME xrfg_reference_gpu_readiness_gpu COMMAND xrfg_three_slot_d3d12_tests legacy-queue-readiness)
        foreach(engine IN ITEMS new djules fsr)
            add_test(NAME xrfg_present_progress_${engine}_gpu COMMAND xrfg_three_slot_d3d12_tests transport-progress-${engine}-steam-00)
            set_tests_properties(xrfg_present_progress_${engine}_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
            foreach(flags IN ITEMS 00 10 11 01)
                set(name xrfg_present_ready_${engine}_${flags}_gpu)
                add_test(NAME ${name} COMMAND xrfg_three_slot_d3d12_tests transport-ready-${engine}-steam-${flags})
                set_tests_properties(${name} PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
            endforeach()
        endforeach()
        add_test(NAME xrfg_reference_capture_overlap_gpu COMMAND xrfg_three_slot_d3d12_tests legacy-queue-capture-overlap)
        set_tests_properties(xrfg_reference_capture_overlap_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        set_tests_properties(xrfg_steamvr_new_bounded_outputs_gpu xrfg_reference_gpu_readiness_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        add_test(NAME xrfg_reference_stall_exposure_gpu COMMAND xrfg_three_slot_d3d12_tests legacy-queue-stall-exposure)
        set_tests_properties(xrfg_steamvr_djules_restart_gpu xrfg_steamvr_aux_retire_gpu xrfg_reference_stall_exposure_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        foreach(engine IN ITEMS ref new djules)
            foreach(runtime IN ITEMS steam vdxr)
                foreach(flags IN ITEMS 00 10 11 01)
                    set(name xrfg_transport_${engine}_${runtime}_${flags}_gpu)
                    add_test(NAME ${name} COMMAND xrfg_three_slot_d3d12_tests transport-${engine}-${runtime}-${flags})
                    set_tests_properties(${name} PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
                    if(runtime STREQUAL "vdxr")
                        add_test(NAME ${name}_single COMMAND xrfg_three_slot_d3d12_tests transport-${engine}-${runtime}-${flags} single-director)
                        set_tests_properties(${name}_single PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
                    endif()
                endforeach()
            endforeach()
        endforeach()
        foreach(runtime IN ITEMS steam vdxr)
            foreach(flags IN ITEMS 00 10 11)
                set(name xrfg_transport3_djules_${runtime}_${flags}_gpu)
                add_test(NAME ${name} COMMAND xrfg_three_slot_d3d12_tests transport3-djules-${runtime}-${flags})
                set_tests_properties(${name} PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
                if(runtime STREQUAL "vdxr")
                    add_test(NAME ${name}_single COMMAND xrfg_three_slot_d3d12_tests transport3-djules-${runtime}-${flags} single-director)
                    set_tests_properties(${name}_single PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
                endif()
            endforeach()
        endforeach()
        add_test(NAME xrfg_msfs_capture_order_guards COMMAND xrfg_three_slot_d3d12_tests msfs-order-guards)
        foreach(engine IN ITEMS ref new djules djules3 fsr)
            foreach(flags IN ITEMS 00 10)
                set(name xrfg_msfs_time_${engine}_${flags}_gpu)
                add_test(NAME ${name} COMMAND xrfg_three_slot_d3d12_tests msfs-time-${engine}-steam-${flags})
                set_tests_properties(${name} PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
            endforeach()
        endforeach()
        foreach(mode IN ITEMS triple-switch triple-switch-lower-vram deep-readiness deep-switch)
            string(REPLACE "-" "_" suffix ${mode})
            add_test(NAME xrfg_demand_${suffix}_gpu COMMAND xrfg_three_slot_d3d12_tests ${mode})
            set_tests_properties(xrfg_demand_${suffix}_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        endforeach()
        add_test(NAME xrfg_paused_route_shapes_gpu COMMAND xrfg_three_slot_d3d12_tests paused-route-shapes)
        set_tests_properties(xrfg_paused_route_shapes_gpu PROPERTIES TIMEOUT 60)
        add_test(NAME xrfg_native_provider_recovery_gpu COMMAND
            "$<TARGET_FILE_DIR:xrfg_three_slot_d3d12_tests>/provider-missing/$<TARGET_FILE_NAME:xrfg_three_slot_d3d12_tests>" provider-recovery)
        set_tests_properties(xrfg_native_provider_recovery_gpu PROPERTIES TIMEOUT 60)
        add_test(NAME xrfg_vulkan_bridge_contract COMMAND xrfg_three_slot_director_tests vulkan-contract)
        if(XRFG_TEST_NVIDIA_ROUTE STREQUAL "djules")
            add_test(NAME xrfg_djules_binding_queue COMMAND xrfg_three_slot_director_tests binding-queue)
            add_test(NAME xrfg_djules_display_clock COMMAND xrfg_three_slot_director_tests display-clock)
            add_test(NAME xrfg_djules_absolute_grid COMMAND xrfg_three_slot_director_tests absolute-grid)
            add_test(NAME xrfg_djules_triple_buffer COMMAND xrfg_three_slot_director_tests triple-buffer)
            add_test(NAME xrfg_djules_triple_inline_gpu COMMAND xrfg_three_slot_d3d12_tests triple-inline)
            add_test(NAME xrfg_djules_triple_director_gpu COMMAND xrfg_three_slot_d3d12_tests triple-core)
            add_test(NAME xrfg_djules_triple_switch_gpu COMMAND xrfg_three_slot_d3d12_tests triple-switch)
            add_test(NAME xrfg_djules_deep_readiness_gpu COMMAND xrfg_three_slot_d3d12_tests deep-readiness)
            add_test(NAME xrfg_djules_deep_switch_gpu COMMAND xrfg_three_slot_d3d12_tests deep-switch)
            add_test(NAME xrfg_djules_deep_readiness COMMAND xrfg_three_slot_director_tests deep-readiness)
            add_test(NAME xrfg_djules_inline_policy COMMAND xrfg_three_slot_director_tests inline-policy)
            add_test(NAME xrfg_djules_phase_acquisition COMMAND xrfg_three_slot_director_tests phase-acquisition)
            set_tests_properties(xrfg_djules_binding_queue PROPERTIES TIMEOUT 15)
        endif()
        add_test(NAME xrfg_custom_time_pairing_recovery COMMAND xrfg_three_slot_director_tests pairing-recovery)
        add_test(NAME xrfg_luke_admission COMMAND xrfg_three_slot_director_tests luke-unit)
        add_test(NAME xrfg_luke_fresh_pacing COMMAND xrfg_three_slot_director_tests luke-fresh-pacing)
        add_test(NAME xrfg_luke_startup_passthrough COMMAND xrfg_three_slot_director_tests luke-startup-pacing)
        set_tests_properties(xrfg_luke_startup_passthrough PROPERTIES TIMEOUT 30)
        add_test(NAME xrfg_luke_clock_continuity COMMAND xrfg_three_slot_director_tests luke-clock-continuity)
        add_test(NAME xrfg_luke_fidelity_inline_busy_gpu COMMAND xrfg_three_slot_director_tests luke-fidelity-inline-busy)
        set_tests_properties(xrfg_luke_fidelity_inline_busy_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        set_tests_properties(xrfg_luke_clock_continuity PROPERTIES TIMEOUT 30)
        set_tests_properties(xrfg_luke_fresh_pacing PROPERTIES TIMEOUT 30)
        add_test(NAME xrfg_luke_inline_diagnostic COMMAND xrfg_three_slot_director_tests luke-inline-diagnostic)
        add_test(NAME xrfg_luke_afw_output_slot COMMAND xrfg_three_slot_director_tests luke-afw-slot)
        add_test(NAME xrfg_osr_inactive_fsr_release COMMAND xrfg_three_slot_director_tests osr-inactive-fsr-release)
        set_tests_properties(xrfg_osr_inactive_fsr_release PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_luke_post_afw_director_packet COMMAND xrfg_three_slot_director_tests post-afw-packet)
        add_test(NAME xrfg_luke_isolated_post_afw COMMAND xrfg_three_slot_director_tests luke-isolated-post-afw)
        add_test(NAME xrfg_hfw_director COMMAND xrfg_private_runtime_layer_tests hfw-solo-luke-d11-new)
        add_test(NAME xrfg_hfw_director_toggle COMMAND xrfg_private_runtime_layer_tests hfw-toggle-solo-luke-d11-new)
        add_test(NAME xrfg_hfw_reference_director COMMAND xrfg_private_runtime_layer_tests hfw-solo-luke-d11-ref)
        add_test(NAME xrfg_hfw_djules_director COMMAND xrfg_private_runtime_layer_tests hfw-solo-luke-d11-djules)
        add_test(NAME xrfg_hfw_director_offon COMMAND xrfg_private_runtime_layer_tests hfw-offon-solo-luke-d11-new)
        add_test(NAME xrfg_luke_early_projection_isolation COMMAND xrfg_private_runtime_layer_tests hfw-early-solo-luke-d11-new)
        set_tests_properties(xrfg_luke_early_projection_isolation PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        set_tests_properties(xrfg_hfw_director xrfg_hfw_director_toggle xrfg_hfw_reference_director xrfg_hfw_djules_director xrfg_hfw_director_offon PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_unbridged_vulkan_session COMMAND xrfg_private_runtime_layer_tests unbridged-vulkan-session)
        set_tests_properties(xrfg_unbridged_vulkan_session PROPERTIES TIMEOUT 20)
        add_test(NAME xrfg_luke_isolated_raw COMMAND xrfg_three_slot_director_tests luke-isolated-raw)
        set_tests_properties(xrfg_luke_isolated_post_afw xrfg_luke_isolated_raw PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE)
        add_test(NAME xrfg_luke_missing_afw_guides_gpu COMMAND xrfg_three_slot_director_tests luke-missing-afw-guides)
        add_test(NAME xrfg_luke_markerless_ofxr_gpu COMMAND xrfg_three_slot_director_tests luke-markerless-ofxr)
        set_tests_properties(xrfg_luke_markerless_ofxr_gpu PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
        set_tests_properties(xrfg_luke_missing_afw_guides_gpu PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
        foreach(private_mode IN ITEMS luke-private-inline-on luke-private-inline-off luke-private-worker luke-private-post-afw)
            add_test(NAME xrfg_${private_mode} COMMAND xrfg_three_slot_director_tests ${private_mode})
            set_tests_properties(xrfg_${private_mode} PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
        endforeach()
        foreach(aux_mode IN ITEMS luke-aux-private luke-aux-private-vdxr luke-aux-private-afw-off)
            add_test(NAME xrfg_${aux_mode} COMMAND xrfg_three_slot_director_tests ${aux_mode})
            set_tests_properties(xrfg_${aux_mode} PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        endforeach()
        add_test(NAME xrfg_luke_steamvr_aux_budget COMMAND xrfg_three_slot_director_tests luke-aux-budget)
        add_test(NAME xrfg_luke_steamvr_aux_budget_handoff COMMAND xrfg_three_slot_director_tests luke-aux-budget-handoff)
        add_test(NAME xrfg_luke_ngx_startup_order COMMAND xrfg_three_slot_director_tests luke-ngx-startup)
        set_tests_properties(xrfg_luke_post_afw_director_packet PROPERTIES TIMEOUT 30)
        set_tests_properties(xrfg_luke_afw_output_slot PROPERTIES TIMEOUT 30)
        add_test(NAME xrfg_luke_cycle_clock COMMAND xrfg_three_slot_director_tests luke-clock)
        set_tests_properties(xrfg_luke_cycle_clock PROPERTIES TIMEOUT 10)
        add_test(NAME xrfg_luke_gpu_pipeline COMMAND xrfg_three_slot_director_tests luke-gpu)
        add_test(NAME xrfg_luke_ram_pipeline COMMAND xrfg_three_slot_director_tests luke-ram)
        set_tests_properties(xrfg_luke_admission xrfg_luke_gpu_pipeline xrfg_luke_ram_pipeline PROPERTIES TIMEOUT 30)
        add_test(NAME xrfg_three_slot_composition_tests COMMAND xrfg_three_slot_director_tests composition)
        add_test(NAME xrfg_three_slot_capture_integration COMMAND xrfg_three_slot_director_tests capture)
        set_tests_properties(xrfg_three_slot_capture_integration PROPERTIES TIMEOUT 60)
        set_tests_properties(xrfg_three_slot_composition_tests PROPERTIES TIMEOUT 60)
        add_test(NAME xrfg_three_slot_transition_tests COMMAND xrfg_three_slot_director_tests transition)
        set_tests_properties(xrfg_three_slot_transition_tests PROPERTIES TIMEOUT 60)
        set_tests_properties(xrfg_three_slot_director_tests PROPERTIES TIMEOUT 20)
        add_test(NAME xrfg_three_slot_nvidia_d3d11_pipeline
              COMMAND xrfg_three_slot_director_tests gpu)
        add_test(NAME xrfg_ram_timing_d3d11 COMMAND xrfg_three_slot_director_tests ram)
        add_test(NAME xrfg_capture_gap_d3d11 COMMAND xrfg_three_slot_director_tests gap)
        set_tests_properties(xrfg_three_slot_nvidia_d3d11_pipeline PROPERTIES TIMEOUT 30)

        add_executable(xrfg_three_slot_d3d12_tests tests/three_slot_d3d12_tests.cpp
            src/common/embedded_control.cpp)
        add_executable(xrfg_private_runtime_layer_tests tests/private_runtime_layer_tests.cpp src/common/embedded_control.cpp)
        if(MSVC)
            target_compile_options(xrfg_private_runtime_layer_tests PRIVATE /bigobj)
            target_link_options(xrfg_private_runtime_layer_tests PRIVATE /STACK:4194304)
        endif()
        add_test(NAME xrfg_independent_midpoint COMMAND xrfg_private_runtime_layer_tests independent-midpoint)
        set_tests_properties(xrfg_independent_midpoint PROPERTIES TIMEOUT 15)
        add_test(NAME xrfg_independent_stereo_recovery COMMAND xrfg_private_runtime_layer_tests independent-stereo-recovery)
        set_tests_properties(xrfg_independent_stereo_recovery PROPERTIES TIMEOUT 15)
        add_test(NAME xrfg_independent_aux_d12 COMMAND xrfg_private_runtime_layer_tests independent-aux-d12)
        add_test(NAME xrfg_independent_aux_d11 COMMAND xrfg_private_runtime_layer_tests independent-aux-d11)
        add_test(NAME xrfg_independent_luke_aux_d11 COMMAND xrfg_private_runtime_layer_tests independent-luke-aux-d11)
        set_tests_properties(xrfg_independent_luke_aux_d11 PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_legacy_luke_aux_d11 COMMAND xrfg_private_runtime_layer_tests luke-aux-legacy)
        set_tests_properties(xrfg_legacy_luke_aux_d11 PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_frozen_panels COMMAND xrfg_private_runtime_layer_tests independent-panels-fidelity)
        add_test(NAME xrfg_independent_frozen_panels_aer COMMAND xrfg_private_runtime_layer_tests independent-aer-panels-fidelity)
        add_test(NAME xrfg_independent_resizing_panels COMMAND xrfg_private_runtime_layer_tests independent-resize-panels-fidelity)
        add_test(NAME xrfg_independent_resizing_panels_aer COMMAND xrfg_private_runtime_layer_tests independent-resize-aer-panels-fidelity)
        add_test(NAME xrfg_independent_distinct_ui COMMAND xrfg_private_runtime_layer_tests independent-resize-panel-budget-fidelity 32)
        add_test(NAME xrfg_independent_distinct_ui_aer COMMAND xrfg_private_runtime_layer_tests independent-resize-aer-panel-budget-fidelity 32)
        set_tests_properties(xrfg_independent_distinct_ui xrfg_independent_distinct_ui_aer PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_independent_resizing_panels xrfg_independent_resizing_panels_aer PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_legacy_panel_control COMMAND xrfg_private_runtime_layer_tests panels-fidelity)
        set_tests_properties(xrfg_independent_frozen_panels xrfg_independent_frozen_panels_aer xrfg_independent_legacy_panel_control PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_independent_aux_d12 xrfg_independent_aux_d11 PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_source_budget COMMAND xrfg_private_runtime_layer_tests independent-source-budget)
        add_test(NAME xrfg_independent_pipelined_admission COMMAND xrfg_private_runtime_layer_tests independent-pipelined-admission)
        add_test(NAME xrfg_independent_credit_lifecycle COMMAND xrfg_private_runtime_layer_tests independent-credit-lifecycle)
        add_test(NAME xrfg_independent_overlap_recovery COMMAND xrfg_private_runtime_layer_tests independent-overlap-recovery)
        add_test(NAME xrfg_independent_optical_first COMMAND xrfg_private_runtime_layer_tests independent-optical-first)
        add_test(NAME xrfg_independent_stale_guide_worker COMMAND xrfg_private_runtime_layer_tests independent-stale-guide-worker)
        set_tests_properties(xrfg_independent_stale_guide_worker PROPERTIES TIMEOUT 15 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_ready_admission COMMAND xrfg_private_runtime_layer_tests independent-ready-admission)
        add_test(NAME xrfg_independent_stage_overlap COMMAND xrfg_private_runtime_layer_tests independent-stage-overlap)
        add_test(NAME xrfg_independent_native_wait COMMAND xrfg_private_openxr_runtime_tests independent-native-wait)
        add_test(NAME xrfg_basic_independent_widgets COMMAND xrfg_settings_widgets_tests --basic-independent)
        set_tests_properties(xrfg_basic_independent_widgets PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_independent_native_preparation COMMAND xrfg_private_openxr_runtime_tests independent-native-preparation)
        add_test(NAME xrfg_independent_copy_pipeline COMMAND xrfg_private_openxr_runtime_tests independent-copy-pipeline)
        set_tests_properties(xrfg_independent_copy_pipeline PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_binding_queue_handoff COMMAND xrfg_private_openxr_runtime_tests binding-queue-handoff)
        set_tests_properties(xrfg_binding_queue_handoff PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_independent_native_preparation PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_independent_native_wait PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_d11_delivery COMMAND xrfg_private_openxr_runtime_tests independent-d11-delivery)
        add_test(NAME xrfg_independent_d11_delivery_owned COMMAND xrfg_private_openxr_runtime_tests independent-d11-delivery-owned)
        add_test(NAME xrfg_independent_d11_binding COMMAND xrfg_private_runtime_layer_tests independent-d11-binding)
        set_tests_properties(xrfg_independent_d11_binding PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_independent_d11_delivery_owned PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_independent_d11_delivery PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_independent_stage_overlap PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_ready_admission_learned COMMAND xrfg_private_runtime_layer_tests independent-ready-admission-learned)
        set_tests_properties(xrfg_independent_ready_admission_learned PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_ready_queue_learning COMMAND xrfg_private_openxr_runtime_tests independent-ready-queue)
        add_test(NAME xrfg_independent_early_release_d12 COMMAND xrfg_private_openxr_runtime_tests independent-early-release-d12)
        add_test(NAME xrfg_independent_early_release_d11 COMMAND xrfg_private_openxr_runtime_tests independent-early-release-d11)
        set_tests_properties(xrfg_independent_early_release_d12 xrfg_independent_early_release_d11 PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_early_stop_d12 COMMAND xrfg_private_openxr_runtime_tests independent-early-stop-d12)
        add_test(NAME xrfg_independent_early_stop_d11 COMMAND xrfg_private_openxr_runtime_tests independent-early-stop-d11)
        set_tests_properties(xrfg_independent_early_stop_d12 xrfg_independent_early_stop_d11 PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_independent_ready_admission xrfg_independent_ready_queue_learning PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_auto_d12 COMMAND xrfg_private_openxr_runtime_tests independent-auto-d12)
        add_test(NAME xrfg_private_independent_auto_d11 COMMAND xrfg_private_openxr_runtime_tests independent-auto-d11)
        set_tests_properties(xrfg_private_independent_auto_d12 xrfg_private_independent_auto_d11 PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_input_timing COMMAND xrfg_private_runtime_layer_tests independent-input-timing-fidelity)
        add_test(NAME xrfg_independent_input_timing_off COMMAND xrfg_private_runtime_layer_tests independent-input-timing-off-fidelity)
        set_tests_properties(xrfg_independent_input_timing xrfg_independent_input_timing_off PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_runtime_tail COMMAND xrfg_private_runtime_layer_tests independent-runtime-tail-separate-fidelity)
        add_test(NAME xrfg_independent_runtime_tail_aer COMMAND xrfg_private_runtime_layer_tests independent-runtime-tail-aer-separate-fidelity)
        add_test(NAME xrfg_independent_runtime_tail_off COMMAND xrfg_private_runtime_layer_tests independent-runtime-tail-legacy-separate-fidelity)
        add_test(NAME xrfg_independent_runtime_tail_off_aer COMMAND xrfg_private_runtime_layer_tests independent-runtime-tail-legacy-aer-separate-fidelity)
        set_tests_properties(xrfg_independent_runtime_tail_off xrfg_independent_runtime_tail_off_aer PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_optical3 COMMAND xrfg_private_runtime_layer_tests independent-multi3-fidelity)
        add_test(NAME xrfg_independent_optical4 COMMAND xrfg_private_runtime_layer_tests independent-multi4-fidelity)
        add_test(NAME xrfg_independent_optical3_vdxr COMMAND xrfg_private_runtime_layer_tests independent-native-vdxr-multi3-fidelity)
        add_test(NAME xrfg_independent_optical4_vdxr COMMAND xrfg_private_runtime_layer_tests independent-native-vdxr-multi4-fidelity)
        set_tests_properties(xrfg_independent_optical3 xrfg_independent_optical4 xrfg_independent_optical3_vdxr xrfg_independent_optical4_vdxr PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        foreach(method fidelity ref hybrid fsr dlssg)
            add_test(NAME xrfg_independent_submit_${method} COMMAND xrfg_private_runtime_layer_tests independent-worker-held-${method})
            add_test(NAME xrfg_independent_present_${method} COMMAND xrfg_private_runtime_layer_tests independent-blocked-${method})
            set_tests_properties(xrfg_independent_submit_${method} xrfg_independent_present_${method}
                PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        endforeach()
        # Explicit hardware probes for both normalized NVIDIA engines. The
        # stock reference fixture otherwise injects FidelityFX for CPU/WARP.
        set_tests_properties(xrfg_independent_submit_ref xrfg_independent_present_ref
            PROPERTIES ENVIRONMENT "XRFG_TEST_NVIDIA_OPTICAL=1" ENVIRONMENT_MODIFICATION "XRFG_TEST_WARP=unset:")
        foreach(held worker-held blocked)
            add_test(NAME xrfg_independent_hybrid_nvidia_${held} COMMAND xrfg_private_runtime_layer_tests independent-${held}-nvidia-hybrid)
            set_tests_properties(xrfg_independent_hybrid_nvidia_${held}
                PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_NVIDIA_OPTICAL=1" ENVIRONMENT_MODIFICATION "XRFG_TEST_WARP=unset:")
        endforeach()
        foreach(method fsr dlssg)
            set_tests_properties(xrfg_independent_submit_${method} xrfg_independent_present_${method}
                PROPERTIES ENVIRONMENT "" ENVIRONMENT_MODIFICATION "XRFG_TEST_WARP=unset:")
        endforeach()
        add_test(NAME xrfg_independent_restore_features COMMAND xrfg_private_runtime_layer_tests independent-feature-settings)
        add_test(NAME xrfg_independent_restore_guide_inputs COMMAND xrfg_private_runtime_layer_tests independent-guide-inputs)
        add_test(NAME xrfg_independent_restore_afw_inputs COMMAND xrfg_private_runtime_layer_tests independent-post-afw-inputs)
        add_test(NAME xrfg_independent_restore_fsr COMMAND xrfg_private_runtime_layer_tests independent-fsr)
        add_test(NAME xrfg_independent_restore_hybrid COMMAND xrfg_private_runtime_layer_tests independent-hybrid)
        add_test(NAME xrfg_independent_restore_dlssg COMMAND xrfg_private_runtime_layer_tests independent-dlssg)
        add_test(NAME xrfg_independent_restore_fsr_held COMMAND xrfg_private_runtime_layer_tests independent-worker-held-fsr)
        add_test(NAME xrfg_independent_restore_hybrid_held COMMAND xrfg_private_runtime_layer_tests independent-worker-held-hybrid)
        add_test(NAME xrfg_independent_restore_dlssg_held COMMAND xrfg_private_runtime_layer_tests independent-worker-held-dlssg)
        add_test(NAME xrfg_independent_restore_luke COMMAND xrfg_private_runtime_layer_tests independent-luke-fidelity)
        add_test(NAME xrfg_independent_restore_luke_native11 COMMAND xrfg_private_runtime_layer_tests independent-luke-d11-fidelity)
        add_test(NAME xrfg_independent_restore_aer_fsr COMMAND xrfg_private_runtime_layer_tests independent-aer-alt-fsr)
        add_test(NAME xrfg_independent_restore_aer_hybrid COMMAND xrfg_private_runtime_layer_tests independent-aer-alt-hybrid)
        add_test(NAME xrfg_independent_restore_aer_dlssg COMMAND xrfg_private_runtime_layer_tests independent-aer-alt-dlssg)
        set_tests_properties(xrfg_independent_restore_features xrfg_independent_restore_guide_inputs xrfg_independent_restore_afw_inputs xrfg_independent_restore_fsr xrfg_independent_restore_hybrid xrfg_independent_restore_dlssg xrfg_independent_restore_fsr_held xrfg_independent_restore_hybrid_held xrfg_independent_restore_dlssg_held xrfg_independent_restore_luke xrfg_independent_restore_luke_native11 xrfg_independent_restore_aer_fsr xrfg_independent_restore_aer_hybrid xrfg_independent_restore_aer_dlssg PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        # The pinned FSR/DLSS-G providers require a hardware adapter; WARP only
        # covers the software/Hybrid contract tests above.
        set_tests_properties(xrfg_independent_restore_fsr xrfg_independent_restore_dlssg
            xrfg_independent_restore_fsr_held xrfg_independent_restore_dlssg_held
            xrfg_independent_restore_aer_fsr xrfg_independent_restore_aer_dlssg
            PROPERTIES ENVIRONMENT "" ENVIRONMENT_MODIFICATION "XRFG_TEST_WARP=unset:")
        add_test(NAME xrfg_independent_aer4 COMMAND xrfg_private_runtime_layer_tests independent-aer-4x-fidelity)
        add_test(NAME xrfg_aer4_native_reader COMMAND xrfg_private_runtime_layer_tests aer4-stage-native-reader)
        add_test(NAME xrfg_aer4_native_reader_d11 COMMAND xrfg_private_runtime_layer_tests aer4-stage-d11-native-reader)
        add_test(NAME xrfg_aer4_disarm_retirement COMMAND xrfg_private_runtime_layer_tests aer4-disarm-retirement)
        set_tests_properties(xrfg_aer4_disarm_retirement PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_aer4_native_reader xrfg_aer4_native_reader_d11 PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_aer4_stage COMMAND xrfg_private_runtime_layer_tests aer4-stage)
        add_test(NAME xrfg_independent_aer4_stage_d11 COMMAND xrfg_private_runtime_layer_tests aer4-stage-d11)
        add_test(NAME xrfg_independent_aer4_stage_d11_bgra COMMAND xrfg_private_runtime_layer_tests aer4-stage-d11-bgra)
        add_test(NAME xrfg_independent_aer4_stage_d11_unmarked COMMAND xrfg_private_runtime_layer_tests aer4-stage-d11-unmarked)
        add_test(NAME xrfg_independent_aer4_stage_d11_bgra_unmarked COMMAND xrfg_private_runtime_layer_tests aer4-stage-d11-bgra-unmarked)
        add_test(NAME xrfg_independent_aer4_stage_d11_alias COMMAND xrfg_private_runtime_layer_tests aer4-stage-d11-alias)
        add_test(NAME xrfg_independent_aer4_stage_d11_bgra_alias COMMAND xrfg_private_runtime_layer_tests aer4-stage-d11-bgra-alias)
        set_tests_properties(xrfg_independent_aer4_stage_d11_alias xrfg_independent_aer4_stage_d11_bgra_alias PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_aer4_stage_d11_publication COMMAND xrfg_private_runtime_layer_tests aer4-stage-d11-publication)
        set_tests_properties(xrfg_independent_aer4_stage_d11_publication PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_aer4_stage_held COMMAND xrfg_private_runtime_layer_tests aer4-stage-held)
        add_test(NAME xrfg_independent_aer4_stage_d11_held COMMAND xrfg_private_runtime_layer_tests aer4-stage-d11-held)
        set_tests_properties(xrfg_independent_aer4_stage_held xrfg_independent_aer4_stage_d11_held PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_aer4_stage_d11_credits COMMAND xrfg_private_runtime_layer_tests aer4-stage-d11-credits)
        set_tests_properties(xrfg_independent_aer4_stage_d11_credits PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_aer4_stage_d11_mips COMMAND xrfg_private_runtime_layer_tests aer4-stage-d11-mips)
        add_test(NAME xrfg_independent_aer4_stage_d11_bgra_mips COMMAND xrfg_private_runtime_layer_tests aer4-stage-d11-bgra-mips)
        set_tests_properties(xrfg_independent_aer4_stage_d11_mips xrfg_independent_aer4_stage_d11_bgra_mips PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_independent_aer4_stage_d11_unmarked xrfg_independent_aer4_stage_d11_bgra_unmarked PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_aer4_d11 COMMAND xrfg_private_runtime_layer_tests independent-aer-4x-d11-fidelity)
        add_test(NAME xrfg_independent_aer4_d11_alternate COMMAND xrfg_private_runtime_layer_tests independent-aer-4x-alt-d11-fidelity)
        add_test(NAME xrfg_independent_aer4_d11_vdxr COMMAND xrfg_private_runtime_layer_tests independent-native-vdxr-aer-4x-d11-fidelity)
        add_test(NAME xrfg_independent_aer4_d11_alternate_vdxr COMMAND xrfg_private_runtime_layer_tests independent-native-vdxr-aer-4x-alt-d11-fidelity)
        set_tests_properties(xrfg_independent_aer4_stage_d11 xrfg_independent_aer4_stage_d11_bgra xrfg_independent_aer4_d11 xrfg_independent_aer4_d11_alternate xrfg_independent_aer4_d11_vdxr xrfg_independent_aer4_d11_alternate_vdxr PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_producer_timelines COMMAND xrfg_private_runtime_layer_tests producer-timelines)
        add_test(NAME xrfg_producer_timelines_second COMMAND xrfg_private_runtime_layer_tests producer-timelines-second)
        set_tests_properties(xrfg_producer_timelines xrfg_producer_timelines_second PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_aer4_alternate COMMAND xrfg_private_runtime_layer_tests independent-aer-4x-alt-fidelity)
        add_test(NAME xrfg_independent_aer4_vdxr COMMAND xrfg_private_runtime_layer_tests independent-native-vdxr-aer-4x-fidelity)
        add_test(NAME xrfg_independent_aer4_alternate_vdxr COMMAND xrfg_private_runtime_layer_tests independent-native-vdxr-aer-4x-alt-fidelity)
        set_tests_properties(xrfg_independent_aer4 xrfg_independent_aer4_stage xrfg_independent_aer4_alternate xrfg_independent_aer4_vdxr xrfg_independent_aer4_alternate_vdxr PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_independent_runtime_tail xrfg_independent_runtime_tail_aer PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_tickets COMMAND xrfg_private_runtime_layer_tests independent-tickets-fidelity)
        add_test(NAME xrfg_independent_tickets_aer COMMAND xrfg_private_runtime_layer_tests independent-tickets-aer-fidelity)
        add_test(NAME xrfg_independent_tickets_d11 COMMAND xrfg_private_runtime_layer_tests independent-tickets-d11-fidelity)
        add_test(NAME xrfg_independent_tickets_d11_aer COMMAND xrfg_private_runtime_layer_tests independent-tickets-aer-d11-fidelity)
        set_tests_properties(xrfg_independent_tickets xrfg_independent_tickets_aer xrfg_independent_tickets_d11 xrfg_independent_tickets_d11_aer PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_offon COMMAND xrfg_private_runtime_layer_tests independent-offon-fidelity)
        add_test(NAME xrfg_independent_offon_aer COMMAND xrfg_private_runtime_layer_tests independent-offon-aer-fidelity)
        set_tests_properties(xrfg_independent_offon xrfg_independent_offon_aer PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_aer_first_stream_gpu COMMAND xrfg_d3d12_history_tests aer-first-stream)
        set_tests_properties(xrfg_aer_first_stream_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT_MODIFICATION "XRFG_TEST_WARP=unset:")
        add_test(NAME xrfg_aer_native_first_gpu COMMAND xrfg_private_runtime_layer_tests independent-paired-split-aer-stream-ref)
        set_tests_properties(xrfg_aer_native_first_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_NVIDIA_OPTICAL=1" ENVIRONMENT_MODIFICATION "XRFG_TEST_WARP=unset:")
        add_test(NAME xrfg_independent_paired_split_nvidia COMMAND xrfg_private_runtime_layer_tests independent-paired-split-aer-ref)
        set_tests_properties(xrfg_independent_paired_split_nvidia PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_NVIDIA_OPTICAL=1" ENVIRONMENT_MODIFICATION "XRFG_TEST_WARP=unset:")
        add_test(NAME xrfg_independent_paired_split COMMAND xrfg_private_runtime_layer_tests independent-paired-split-aer-fidelity)
        set_tests_properties(xrfg_independent_paired_split PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_independent_source_budget PROPERTIES TIMEOUT 15 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_layer_worker_held COMMAND xrfg_private_runtime_layer_tests independent-worker-held-fidelity)
        set_tests_properties(xrfg_independent_layer_worker_held PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_layer_blocked COMMAND xrfg_private_runtime_layer_tests independent-blocked-fidelity)
        add_test(NAME xrfg_independent_layer_vdxr COMMAND xrfg_private_runtime_layer_tests independent-native-vdxr-fidelity)
        add_test(NAME xrfg_independent_layer_other COMMAND xrfg_private_runtime_layer_tests independent-native-other-fidelity)
        add_test(NAME xrfg_status_multiplier_contract COMMAND xrfg_private_runtime_layer_tests status-multiplier-contract)
        set_tests_properties(xrfg_status_multiplier_contract PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_independent_layer_blocked xrfg_independent_layer_vdxr xrfg_independent_layer_other PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_layer_aer COMMAND xrfg_private_runtime_layer_tests independent-aer-fidelity)
        add_test(NAME xrfg_independent_layer_aer_alternate COMMAND xrfg_private_runtime_layer_tests independent-aer-alt-fidelity)
        set_tests_properties(xrfg_independent_layer_aer xrfg_independent_layer_aer_alternate PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_independent_layer_d12 COMMAND xrfg_private_runtime_layer_tests independent-fidelity)
        add_test(NAME xrfg_independent_layer_d11 COMMAND xrfg_private_runtime_layer_tests independent-d11-fidelity)
        add_test(NAME xrfg_outlaws_multiplier_transition COMMAND xrfg_private_runtime_layer_tests independent-outlaws-budget)
        set_tests_properties(xrfg_outlaws_multiplier_transition PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_independent_layer_d12 xrfg_independent_layer_d11 PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_ordinary_swapchain_inventory COMMAND xrfg_private_runtime_layer_tests ordinary-swapchain-inventory)
        add_test(NAME xrfg_overlay_image_identity COMMAND xrfg_private_runtime_layer_tests overlay-image-identity)
        add_test(NAME xrfg_overlay_multiframe_identity COMMAND xrfg_private_runtime_layer_tests overlay-multiframe-identity)
        add_test(NAME xrfg_rife_memory_recovery COMMAND xrfg_private_runtime_layer_tests rife-memory-recovery)
        set_tests_properties(xrfg_overlay_multiframe_identity xrfg_rife_memory_recovery PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
        set_tests_properties(xrfg_overlay_image_identity PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        foreach(shape native-split native-array native-packed luke-split)
            foreach(format rgba8 rgba16f)
                add_test(NAME xrfg_steamvr_vram_${shape}_${format}
                    COMMAND xrfg_private_runtime_layer_tests vram-budget ${shape} 2048 ${format})
                set_tests_properties(xrfg_steamvr_vram_${shape}_${format} PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
            endforeach()
        endforeach()
        foreach(method fidelity ref new djules fsr hybrid dlssg)
            add_test(NAME xrfg_steamvr_vram_steady_${method}
                COMMAND xrfg_private_runtime_layer_tests vram-steady-${method} 2048)
            set_tests_properties(xrfg_steamvr_vram_steady_${method} PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
        endforeach()
        foreach(sequence switch benchmark-sequence benchmark-dlssg-sequence)
            add_test(NAME xrfg_steamvr_vram_steady_${sequence}
                COMMAND xrfg_private_runtime_layer_tests vram-steady-${sequence} 2048)
            set_tests_properties(xrfg_steamvr_vram_steady_${sequence} PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE)
        endforeach()
        add_test(NAME xrfg_pimax_native_session_gpu COMMAND xrfg_private_runtime_layer_tests pimax-session)
        add_test(NAME xrfg_pimax_forced_framework_session_gpu COMMAND xrfg_private_runtime_layer_tests force-framework-pimax-session)
        set_tests_properties(xrfg_pimax_native_session_gpu xrfg_pimax_forced_framework_session_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_private_d11_entry_gate COMMAND xrfg_private_runtime_layer_tests d11-entry-gate)
        set_tests_properties(xrfg_private_d11_entry_gate PROPERTIES TIMEOUT 15 RUN_SERIAL TRUE)
        add_test(NAME xrfg_private_overlay_admission COMMAND xrfg_private_runtime_layer_tests overlay-admission)
        add_test(NAME xrfg_private_overlay_admission_measured COMMAND xrfg_private_runtime_layer_tests overlay-admission-measured)
        add_test(NAME xrfg_private_admission_credit COMMAND xrfg_private_runtime_layer_tests admission-credit)
        add_test(NAME xrfg_private_independent_meter COMMAND xrfg_private_runtime_layer_tests meter-native-confirmation)
        add_test(NAME xrfg_private_uevr_camera_loss COMMAND xrfg_private_runtime_layer_tests uevr-camera-loss)
        add_test(NAME xrfg_private_uevr_turn_stop COMMAND xrfg_private_runtime_layer_tests uevr-turn-stop)
        add_test(NAME xrfg_private_uevr_aer_crop COMMAND xrfg_private_runtime_layer_tests uevr-aer-crop)
        add_test(NAME xrfg_private_uevr_stock_bootstrap COMMAND xrfg_private_runtime_layer_tests uevr-stock-bootstrap)
        set_tests_properties(xrfg_private_uevr_stock_bootstrap PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
        if(CMAKE_SIZEOF_VOID_P EQUAL 8)
            add_executable(xrfg_uevr_stock_discovery_tests tests/uevr_stock_discovery_tests.cpp)
            target_include_directories(xrfg_uevr_stock_discovery_tests PRIVATE include)
            target_compile_features(xrfg_uevr_stock_discovery_tests PRIVATE cxx_std_23)
            target_compile_definitions(xrfg_uevr_stock_discovery_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
            target_link_libraries(xrfg_uevr_stock_discovery_tests PRIVATE safetyhook)
            add_test(NAME xrfg_uevr_stock_discovery COMMAND xrfg_uevr_stock_discovery_tests)
        endif()
        set_tests_properties(xrfg_private_uevr_camera_loss PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_uevr_source_binding COMMAND xrfg_private_runtime_layer_tests uevr-source-binding)
        set_tests_properties(xrfg_private_uevr_source_binding PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_private_independent_source_queue COMMAND xrfg_private_runtime_layer_tests uevr-independent-source-fence)
        set_tests_properties(xrfg_private_independent_source_queue PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_private_independent_meter PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
        set_tests_properties(xrfg_private_overlay_admission xrfg_private_overlay_admission_measured xrfg_private_admission_credit
            PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
        foreach(auxiliary_case available lazy all-busy)
            add_test(NAME xrfg_private_auxiliary_slot_${auxiliary_case}
                COMMAND xrfg_private_runtime_layer_tests auxiliary-slot-${auxiliary_case})
            set_tests_properties(xrfg_private_auxiliary_slot_${auxiliary_case}
                PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
        endforeach()
        foreach(retirement_case auxiliary-retirement auxiliary-retirement-pooled)
            add_test(NAME xrfg_${retirement_case} COMMAND xrfg_private_runtime_layer_tests ${retirement_case})
            set_tests_properties(xrfg_${retirement_case} PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
        endforeach()
        add_test(NAME xrfg_panel_pooled_4x COMMAND xrfg_private_runtime_layer_tests panel-pooled-multi4-fidelity-director)
        set_tests_properties(xrfg_panel_pooled_4x PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        # OFXR and Hybrid at 3X/4X on RIFE's ordered private route.
        foreach(multi_case multi3-new multi4-new multi3-fidelity multi4-fidelity multi3-ref multi4-ref multi3-hybrid multi4-hybrid)
            add_test(NAME xrfg_private_${multi_case}_gpu COMMAND xrfg_private_runtime_layer_tests ${multi_case})
            set_tests_properties(xrfg_private_${multi_case}_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        endforeach()
        if(XRFG_TEST_RIFE_GPU)
            foreach(rife_case rife-luke2 rife-luke2-director rife-luke2-buffer3 rife-luke2-buffer3-director rife-overlap3 rife-overlap3-director rife-overlap4 rife-overlap4-director rife-overlap3-retire rife-overlap3-retire-director rife-overlap4-retire rife-overlap4-retire-director rife-luke3 rife-luke4 rife-luke3-director rife-luke4-director rife-luke3-fast-buffer3 rife-luke4-fast-buffer3 rife-luke3-fast-buffer3-director rife-luke4-fast-buffer3-director rife-luke-switch rife-luke-switch-director rife2 rife3 rife4 rife-tail3 rife-tail4 rife-tail3-fast-buffer3 rife-tail4-fast-buffer3 rife-report rife-replay rife-switch rife-switch-director rife-switch-fast rife-switch-fast-director)
                add_test(NAME xrfg_private_${rife_case}_gpu COMMAND xrfg_private_runtime_layer_tests ${rife_case})
                set_tests_properties(xrfg_private_${rife_case}_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
            endforeach()
        endif()
        target_include_directories(xrfg_private_runtime_layer_tests PRIVATE include "${XRFG_OPENXR_SDK_ROOT}/include")
        target_compile_features(xrfg_private_runtime_layer_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_private_runtime_layer_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN XR_USE_GRAPHICS_API_D3D11 XR_USE_GRAPHICS_API_D3D12 XR_USE_PLATFORM_WIN32 OFXR_PROVIDER_API_EXPORTS)
        target_link_libraries(xrfg_private_runtime_layer_tests PRIVATE xrfg_core xrfg_d3d12_history xrfg_bridge_flight_logger xrfg_fps_overlay xrfg_implicit_layer psapi xrfg_frame_capture)
        # This harness embeds the shipping layer in its EXE. Providers must sit
        # beside that EXE, just as they sit beside the packaged runtime DLL.
        foreach(provider "${XRFG_FSR_RUNTIME}" "${XRFG_DLSSG_RUNTIME}" "${XRFG_AFW_RUNTIME}")
            add_custom_command(TARGET xrfg_private_runtime_layer_tests POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${provider}"
                    "$<TARGET_FILE_DIR:xrfg_private_runtime_layer_tests>/")
        endforeach()
        foreach(route IN ITEMS luke-shared-budget luke-unshared-budget outlaws-budget outlaws-unshared-budget off-pacing-session benchmark-sequence metrics-toggle-solo-luke-d11-ref metrics-toggle-solo-luke-d11-new metrics-toggle-solo-luke-d11-djules metrics-toggle-solo-luke-d11-fidelity metrics-no-origin-new metrics-no-origin-d11-ref framework-session metrics-deep-solo-djules metrics-deep-solo-dlssg metrics-deep-toggle-solo-djules metrics-deep-toggle-solo-dlssg metrics-solo-luke-d11-ref metrics-solo-luke-d11-new metrics-solo-luke-d11-djules metrics-solo-luke-d11-fidelity scope metrics-solo-ref metrics-solo-new metrics-solo-djules metrics-solo-fidelity metrics-solo-fsr metrics-solo-hybrid metrics-solo-dlssg metrics-solo-djules3 metrics-solo-dlssg3 metrics-solo-ref-11 metrics-solo-new-11 metrics-solo-djules-11 metrics-solo-fidelity-11 metrics-solo-fsr-11 metrics-solo-hybrid-11 metrics-solo-dlssg-11 metrics-solo-d11-ref metrics-solo-d11-new metrics-solo-d11-djules metrics-solo-d11-fidelity solo-pooled-ref solo-pooled-new solo-pooled-djules solo-pooled-fidelity solo-pooled-fsr solo-pooled-hybrid solo-pooled-dlssg solo-pooled-djules3 solo-pooled-dlssg3 blocked-solo-ref blocked-solo-new blocked-solo-djules blocked-solo-fidelity blocked-solo-fsr blocked-solo-hybrid blocked-solo-dlssg blocked-solo-djules3 blocked-solo-dlssg3 metrics-toggle-solo-new metrics-toggle-solo-djules metrics-toggle-solo-fidelity metrics-toggle-solo-fsr metrics-toggle-solo-hybrid metrics-toggle-solo-dlssg metrics-toggle-solo-djules3 metrics-canonical-dlssg metrics-canonical-dlssg-11 metrics-canonical-dlssg3 metrics-pooled-new metrics-new-11 metrics-djules-11 metrics-ref metrics-new metrics-djules metrics-fidelity metrics-fsr metrics-hybrid metrics-dlssg metrics-djules3 metrics-dlssg3 metrics-d11-new unpooled-new pooled-ref pooled-new pooled-djules pooled-fidelity pooled-fsr pooled-hybrid pooled-dlssg pooled-djules3 pooled-dlssg3 pooled-switch ref new djules fidelity fsr hybrid dlssg djules3 dlssg3 d11-ref d11-new d11-djules d11-fidelity new-01 new-10 new-11 switch separate-ref separate-new separate-fidelity separate-fsr separate-hybrid separate-dlssg session memory)
            add_test(NAME xrfg_private_runtime_${route}_gpu COMMAND xrfg_private_runtime_layer_tests ${route})
            set_tests_properties(xrfg_private_runtime_${route}_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        endforeach()
        foreach(route buffer-solo-djules3 buffer-solo-luke-d11-new buffer-solo-fsr large-session large-framework-session large-force-steamvr-vdxr-session large-vdxr-legacy-session force-vdxr-steamvr-session force-steamvr-vdxr-session other-session vdxr-legacy-session vdxr-framework-session vdxr-ref vdxr-new vdxr-djules vdxr-fidelity vdxr-fsr vdxr-hybrid vdxr-dlssg vdxr-djules3 vdxr-solo-ref vdxr-solo-new vdxr-solo-fidelity vdxr-solo-djules vdxr-solo-fsr vdxr-solo-hybrid vdxr-solo-dlssg vdxr-luke-d11-ref vdxr-luke-d11-new vdxr-luke-d11-djules vdxr-luke-d11-fidelity)
            add_test(NAME xrfg_private_runtime_${route}_gpu COMMAND xrfg_private_runtime_layer_tests ${route})
            set_tests_properties(xrfg_private_runtime_${route}_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        endforeach()
        target_include_directories(xrfg_three_slot_d3d12_tests PRIVATE include "${XRFG_OPENXR_SDK_ROOT}/include")
        target_compile_features(xrfg_three_slot_d3d12_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_three_slot_d3d12_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
            XR_USE_GRAPHICS_API_D3D11 XR_USE_GRAPHICS_API_D3D12 XR_USE_PLATFORM_WIN32 OFXR_PROVIDER_API_EXPORTS)
        target_link_libraries(xrfg_three_slot_d3d12_tests PRIVATE xrfg_core xrfg_d3d12_history
            xrfg_bridge_flight_logger xrfg_fps_overlay xrfg_implicit_layer psapi xrfg_frame_capture)
        # A separate physical executable directory deliberately omits the
        # DLSS-G provider. NGX really refuses this route; no GPU failure shim.
        add_custom_command(TARGET xrfg_three_slot_d3d12_tests POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:xrfg_three_slot_d3d12_tests>/provider-missing"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:xrfg_three_slot_d3d12_tests>"
                "$<TARGET_FILE_DIR:xrfg_three_slot_d3d12_tests>/provider-missing/$<TARGET_FILE_NAME:xrfg_three_slot_d3d12_tests>")
        add_test(NAME xrfg_three_slot_d3d12_split COMMAND xrfg_three_slot_d3d12_tests)
        add_test(NAME xrfg_three_slot_d3d12_capture_busy COMMAND xrfg_three_slot_d3d12_tests capture-busy)
        add_test(NAME xrfg_static_projection_d3d12 COMMAND xrfg_three_slot_d3d12_tests static-projection)
        set_tests_properties(xrfg_static_projection_d3d12 PROPERTIES ENVIRONMENT "XRFG_TEST_WARP=1" TIMEOUT 60)
        foreach(shape normal fast timeout)
            add_test(NAME xrfg_vdxr_worker_backpressure_${shape}_gpu COMMAND xrfg_three_slot_d3d12_tests worker-busy-${shape})
            set_tests_properties(xrfg_vdxr_worker_backpressure_${shape}_gpu PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
        endforeach()
        add_test(NAME xrfg_composition_failure_diagnostics COMMAND xrfg_three_slot_d3d12_tests composition-failures)
        add_test(NAME xrfg_djules_prefer_readiness_direct_gpu COMMAND xrfg_three_slot_d3d12_tests deep-readiness-direct-output)
        add_test(NAME xrfg_djules_prefer_switch_direct_gpu COMMAND xrfg_three_slot_d3d12_tests deep-switch-direct-output)
        set_tests_properties(xrfg_djules_prefer_readiness_direct_gpu xrfg_djules_prefer_switch_direct_gpu PROPERTIES TIMEOUT 60)
        add_test(NAME xrfg_ram_timing_d3d12 COMMAND xrfg_three_slot_d3d12_tests ram)
        add_test(NAME xrfg_three_slot_d3d12_array COMMAND xrfg_three_slot_d3d12_tests array)
        add_test(NAME xrfg_legacy_nvidia_queue_gpu COMMAND xrfg_three_slot_d3d12_tests legacy-queue)
        add_test(NAME xrfg_legacy_nvidia_queue_vdxr_gpu COMMAND xrfg_three_slot_d3d12_tests legacy-queue-vdxr)
        add_test(NAME xrfg_legacy_nvidia_queue_slow_gpu COMMAND xrfg_three_slot_d3d12_tests legacy-queue-slow)
        add_test(NAME xrfg_legacy_nvidia_early_current_gpu COMMAND xrfg_three_slot_d3d12_tests legacy-queue-early-b)
        add_test(NAME xrfg_new_nvidia_midpoint_cadence_gpu COMMAND xrfg_three_slot_d3d12_tests midpoint-cadence)
        add_test(NAME xrfg_fsr_inline_missing_guides COMMAND xrfg_three_slot_d3d12_tests fsr-inline-wait)
        add_test(NAME xrfg_fsr_post_hud_contract
            COMMAND "${CMAKE_COMMAND}"
                "-DXRFG_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/fsr_post_hud_contract.cmake")
        if(EXISTS "${XRFG_FSR_RUNTIME}")
            add_custom_command(TARGET xrfg_three_slot_d3d12_tests POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${XRFG_FSR_RUNTIME}"
                    "$<TARGET_FILE_DIR:xrfg_three_slot_d3d12_tests>/ofxr_amd_fidelityfx_framegeneration_dx12.dll")
            add_test(NAME xrfg_fsr_inline_gpu COMMAND xrfg_three_slot_d3d12_tests fsr-inline)
            add_test(NAME xrfg_fsr_packed_inline_gpu COMMAND xrfg_three_slot_d3d12_tests fsr-packed)
            add_test(NAME xrfg_fsr_packed_queue_gpu COMMAND xrfg_three_slot_d3d12_tests fsr-queue-packed)
            set_tests_properties(xrfg_fsr_packed_inline_gpu xrfg_fsr_packed_queue_gpu PROPERTIES TIMEOUT 60)
            add_test(NAME xrfg_lower_vram_new_gpu COMMAND xrfg_three_slot_d3d12_tests lower-vram)
            add_test(NAME xrfg_direct_output_new_gpu COMMAND xrfg_three_slot_d3d12_tests direct-output)
            add_test(NAME xrfg_lower_vram_legacy_gpu COMMAND xrfg_three_slot_d3d12_tests legacy-queue-lower-vram)
            add_test(NAME xrfg_lower_vram_fidelityfx_gpu COMMAND xrfg_three_slot_d3d12_tests fidelityfx-lower-vram)
            add_test(NAME xrfg_lower_vram_fsr_gpu COMMAND xrfg_three_slot_d3d12_tests fsr-queue-lower-vram)
            set_tests_properties(xrfg_lower_vram_new_gpu xrfg_direct_output_new_gpu xrfg_lower_vram_legacy_gpu xrfg_lower_vram_fidelityfx_gpu xrfg_lower_vram_fsr_gpu PROPERTIES TIMEOUT 60)
            if(XRFG_TEST_NVIDIA_ROUTE STREQUAL "djules")
                add_test(NAME xrfg_direct_output_3x_gpu COMMAND xrfg_three_slot_d3d12_tests triple-core-direct-output)
                add_test(NAME xrfg_direct_output_3x_inline_gpu COMMAND xrfg_three_slot_d3d12_tests triple-inline-direct-output)
                set_tests_properties(xrfg_direct_output_3x_gpu xrfg_direct_output_3x_inline_gpu PROPERTIES TIMEOUT 60)
            endif()
            add_test(NAME xrfg_fsr_stereo_guard_inline_gpu COMMAND xrfg_three_slot_d3d12_tests fsr-stereo-guard)
            add_test(NAME xrfg_fsr_stereo_guard_pipelined_gpu COMMAND xrfg_three_slot_d3d12_tests fsr-queue-stereo-guard)
            set_tests_properties(xrfg_fsr_stereo_guard_inline_gpu xrfg_fsr_stereo_guard_pipelined_gpu PROPERTIES TIMEOUT 60)
            add_test(NAME xrfg_fsr_steamvr_queue_gpu COMMAND xrfg_three_slot_d3d12_tests fsr-queue)
            add_test(NAME xrfg_fsr_steamvr_queue_slow_gpu COMMAND xrfg_three_slot_d3d12_tests fsr-queue-slow)
            add_test(NAME xrfg_fsr_steamvr_queue_switch_gpu COMMAND xrfg_three_slot_d3d12_tests fsr-queue-switch)
            add_test(NAME xrfg_fsr_steamvr_queue_pending_gpu COMMAND xrfg_three_slot_d3d12_tests fsr-queue-gpu-pending)
            set_tests_properties(xrfg_fsr_inline_gpu PROPERTIES TIMEOUT 60)
        endif()
        set_tests_properties(xrfg_fsr_inline_missing_guides PROPERTIES TIMEOUT 60)
        add_test(NAME xrfg_capture_gap_d3d12_split COMMAND xrfg_three_slot_d3d12_tests gap-split)
        add_test(NAME xrfg_capture_gap_d3d12_array COMMAND xrfg_three_slot_d3d12_tests gap-array)
        set_tests_properties(xrfg_capture_gap_d3d11 xrfg_capture_gap_d3d12_split xrfg_capture_gap_d3d12_array PROPERTIES TIMEOUT 30)
        add_test(NAME xrfg_three_slot_d3d12_repeated_eye COMMAND xrfg_three_slot_d3d12_tests repeat)
        add_test(NAME xrfg_three_slot_d3d12_promotion_split COMMAND xrfg_three_slot_d3d12_tests promotion-split)
        add_test(NAME xrfg_three_slot_d3d12_promotion_array COMMAND xrfg_three_slot_d3d12_tests promotion-array)
        set_tests_properties(xrfg_three_slot_d3d12_split xrfg_three_slot_d3d12_array
            xrfg_three_slot_d3d12_repeated_eye xrfg_three_slot_d3d12_promotion_split
            xrfg_three_slot_d3d12_promotion_array PROPERTIES TIMEOUT 60)

        add_executable(xrfg_layer_smoke tests/layer_smoke.cpp)
        add_library(xrfg_optiscaler_bootstrap_stub SHARED tests/optiscaler_bootstrap_stub.cpp)
        add_executable(xrfg_optiscaler_bootstrap_tests tests/optiscaler_bootstrap_tests.cpp)
        add_executable(xrfg_autonomous_provider_api_tests tests/provider_api_tests.cpp)
        target_include_directories(xrfg_autonomous_provider_api_tests PRIVATE include)
        target_compile_features(xrfg_autonomous_provider_api_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_autonomous_provider_api_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME xrfg_autonomous_provider_api_tests
            COMMAND xrfg_autonomous_provider_api_tests ${XRFG_TEST_LAYER_DLL})
        foreach(target xrfg_optiscaler_bootstrap_stub xrfg_optiscaler_bootstrap_tests)
            target_include_directories(${target} PRIVATE "${XRFG_OPENXR_SDK_ROOT}/include")
            target_compile_features(${target} PRIVATE cxx_std_20)
            target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
            if(MSVC)
                target_compile_options(${target} PRIVATE /W4 /permissive- /EHsc)
            endif()
        endforeach()
        add_dependencies(xrfg_optiscaler_bootstrap_tests xrfg_optiscaler_bootstrap_stub XR_APILAYER_XRFrameBridge_diagnostic)
        target_link_libraries(xrfg_optiscaler_bootstrap_stub PRIVATE psapi)
        foreach(mode success incompatible no-capability bad-size bad-version identity-seh
                activation-failure activation-seh failure seh bad-interface missing-callback foreign-callback)
            add_test(NAME xrfg_optiscaler_bootstrap_${mode}
                COMMAND xrfg_optiscaler_bootstrap_tests ${XRFG_TEST_LAYER_DLL}
                    $<TARGET_FILE:xrfg_optiscaler_bootstrap_stub> ${mode})
            set_tests_properties(xrfg_optiscaler_bootstrap_${mode} PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        endforeach()
        add_test(NAME xrfg_optiscaler_bootstrap_process_exclusion COMMAND "${CMAKE_COMMAND}"
            "-DTEST=$<TARGET_FILE:xrfg_optiscaler_bootstrap_tests>" "-DLAYER=${XRFG_TEST_LAYER_DLL}"
            "-DHOST=$<TARGET_FILE:xrfg_optiscaler_bootstrap_stub>"
            "-DSCRATCH=${CMAKE_CURRENT_BINARY_DIR}/bootstrap-process-exclusion"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/bootstrap_process_exclusion.cmake")
        target_include_directories(xrfg_layer_smoke PRIVATE
            "${XRFG_OPENXR_SDK_ROOT}/include")
        target_compile_features(xrfg_layer_smoke PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(xrfg_layer_smoke PRIVATE /W4 /permissive- /EHsc)
            target_compile_definitions(xrfg_layer_smoke PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        endif()
        add_test(
            NAME xrfg_layer_negotiation
            COMMAND xrfg_layer_smoke ${XRFG_TEST_LAYER_DLL})
        add_test(NAME xrfg_layer_process_exclusion COMMAND "${CMAKE_COMMAND}"
            "-DSMOKE=$<TARGET_FILE:xrfg_layer_smoke>" "-DLAYER=${XRFG_TEST_LAYER_DLL}"
            "-DSCRATCH=${CMAKE_CURRENT_BINARY_DIR}/process-exclusion-fixture"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/layer_process_exclusion.cmake")

        add_test(NAME xrfg_layer_projection_eyes
            COMMAND "${CMAKE_COMMAND}"
                "-DLAYER_DLL=${XRFG_TEST_LAYER_DLL}"
                "-DCALL_CHAIN=$<TARGET_FILE:xrfg_layer_call_chain>"
                "-DENABLED_INI=${CMAKE_CURRENT_SOURCE_DIR}/tests/ofxr_bridge_logging_enabled.ini"
                "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/projection-eyes"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/layer_projection_eyes.cmake")
        set_tests_properties(xrfg_layer_projection_eyes PROPERTIES TIMEOUT 60)
        add_executable(xrfg_layer_call_chain tests/layer_call_chain.cpp)
        target_include_directories(xrfg_layer_call_chain PRIVATE
            "${XRFG_OPENXR_SDK_ROOT}/include")
        target_compile_features(xrfg_layer_call_chain PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(xrfg_layer_call_chain PRIVATE /W4 /permissive- /EHsc)
            target_compile_definitions(xrfg_layer_call_chain PRIVATE
                NOMINMAX
                WIN32_LEAN_AND_MEAN
                XR_USE_GRAPHICS_API_D3D11
                XR_USE_GRAPHICS_API_D3D12
                XR_USE_PLATFORM_WIN32)
        endif()
        target_link_libraries(xrfg_layer_call_chain PRIVATE d3d11 d3d12 dxgi)
        foreach(mode inverted-fov d3d11-inverted-fov)
            add_test(NAME xrfg_layer_${mode} COMMAND xrfg_layer_call_chain
                ${XRFG_TEST_LAYER_DLL}
                "${CMAKE_CURRENT_BINARY_DIR}/xrfg-${mode}.log" ${mode})
        endforeach()
        add_dependencies(xrfg_layer_call_chain XR_APILAYER_XRFrameBridge_diagnostic)
        add_executable(xrfg_layer_manual_disarm_tests tests/layer_manual_disarm_tests.cpp)
        target_include_directories(xrfg_layer_manual_disarm_tests PRIVATE "${XRFG_OPENXR_SDK_ROOT}/include")
        target_link_libraries(xrfg_layer_manual_disarm_tests PRIVATE xrfg_implicit_layer d3d11 d3d12 dxgi)
        target_compile_definitions(xrfg_layer_manual_disarm_tests PRIVATE
            NOMINMAX WIN32_LEAN_AND_MEAN XR_USE_GRAPHICS_API_D3D11 XR_USE_GRAPHICS_API_D3D12 XR_USE_PLATFORM_WIN32)
        if(MSVC)
            target_compile_options(xrfg_layer_manual_disarm_tests PRIVATE /W4 /permissive- /EHsc)
        endif()
        add_dependencies(xrfg_layer_manual_disarm_tests XR_APILAYER_XRFrameBridge_diagnostic)
        add_test(NAME xrfg_eye_frame_metadata COMMAND xrfg_layer_manual_disarm_tests
            ${XRFG_TEST_LAYER_DLL} eye-metadata)
        add_test(NAME xrfg_eye_frame_metadata_native COMMAND xrfg_layer_manual_disarm_tests
            ${XRFG_TEST_LAYER_DLL} eye-metadata-native)
        set_tests_properties(xrfg_eye_frame_metadata xrfg_eye_frame_metadata_native PROPERTIES TIMEOUT 30)
        foreach(mode inline d3d11 steamvr flight)
            add_test(NAME xrfg_manual_disarm_${mode} COMMAND xrfg_layer_manual_disarm_tests
                ${XRFG_TEST_LAYER_DLL} ${mode})
            set_tests_properties(xrfg_manual_disarm_${mode} PROPERTIES TIMEOUT 30)
        endforeach()
        foreach(marker on off hidden)
            add_test(NAME xrfg_layer_marker_d3d11_${marker} COMMAND xrfg_layer_manual_disarm_tests
                ${XRFG_TEST_LAYER_DLL} d3d11 ${marker})
            set_tests_properties(xrfg_layer_marker_d3d11_${marker} PROPERTIES TIMEOUT 30)
        endforeach()
        add_test(
            NAME xrfg_layer_call_chain
            COMMAND xrfg_layer_call_chain
                ${XRFG_TEST_LAYER_DLL}
                "${CMAKE_CURRENT_BINARY_DIR}/xrfg-layer-call-chain-test.log")
        add_test(NAME xrfg_layer_acquire_ahead
            COMMAND "${CMAKE_COMMAND}"
                "-DLAYER_DLL=${XRFG_TEST_LAYER_DLL}"
                "-DCALL_CHAIN=$<TARGET_FILE:xrfg_layer_call_chain>"
                "-DENABLED_INI=${CMAKE_CURRENT_SOURCE_DIR}/tests/ofxr_bridge_logging_enabled.ini"
                "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/d02-acquire-ahead"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/layer_acquire_ahead.cmake")
        add_test(
            NAME xrfg_layer_presenter_swapchain_lifetime
            COMMAND xrfg_layer_call_chain
                ${XRFG_TEST_LAYER_DLL}
                "${CMAKE_CURRENT_BINARY_DIR}/xrfg-layer-presenter-swapchain-lifetime.log"
                flight-destroy-swapchain)
        add_test(
            NAME xrfg_layer_presenter_space_lifetime
            COMMAND xrfg_layer_call_chain
                ${XRFG_TEST_LAYER_DLL}
                "${CMAKE_CURRENT_BINARY_DIR}/xrfg-layer-presenter-space-lifetime.log"
                steamvr-destroy-space)

        add_test(
            NAME xrfg_layer_split_eye_call_chain
            COMMAND xrfg_layer_call_chain
                ${XRFG_TEST_LAYER_DLL}
                "${CMAKE_CURRENT_BINARY_DIR}/xrfg-layer-split-eye-call-chain-test.log"
                split-eye)

        add_test(
            NAME xrfg_layer_cropped_split_eye_call_chain
            COMMAND xrfg_layer_call_chain
                ${XRFG_TEST_LAYER_DLL}
                "${CMAKE_CURRENT_BINARY_DIR}/xrfg-layer-cropped-split-eye-call-chain-test.log"
                cropped-split-eye)

        add_test(
            NAME xrfg_layer_double_wide_call_chain
            COMMAND xrfg_layer_call_chain
                ${XRFG_TEST_LAYER_DLL}
                "${CMAKE_CURRENT_BINARY_DIR}/xrfg-layer-double-wide-call-chain-test.log"
                double-wide)

        add_test(
            NAME xrfg_layer_d3d11_interop
            COMMAND xrfg_layer_call_chain
                ${XRFG_TEST_LAYER_DLL}
                "${CMAKE_CURRENT_BINARY_DIR}/xrfg-layer-d3d11-interop-test.log"
                d3d11-interop)

        add_test(
            NAME xrfg_layer_d3d11_double_wide
            COMMAND xrfg_layer_call_chain
                ${XRFG_TEST_LAYER_DLL}
                "${CMAKE_CURRENT_BINARY_DIR}/xrfg-layer-d3d11-double-wide-test.log"
                d3d11-double-wide)

        add_test(
            NAME xrfg_layer_steamvr_inline
            COMMAND xrfg_layer_call_chain
                ${XRFG_TEST_LAYER_DLL}
                "${CMAKE_CURRENT_BINARY_DIR}/xrfg-layer-steamvr-inline-test.log"
                steamvr-inline)

        add_test(
            NAME xrfg_layer_steamvr_presenter_transition
            COMMAND xrfg_layer_call_chain
                ${XRFG_TEST_LAYER_DLL}
                "${CMAKE_CURRENT_BINARY_DIR}/xrfg-layer-steamvr-presenter-test.log"
                steamvr-presenter)

        add_test(
            NAME xrfg_layer_pipelined_presenter
            COMMAND xrfg_layer_call_chain
                ${XRFG_TEST_LAYER_DLL}
                "${CMAKE_CURRENT_BINARY_DIR}/xrfg-layer-pipelined-presenter-test.log"
                flight-simulator)

        add_test(
            NAME xrfg_layer_native_time_rewrite
            COMMAND xrfg_layer_call_chain
                ${XRFG_TEST_LAYER_DLL}
                "${CMAKE_CURRENT_BINARY_DIR}/xrfg-layer-native-time-rewrite-test.log"
                native-time-rewrite)

        add_test(
            NAME xrfg_layer_flight_logging
            COMMAND "${CMAKE_COMMAND}"
                "-DLAYER_DLL=${XRFG_TEST_LAYER_DLL}"
                "-DCALL_CHAIN=$<TARGET_FILE:xrfg_layer_call_chain>"
                "-DENABLED_INI=${CMAKE_CURRENT_SOURCE_DIR}/tests/ofxr_bridge_logging_enabled.ini"
                "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/flight-logging-contract"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/layer_flight_logging.cmake")

        add_test(
            NAME xrfg_layer_d3d11_interop_logging
            COMMAND "${CMAKE_COMMAND}"
                "-DLAYER_DLL=${XRFG_TEST_LAYER_DLL}"
                "-DCALL_CHAIN=$<TARGET_FILE:xrfg_layer_call_chain>"
                "-DENABLED_INI=${CMAKE_CURRENT_SOURCE_DIR}/tests/ofxr_bridge_logging_enabled.ini"
                "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/d3d11-interop-logging-contract"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/layer_d3d11_interop_logging.cmake")

        add_executable(xrfg_luke_depth_gpu_tests tests/luke_depth_gpu_tests.cpp)
        add_executable(xrfg_luke_vulkan_interop_tests tests/luke_vulkan_interop_tests.cpp src/d3d12/luke_color_origin.cpp)
        target_include_directories(xrfg_luke_vulkan_interop_tests PRIVATE include "${XRFG_VULKAN_INCLUDE_DIR}" "${XRFG_DLSS_SDK_ROOT}/include")
        target_compile_definitions(xrfg_luke_vulkan_interop_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_compile_features(xrfg_luke_vulkan_interop_tests PRIVATE cxx_std_20)
        target_link_libraries(xrfg_luke_vulkan_interop_tests PRIVATE d3d12 dxgi xrfg_bridge_flight_logger
            "${XRFG_DEPENDENCY_ROOT}/Vulkan/vulkan-1.lib")
        add_test(NAME xrfg_luke_vulkan_interop COMMAND xrfg_luke_vulkan_interop_tests)
        set_tests_properties(xrfg_luke_vulkan_interop PROPERTIES TIMEOUT 25)
        target_include_directories(xrfg_luke_depth_gpu_tests PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}/generated-shaders")
        target_link_libraries(xrfg_luke_depth_gpu_tests PRIVATE d3d12 dxgi)
        target_compile_features(xrfg_luke_depth_gpu_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_luke_depth_gpu_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_dependencies(xrfg_luke_depth_gpu_tests xrfg_implicit_layer xrfg_d3d12_history)
        add_test(NAME xrfg_luke_depth_gpu COMMAND xrfg_luke_depth_gpu_tests)
        add_test(NAME xrfg_luke_depth_hardware COMMAND xrfg_luke_depth_gpu_tests hardware)
        add_executable(xrfg_d3d12_history_tests tests/d3d12_history_tests.cpp)
        add_test(NAME xrfg_uevr_osr_inflight_gpu COMMAND xrfg_d3d12_history_tests uevr-osr-inflight)
        set_tests_properties(xrfg_uevr_osr_inflight_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        add_test(NAME xrfg_independent_streamed_optical_gpu COMMAND xrfg_d3d12_history_tests independent-streamed-optical)
        add_test(NAME xrfg_independent_fidelity_overlap_gpu COMMAND xrfg_d3d12_history_tests independent-fidelity-overlap)
        add_test(NAME xrfg_independent_optical_ready_gpu COMMAND xrfg_d3d12_history_tests independent-optical-ready)
        add_test(NAME xrfg_array_stereo_guides COMMAND xrfg_d3d12_history_tests array-stereo-guides)
        set_tests_properties(xrfg_array_stereo_guides PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        add_test(NAME xrfg_hdr_swapchain_formats COMMAND xrfg_d3d12_history_tests hdr-swapchain-formats)
        set_tests_properties(xrfg_hdr_swapchain_formats PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        add_test(NAME xrfg_adaptive_history_memory COMMAND xrfg_d3d12_history_tests adaptive-history)
        set_tests_properties(xrfg_adaptive_history_memory PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        add_test(NAME xrfg_synthesis_memory_lifecycle COMMAND xrfg_d3d12_history_tests memory-lifecycle)
        set_tests_properties(xrfg_synthesis_memory_lifecycle PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        add_executable(xrfg_dlss_snapshot_lifetime_tests tests/dlss_snapshot_lifetime_tests.cpp)
        target_include_directories(xrfg_dlss_snapshot_lifetime_tests PRIVATE include)
        target_compile_features(xrfg_dlss_snapshot_lifetime_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_dlss_snapshot_lifetime_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(xrfg_dlss_snapshot_lifetime_tests PRIVATE xrfg_d3d12_history d3d12 dxgi)
        add_test(NAME xrfg_dlss_snapshot_lifetime_gpu COMMAND xrfg_dlss_snapshot_lifetime_tests)
        add_test(NAME xrfg_dlss_snapshot_history_pressure COMMAND xrfg_dlss_snapshot_lifetime_tests history-pressure)
        add_test(NAME xrfg_rdr2_guide_pool COMMAND xrfg_dlss_snapshot_lifetime_tests rdr2-pool)
        add_test(NAME xrfg_rdr2_guide_rejection_reuse COMMAND xrfg_dlss_snapshot_lifetime_tests rdr2-rejection)
        set_tests_properties(xrfg_rdr2_guide_pool xrfg_rdr2_guide_rejection_reuse PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        add_test(NAME xrfg_dlss_snapshot_lifetime_warp COMMAND xrfg_dlss_snapshot_lifetime_tests warp)
        set_tests_properties(xrfg_dlss_snapshot_lifetime_gpu xrfg_dlss_snapshot_lifetime_warp xrfg_dlss_snapshot_history_pressure
            PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        add_test(NAME xrfg_synthesis_init_diagnostics COMMAND xrfg_d3d12_history_tests init-diagnostics)
        add_test(NAME xrfg_aer_unused_current COMMAND xrfg_d3d12_history_tests aer-unused-current)
        set_tests_properties(xrfg_aer_unused_current PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        set_tests_properties(xrfg_synthesis_init_diagnostics PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_independent_projection_queues COMMAND xrfg_d3d12_history_tests independent-projection-queues)
        set_tests_properties(xrfg_independent_projection_queues PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
        add_test(NAME xrfg_luke_deferred_flow_copy COMMAND xrfg_d3d12_history_tests copy-deferred)
        add_test(NAME xrfg_luke_ordered_history COMMAND xrfg_d3d12_history_tests ordered-history)
        set_tests_properties(xrfg_luke_ordered_history PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        set_tests_properties(xrfg_luke_deferred_flow_copy PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_executable(xrfg_luke_ofxr_performance_probe tests/luke_ofxr_performance_probe.cpp)
        add_test(NAME xrfg_luke_quarter_flow_quality COMMAND xrfg_luke_ofxr_performance_probe quarter-quality)
        set_tests_properties(xrfg_luke_quarter_flow_quality PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        target_include_directories(xrfg_luke_ofxr_performance_probe PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}/generated-shaders" "${XRFG_DLSS_SDK_ROOT}/include")
        target_compile_features(xrfg_luke_ofxr_performance_probe PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_luke_ofxr_performance_probe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(xrfg_luke_ofxr_performance_probe PRIVATE xrfg_d3d12_history d3d12 dxgi)

        add_executable(xrfg_afw_terminal_capture_tests tests/afw_terminal_capture_tests.cpp)
        add_executable(xrfg_luke_queue_isolation_tests tests/luke_queue_isolation_tests.cpp)
        target_include_directories(xrfg_luke_queue_isolation_tests PRIVATE include)
        target_compile_definitions(xrfg_luke_queue_isolation_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_compile_features(xrfg_luke_queue_isolation_tests PRIVATE cxx_std_20)
        target_link_libraries(xrfg_luke_queue_isolation_tests PRIVATE xrfg_d3d12_history d3d11 d3d12 dxgi)
        add_test(NAME xrfg_luke_queue_isolation COMMAND xrfg_luke_queue_isolation_tests)
        set_tests_properties(xrfg_luke_queue_isolation PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE)
        target_include_directories(xrfg_afw_terminal_capture_tests PRIVATE include)
        target_compile_definitions(xrfg_afw_terminal_capture_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_compile_features(xrfg_afw_terminal_capture_tests PRIVATE cxx_std_20)
        target_link_libraries(xrfg_afw_terminal_capture_tests PRIVATE xrfg_d3d12_history d3d11 d3d12 dxgi)
        add_test(NAME xrfg_afw_terminal_capture COMMAND xrfg_afw_terminal_capture_tests)
        set_tests_properties(xrfg_afw_terminal_capture PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        target_include_directories(xrfg_d3d12_history_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated-shaders")
        target_include_directories(xrfg_d3d12_history_tests PRIVATE include)
        target_include_directories(xrfg_d3d12_history_tests PRIVATE "${XRFG_DLSS_SDK_ROOT}/include")
        target_link_libraries(xrfg_d3d12_history_tests PRIVATE
            xrfg_d3d12_history
            d3d12
            dxgi)
        target_compile_features(xrfg_d3d12_history_tests PRIVATE cxx_std_20)
        if(XRFG_TEST_RIFE_GPU)
            add_executable(xrfg_rife_tensorrt_status_tests tests/rife_tensorrt_status_tests.cpp)
            target_include_directories(xrfg_rife_tensorrt_status_tests PRIVATE include
                "${CMAKE_CURRENT_BINARY_DIR}/generated-shaders" "${XRFG_DLSS_SDK_ROOT}/include")
            target_compile_features(xrfg_rife_tensorrt_status_tests PRIVATE cxx_std_20)
            target_compile_definitions(xrfg_rife_tensorrt_status_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
            target_link_libraries(xrfg_rife_tensorrt_status_tests PRIVATE xrfg_d3d12_history d3d12 dxgi)
            set(XRFG_TEST_RIFE_RUNTIME "" CACHE PATH "Isolated portable RIFE runtime for integration tests")
            if(XRFG_TEST_RIFE_RUNTIME)
                add_test(NAME xrfg_rife_vulkan_installer_python COMMAND "${XRFG_TEST_RIFE_RUNTIME}/python/python.exe"
                    -I -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/rife_vulkan_installer_tests.py")
                add_test(NAME xrfg_rife_vulkan_precision_python COMMAND "${XRFG_TEST_RIFE_RUNTIME}/python/python.exe"
                    -I -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/rife_vulkan_precision_tests.py")
                add_test(NAME xrfg_rife_vulkan_packaging_python COMMAND "${XRFG_TEST_RIFE_RUNTIME}/python/python.exe"
                    -I -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/rife_packaging_tests.py")
                add_test(NAME xrfg_rife_runtime_switch_python COMMAND "${XRFG_TEST_RIFE_RUNTIME}/python/python.exe"
                    -I -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/rife_switch_tests.py")
                add_test(NAME xrfg_rife_worker_lifetime_python COMMAND "${XRFG_TEST_RIFE_RUNTIME}/python/python.exe"
                    -I -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/rife_worker_lifetime_tests.py")
                add_test(NAME xrfg_rife_worker_memory_python COMMAND "${XRFG_TEST_RIFE_RUNTIME}/python/python.exe"
                    -I -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/rife_worker_memory_tests.py")
                add_test(NAME xrfg_rife_trt_python COMMAND "${XRFG_TEST_RIFE_RUNTIME}/python/python.exe"
                    -I -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/rife_trt_python_tests.py")
                add_test(NAME xrfg_rife_runtime_setup COMMAND "${XRFG_TEST_RIFE_RUNTIME}/python/python.exe"
                    -I -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/rife_runtime_setup_tests.py")
                add_test(NAME xrfg_rife_tensorrt_status COMMAND xrfg_rife_tensorrt_status_tests
                    "${XRFG_TEST_RIFE_RUNTIME}" "${CMAKE_CURRENT_BINARY_DIR}/rife-tensorrt-status")
                set_tests_properties(xrfg_rife_tensorrt_status PROPERTIES TIMEOUT 340 RUN_SERIAL TRUE)
            endif()
            add_test(NAME xrfg_rife_stereo_gpu COMMAND xrfg_d3d12_history_tests rife)
            add_test(NAME xrfg_rife_async_gpu COMMAND xrfg_d3d12_history_tests rife-async)
            add_test(NAME xrfg_rife_idle_memory_gpu COMMAND xrfg_d3d12_history_tests rife-memory)
            set_tests_properties(xrfg_rife_idle_memory_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
            add_test(NAME xrfg_rife_eye_queue_gpu COMMAND xrfg_d3d12_history_tests rife-eye-queue)
            set_tests_properties(xrfg_rife_eye_queue_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
            add_test(NAME xrfg_rife_multiframe_gpu COMMAND xrfg_d3d12_history_tests rife-multi)
            set_tests_properties(xrfg_rife_multiframe_gpu PROPERTIES TIMEOUT 240 RUN_SERIAL TRUE)
            set_tests_properties(xrfg_rife_stereo_gpu xrfg_rife_async_gpu PROPERTIES TIMEOUT 240 RUN_SERIAL TRUE)
        endif()
        if(MSVC)
            target_compile_options(xrfg_d3d12_history_tests PRIVATE
                /W4 /permissive- /EHsc)
            target_compile_definitions(xrfg_d3d12_history_tests PRIVATE
                NOMINMAX
                WIN32_LEAN_AND_MEAN)
        endif()
        if(XRFG_TEST_NVIDIA_ROUTE STREQUAL "djules")
            add_test(NAME xrfg_djules_extra_output_gpu COMMAND xrfg_d3d12_history_tests djules-extra)
        endif()
        add_test(NAME xrfg_d3d12_history_tests COMMAND xrfg_d3d12_history_tests)
        add_test(NAME xrfg_native_dlssg_unsupported COMMAND xrfg_d3d12_history_tests native-unsupported)
        add_test(NAME xrfg_hybrid_occlusion_wall COMMAND xrfg_d3d12_history_tests aer-guide-occlusion)
        set_tests_properties(xrfg_hybrid_occlusion_wall PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        add_test(NAME xrfg_hybrid_composition_gpu COMMAND xrfg_d3d12_history_tests hybrid)
        add_test(NAME xrfg_pso_gating_and_lazy_cursor_fix COMMAND xrfg_d3d12_history_tests pso-gating)
        set_tests_properties(xrfg_pso_gating_and_lazy_cursor_fix PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        add_test(NAME xrfg_hybrid_hud_gpu COMMAND xrfg_d3d12_history_tests hybrid-hud)
        add_test(NAME xrfg_synthetic_camera_gpu COMMAND xrfg_d3d12_history_tests r19-camera)
        set_tests_properties(xrfg_hybrid_composition_gpu xrfg_hybrid_hud_gpu xrfg_synthetic_camera_gpu
            PROPERTIES RUN_SERIAL TRUE TIMEOUT 180)
        add_test(NAME xrfg_hybrid_depth_slices COMMAND xrfg_d3d12_history_tests hybrid-depth-slices)
        set_tests_properties(xrfg_hybrid_depth_slices PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        add_test(NAME xrfg_native_resized_eye COMMAND xrfg_d3d12_history_tests native-resized-eye)
        set_tests_properties(xrfg_native_resized_eye PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE TIMEOUT 60)
        add_test(NAME xrfg_native_dlssg_output_capture COMMAND xrfg_d3d12_history_tests native-dlssg-capture)
        set_tests_properties(xrfg_native_dlssg_output_capture PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE TIMEOUT 60)
        add_test(NAME xrfg_native_dlssg_dynamic_clip COMMAND xrfg_d3d12_history_tests native-dlssg-dynamic-clip)
        add_test(NAME xrfg_aer_native_dynamic_clip COMMAND xrfg_d3d12_history_tests aer-native-dynamic-clip)
        set_tests_properties(xrfg_native_dlssg_dynamic_clip xrfg_aer_native_dynamic_clip
            PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE TIMEOUT 60)
        add_test(NAME xrfg_packed_game_vectors_warp COMMAND xrfg_d3d12_history_tests packed-game-vectors)
        add_test(NAME xrfg_packed_game_vectors_nvidia COMMAND xrfg_d3d12_history_tests packed-game-vectors nvidia)
        add_test(NAME xrfg_native_dlssg_late_discovery COMMAND "${CMAKE_COMMAND}"
            "-DTEST_EXE=$<TARGET_FILE:xrfg_d3d12_history_tests>"
            "-DFORWARDER=$<TARGET_FILE:xrfg_dlssg_forwarder>"
            "-DPROVIDER=${XRFG_DLSSG_RUNTIME}"
            "-DWORK_ROOT=${CMAKE_CURRENT_BINARY_DIR}/native-late-fixtures"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/native_late_discovery.cmake")
        set_tests_properties(xrfg_packed_game_vectors_warp xrfg_packed_game_vectors_nvidia xrfg_native_dlssg_late_discovery PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE
            ENVIRONMENT "LOCALAPPDATA=${CMAKE_CURRENT_BINARY_DIR}/native-late-test-profile")
        set(XRFG_TEST_LEGACY_DLSSG_PROVIDER "" CACHE FILEPATH "Optional real older game FG provider for compatibility regression")
        if(XRFG_TEST_LEGACY_DLSSG_PROVIDER)
            add_test(NAME xrfg_native_dlssg_core_compat COMMAND "${CMAKE_COMMAND}"
                "-DTEST_EXE=$<TARGET_FILE:xrfg_d3d12_history_tests>"
                "-DFORWARDER=$<TARGET_FILE:xrfg_dlssg_forwarder>"
                "-DPROVIDER=${XRFG_DLSSG_RUNTIME}"
                "-DLEGACY_PROVIDER=${XRFG_TEST_LEGACY_DLSSG_PROVIDER}"
                "-DWORK_ROOT=${CMAKE_CURRENT_BINARY_DIR}/native-core-fixtures"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/native_core_compat.cmake")
            set_tests_properties(xrfg_native_dlssg_core_compat PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE
                ENVIRONMENT "LOCALAPPDATA=${CMAKE_CURRENT_BINARY_DIR}/native-core-test-profile")
        endif()

        add_test(NAME xrfg_luke_protected_guides COMMAND xrfg_d3d12_history_tests protected-guides)
        add_test(NAME xrfg_gta_reset_origins COMMAND ${CMAKE_COMMAND}
            "-DTEST_EXE=$<TARGET_FILE:xrfg_d3d12_history_tests>"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/gta-reset-origins"
            -DTEST_MODE=gta-reset-origins
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_gta_origin_test.cmake")
        set_tests_properties(xrfg_gta_reset_origins PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        add_test(NAME xrfg_gta_origin_continuity_gpu COMMAND ${CMAKE_COMMAND}
            "-DTEST_EXE=$<TARGET_FILE:xrfg_d3d12_history_tests>"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/gta-origin-continuity"
            -DTEST_MODE=gta-origin-continuity
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_gta_origin_test.cmake")
        set_tests_properties(xrfg_gta_origin_continuity_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)




        add_executable(xrfg_vertical_fov_tests tests/vertical_fov_tests.cpp)
        target_include_directories(xrfg_vertical_fov_tests PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}/generated-shaders")
        target_link_libraries(xrfg_vertical_fov_tests PRIVATE xrfg_d3d12_history d3d12 dxgi)
        target_compile_features(xrfg_vertical_fov_tests PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(xrfg_vertical_fov_tests PRIVATE /W4 /permissive- /EHsc)
            target_compile_definitions(xrfg_vertical_fov_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        endif()
        add_test(NAME xrfg_vertical_fov_tests COMMAND xrfg_vertical_fov_tests)
        add_executable(xrfg_synthetic_marker_tests tests/synthetic_marker_tests.cpp)
        target_include_directories(xrfg_synthetic_marker_tests PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}/generated-shaders")
        target_link_libraries(xrfg_synthetic_marker_tests PRIVATE xrfg_d3d12_history d3d12 dxgi)
        target_compile_features(xrfg_synthetic_marker_tests PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(xrfg_synthetic_marker_tests PRIVATE /W4 /permissive- /EHsc)
            target_compile_definitions(xrfg_synthetic_marker_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        endif()
        add_test(NAME xrfg_synthetic_marker_tests COMMAND xrfg_synthetic_marker_tests)

        add_executable(xrfg_nvidia_optical_flow_probe
            tests/nvidia_optical_flow_probe.cpp)
        target_include_directories(xrfg_nvidia_optical_flow_probe PRIVATE
            "${XRFG_NVIDIA_OPTICAL_FLOW_INCLUDE_DIR}")
        target_link_libraries(xrfg_nvidia_optical_flow_probe PRIVATE d3d12 dxgi)
        target_compile_features(xrfg_nvidia_optical_flow_probe PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(xrfg_nvidia_optical_flow_probe PRIVATE
                /W4 /permissive- /EHsc)
            target_compile_definitions(xrfg_nvidia_optical_flow_probe PRIVATE
                NOMINMAX
                WIN32_LEAN_AND_MEAN)
        endif()
    endif()
endif()

if(XRFG_BUILD_TESTS AND XRFG_TEST_NVIDIA_ROUTE STREQUAL "djules")
    foreach(test_target xrfg_three_slot_director_tests xrfg_three_slot_d3d12_tests xrfg_private_runtime_layer_tests xrfg_d3d12_history_tests)
        if(TARGET ${test_target})
            target_compile_definitions(${test_target} PRIVATE OFXR_TEST_DJULES_ROUTE=1)
        endif()
    endforeach()
endif()

include(cmake/neural_rendering.cmake)
include(cmake/foveated_rendering.cmake)
include(cmake/vulkan_contracts.cmake)
include(cmake/ingress_contracts.cmake)
include(cmake/autonomous_ui.cmake)
if(TARGET xrfg_d3d12_history)
    # The capture hotkey reads the shared keybinds. Static-library consumers
    # need this link dependency too, including standalone runtime test harnesses.
    target_link_libraries(xrfg_d3d12_history PRIVATE xrfg_autonomous_control)
endif()
if(TARGET xrfg_streamline_native_interface_tests)
    target_link_libraries(xrfg_streamline_native_interface_tests PRIVATE xrfg_d3d12_history)
endif()
if(XRFG_BUILD_TESTS AND XRFG_BUILD_LAYER)
    foreach(t xrfg_three_slot_director_tests xrfg_three_slot_d3d12_tests xrfg_private_runtime_layer_tests xrfg_openxr_elliott_meter_tests)
        target_sources(${t} PRIVATE src/layer/ngx_guide_capture.cpp src/layer/reshade_dxgi_compat.cpp src/ingress/native_ingress.cpp src/ingress/luke_detection.cpp src/ingress/streamline_camera.cpp src/ingress/d3d11_native_ingress.cpp src/ingress/vulkan_native_ingress.cpp src/ingress/vulkan_command_stream.cpp src/ingress/vulkan_guide_ingress.cpp)
        target_include_directories(${t} PRIVATE "${XRFG_DLSS_SDK_ROOT}/include" "${XRFG_DEPENDENCY_ROOT}/Streamline")
        target_include_directories(${t} PRIVATE "${XRFG_GENERATED_SHADER_DIR}")
        target_link_libraries(${t} PRIVATE xrfg_autonomous_control xrfg_neural_rendering safetyhook version bcrypt)
        target_include_directories(${t} PRIVATE "${XRFG_FIDELITYFX_API_INCLUDE_DIR}")
        target_compile_definitions(${t} PRIVATE XRFG_NATIVE_DLSSG)
    endforeach()
endif()
if(XRFG_BUILD_LAYER)
  target_compile_definitions(XR_APILAYER_XRFrameBridge_diagnostic PRIVATE OFXR_PROVIDER_API_EXPORTS)
  # The 32-bit layer: NGX ships for x64 only, so no NGX hooks (0.2 V576).
  if(NOT XRFG_X86)
    target_compile_definitions(XR_APILAYER_XRFrameBridge_diagnostic PRIVATE XRFG_NATIVE_DLSSG)
  endif()
  target_include_directories(XR_APILAYER_XRFrameBridge_diagnostic PRIVATE "${XRFG_FIDELITYFX_API_INCLUDE_DIR}")
  target_link_libraries(XR_APILAYER_XRFrameBridge_diagnostic PRIVATE xrfg_neural_rendering)
  add_dependencies(XR_APILAYER_XRFrameBridge_diagnostic xrfg_neural_forwarder)
endif()
if(XRFG_BUILD_LAYER AND TARGET OFXRBridgeTray)
  # 0.2 V576: the 32-bit layer, built by a Win32 configure of this tree
  # (Build-Autonomous.ps1 -X86Layer), bundled in ofxr_x86 beside ofxr. Copied
  # on every build; nothing to copy until that build exists.
  set(XRFG_X86_LAYER_DLL
      "${CMAKE_BINARY_DIR}-x86/Release/XR_APILAYER_XRFrameBridge_diagnostic.dll"
      CACHE FILEPATH "The Win32 build's layer, bundled in ofxr_x86")
  add_custom_target(xrfg_bundle_x86_layer ALL
      COMMAND "${CMAKE_COMMAND}" "-DSOURCE=${XRFG_X86_LAYER_DLL}"
          "-DDESTINATION=$<TARGET_FILE_DIR:OFXRBridgeTray>/ofxr_x86"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/copy_x86_layer.cmake"
      VERBATIM)
  add_dependencies(xrfg_bundle_x86_layer OFXRBridgeTray)
  target_compile_definitions(OFXRBridgeTray PRIVATE XRFG_NATIVE_DLSSG)
  add_dependencies(OFXRBridgeTray OFXR_vulkan_queue_layer xrfg_neural_forwarder XR_APILAYER_OFXR_foveated)
  add_dependencies(OFXRBridgeTray xrfg_dlssg_forwarder)
  add_custom_command(TARGET OFXRBridgeTray POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:xrfg_dlssg_forwarder>" "$<TARGET_FILE_DIR:OFXRBridgeTray>/ofxr/nvngx.dll_dlssg.dll")
  add_custom_command(TARGET OFXRBridgeTray POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:OFXR_vulkan_queue_layer>" "$<TARGET_FILE_DIR:OFXRBridgeTray>/ofxr/OFXR_vulkan_queue_layer.dll")
  add_custom_command(TARGET OFXRBridgeTray POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:XR_APILAYER_OFXR_foveated>" "$<TARGET_FILE_DIR:OFXRBridgeTray>/ofxr/XR_APILAYER_OFXR_foveated.dll")
  add_custom_command(TARGET OFXRBridgeTray POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${XRFG_DLSSG_RUNTIME}" "$<TARGET_FILE_DIR:OFXRBridgeTray>/ofxr/nvngx_dlssg.dll")
  add_custom_command(TARGET OFXRBridgeTray POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:xrfg_neural_forwarder>" "$<TARGET_FILE_DIR:OFXRBridgeTray>/ofxr/nvngx.dll_dlssnr.dll")
  foreach(runtime_file "${XRFG_FSR_RUNTIME}" "${XRFG_AFW_RUNTIME}")
    if(NOT EXISTS "${runtime_file}")
      message(FATAL_ERROR "Autonomous package provider missing: ${runtime_file}")
    endif()
    add_custom_command(TARGET OFXRBridgeTray POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${runtime_file}" "$<TARGET_FILE_DIR:OFXRBridgeTray>/ofxr/")
  endforeach()
endif()

include(cmake/streamline_abi_tests.cmake)
if(TARGET xrfg_three_slot_director_tests AND TARGET xrfg_sl_fixture_legacy)
    add_dependencies(xrfg_three_slot_director_tests xrfg_sl_fixture_legacy)
    add_test(NAME xrfg_luke_ngx_actual_capture COMMAND xrfg_three_slot_director_tests
        luke-ngx-actual-capture "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
        "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
    set_tests_properties(xrfg_luke_ngx_actual_capture PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    add_test(NAME xrfg_dead_space_ngx_actual_capture COMMAND xrfg_three_slot_director_tests
        dead-space-ngx-actual-capture "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
        "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
    set_tests_properties(xrfg_dead_space_ngx_actual_capture PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE
        PASS_REGULAR_EXPRESSION "Dead Space public SR:")
    add_test(NAME xrfg_optiscaler_gta_capture COMMAND xrfg_three_slot_director_tests
        optiscaler-gta-capture "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
        "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
    set_tests_properties(xrfg_optiscaler_gta_capture PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
    add_test(NAME xrfg_optiscaler_ghost_capture COMMAND xrfg_three_slot_director_tests
        optiscaler-ghost-capture "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
        "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
    set_tests_properties(xrfg_optiscaler_ghost_capture PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
    add_test(NAME xrfg_gta_enhanced_ngx_actual_capture COMMAND xrfg_three_slot_director_tests
        gta-enhanced-ngx-actual-capture "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
        "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
    set_tests_properties(xrfg_gta_enhanced_ngx_actual_capture PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE
        PASS_REGULAR_EXPRESSION "GTA Enhanced public SR:")
    add_test(NAME xrfg_dead_space_ingress_diagnostics COMMAND xrfg_three_slot_director_tests
        dead-space-ingress-diagnostics "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
        "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
    set_tests_properties(xrfg_dead_space_ingress_diagnostics PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE
        PASS_REGULAR_EXPRESSION "Dead Space diagnostic gates:")
    foreach(horizon_runtime steamvr vdxr)
      add_test(NAME xrfg_horizon_${horizon_runtime}_capture COMMAND xrfg_three_slot_director_tests
          horizon-${horizon_runtime}-capture "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
          "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
      set_tests_properties(xrfg_horizon_${horizon_runtime}_capture PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    endforeach()
    foreach(ghost_runtime steamvr vdxr)
      add_test(NAME xrfg_ghost_${ghost_runtime}_capture COMMAND xrfg_three_slot_director_tests
          ghost-${ghost_runtime}-capture "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
          "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
      set_tests_properties(xrfg_ghost_${ghost_runtime}_capture PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    endforeach()
    add_test(NAME xrfg_crimson_ngx_actual_capture COMMAND xrfg_three_slot_director_tests
        crimson-ngx-actual-capture "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
        "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
    set_tests_properties(xrfg_crimson_ngx_actual_capture PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    foreach(cyberpunk_mode osr osr-bypass afw)
      add_test(NAME xrfg_cyberpunk_${cyberpunk_mode}_capture COMMAND xrfg_three_slot_director_tests
          cyberpunk-${cyberpunk_mode}-capture "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
          "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
      set_tests_properties(xrfg_cyberpunk_${cyberpunk_mode}_capture PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    endforeach()
    foreach(unlisted_motion swap original)
      add_test(NAME xrfg_unlisted_motion_${unlisted_motion}_capture COMMAND xrfg_three_slot_director_tests
          unlisted-motion-${unlisted_motion}-capture "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
          "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
      set_tests_properties(xrfg_unlisted_motion_${unlisted_motion}_capture PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    endforeach()
    add_test(NAME xrfg_kcd_logical_capture COMMAND xrfg_three_slot_director_tests
        kcd-ngx-logical-capture "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
        "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
    set_tests_properties(xrfg_kcd_logical_capture PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE
        PASS_REGULAR_EXPRESSION "KCD public source:")
    add_test(NAME xrfg_kcd_scene_capture COMMAND xrfg_three_slot_director_tests
        kcd-ngx-scene-capture "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
        "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
    set_tests_properties(xrfg_kcd_scene_capture PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE
        PASS_REGULAR_EXPRESSION "KCD scene camera:")
    add_test(NAME xrfg_luke_private_capture COMMAND xrfg_three_slot_director_tests
        luke-ngx-private-capture "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
        "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
    set_tests_properties(xrfg_luke_private_capture PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE
        PASS_REGULAR_EXPRESSION "Luke private ingress:")
    add_test(NAME xrfg_outlaws_logical_capture COMMAND xrfg_three_slot_director_tests
        outlaws-ngx-logical-capture "$<TARGET_FILE:xrfg_luke_ngx_dispatch_fixture>"
        "$<TARGET_FILE:xrfg_sl_fixture_legacy>")
    set_tests_properties(xrfg_outlaws_logical_capture PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE
        PASS_REGULAR_EXPRESSION "Outlaws public RR:")
endif()

if(XRFG_BUILD_TESTS AND TARGET xrfg_three_slot_director_tests)
    add_library(xrfg_luke_runtime_fixture SHARED tests/luke_runtime_fixture.cpp)
    target_include_directories(xrfg_luke_runtime_fixture PRIVATE "${XRFG_VULKAN_INCLUDE_DIR}")
    target_compile_definitions(xrfg_luke_runtime_fixture PRIVATE VK_NO_PROTOTYPES)
    set_target_properties(xrfg_luke_runtime_fixture PROPERTIES OUTPUT_NAME "luke-runtime-fixture")
    add_dependencies(xrfg_three_slot_director_tests xrfg_luke_runtime_fixture)
    add_dependencies(xrfg_private_runtime_layer_tests xrfg_luke_runtime_fixture)
    add_test(NAME xrfg_luke_shared_session_gpu COMMAND xrfg_private_runtime_layer_tests
        luke-shared-session "$<TARGET_FILE:xrfg_luke_runtime_fixture>")
    set_tests_properties(xrfg_luke_shared_session_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    add_test(NAME xrfg_independent_restore_reconstruction_only COMMAND xrfg_private_runtime_layer_tests independent-afw-only-session "$<TARGET_FILE:xrfg_luke_runtime_fixture>")
    set_tests_properties(xrfg_independent_restore_reconstruction_only PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
    foreach(scope IN ITEMS session nonluke vdxr)
        add_test(NAME xrfg_afw_only_${scope}_gpu COMMAND xrfg_private_runtime_layer_tests
            afw-only-${scope} "$<TARGET_FILE:xrfg_luke_runtime_fixture>")
        set_tests_properties(xrfg_afw_only_${scope}_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    endforeach()

    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/RealVR.ini" CONTENT "[Horizon]\nWorldScale=1.0\n")
    add_custom_command(TARGET xrfg_three_slot_director_tests POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${XRFG_AFW_RUNTIME}" "$<TARGET_FILE_DIR:xrfg_three_slot_director_tests>/PDAFWPlugin.dll")
    add_test(NAME xrfg_luke_standalone_context COMMAND xrfg_three_slot_director_tests luke-standalone-context)
        add_test(NAME xrfg_luke_queue_policy COMMAND xrfg_three_slot_director_tests luke-queue-policy)
        set_tests_properties(xrfg_luke_queue_policy PROPERTIES TIMEOUT 20)
    add_test(NAME xrfg_luke_no_helper_context COMMAND xrfg_three_slot_director_tests luke-no-helper-context)
    add_test(NAME xrfg_luke_stale_synthesis_context COMMAND xrfg_three_slot_director_tests luke-stale-synthesis-context)
    set_tests_properties(xrfg_luke_stale_synthesis_context PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    add_test(NAME xrfg_luke_late_alias_context COMMAND xrfg_three_slot_director_tests luke-late-alias-context)
    add_test(NAME xrfg_luke_afw_resource_lifecycle COMMAND xrfg_three_slot_director_tests luke-afw-resource-lifecycle)
    set_tests_properties(xrfg_luke_afw_resource_lifecycle PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
    add_test(NAME xrfg_native_reset_lifetime COMMAND xrfg_three_slot_director_tests native-reset-lifetime)
    set_tests_properties(xrfg_native_reset_lifetime PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
    set_tests_properties(xrfg_luke_late_alias_context PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    add_test(NAME xrfg_outlaws_startup COMMAND xrfg_three_slot_director_tests outlaws-startup
        "$<TARGET_FILE:xrfg_luke_runtime_fixture>" "${XRFG_AFW_RUNTIME}")
    set_tests_properties(xrfg_outlaws_startup PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE
        PASS_REGULAR_EXPRESSION "Outlaws startup:")
    add_test(NAME xrfg_luke_missing_producer_bypass COMMAND xrfg_layer_manual_disarm_tests
        ${XRFG_TEST_LAYER_DLL} luke-no-guides "$<TARGET_FILE:xrfg_luke_runtime_fixture>")
    set_tests_properties(xrfg_luke_missing_producer_bypass PROPERTIES TIMEOUT 45)
    foreach(color_mode IN ITEMS luke-color-only luke-color-afw-off luke-color-private luke-fsr-no-guides luke-dlssg-no-guides)
        add_test(NAME xrfg_${color_mode} COMMAND xrfg_layer_manual_disarm_tests
            ${XRFG_TEST_LAYER_DLL} ${color_mode} "$<TARGET_FILE:xrfg_luke_runtime_fixture>")
        set_tests_properties(xrfg_${color_mode} PROPERTIES TIMEOUT 45)
    endforeach()
    foreach(game DOOMTheDarkAges TheGreatCircle)
        add_test(NAME xrfg_luke_vulkan_bootstrap_${game} COMMAND "${CMAKE_COMMAND}"
            "-DTEST_EXE=$<TARGET_FILE:xrfg_three_slot_director_tests>"
            "-DLUKE_FIXTURE=$<TARGET_FILE:xrfg_luke_runtime_fixture>"
            "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/luke-vulkan-${game}"
            "-DGAME_EXE=${game}.exe"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_vulkan_bootstrap.cmake")
        set_tests_properties(xrfg_luke_vulkan_bootstrap_${game} PROPERTIES TIMEOUT 30)
    endforeach()
    set_tests_properties(xrfg_luke_standalone_context PROPERTIES TIMEOUT 30)
endif()

if(WIN32 AND XRFG_BUILD_TESTS)
 add_executable(xrfg_luke_provider_continuity_tests tests/luke_provider_continuity_tests.cpp)
 target_include_directories(xrfg_luke_provider_continuity_tests PRIVATE include)
 target_compile_features(xrfg_luke_provider_continuity_tests PRIVATE cxx_std_20)
 target_compile_definitions(xrfg_luke_provider_continuity_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
 target_link_libraries(xrfg_luke_provider_continuity_tests PRIVATE d3d12 dxgi)
 add_test(NAME xrfg_luke_provider_continuity COMMAND xrfg_luke_provider_continuity_tests "${XRFG_AFW_RUNTIME}")
 set_tests_properties(xrfg_luke_provider_continuity PROPERTIES TIMEOUT 30)
 if(TARGET xrfg_d3d12_history)
  add_executable(xrfg_afw_provider_lifetime_tests tests/afw_provider_lifetime_tests.cpp)
target_compile_features(xrfg_afw_provider_lifetime_tests PRIVATE cxx_std_20)
target_compile_definitions(xrfg_afw_provider_lifetime_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(xrfg_afw_provider_lifetime_tests PRIVATE include)
target_link_libraries(xrfg_afw_provider_lifetime_tests PRIVATE d3d12 dxgi)
add_test(NAME xrfg_afw_provider_lifetime_gpu COMMAND xrfg_afw_provider_lifetime_tests
    "${XRFG_AFW_RUNTIME}")
set_tests_properties(xrfg_afw_provider_lifetime_gpu PROPERTIES TIMEOUT 30)

add_executable(xrfg_luke_kcd_quality_tests tests/luke_kcd_quality_tests.cpp)
  target_include_directories(xrfg_luke_kcd_quality_tests PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}/generated-shaders")
  target_compile_features(xrfg_luke_kcd_quality_tests PRIVATE cxx_std_20)
  target_compile_definitions(xrfg_luke_kcd_quality_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(xrfg_luke_kcd_quality_tests PRIVATE xrfg_d3d12_history d3d12 dxgi)
  add_test(NAME xrfg_luke_kcd_quality_bundled COMMAND "${CMAKE_COMMAND}"
      "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
      "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/kcd-quality-bundled"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
  add_test(NAME xrfg_luke_interleaved_quality_bundled COMMAND "${CMAKE_COMMAND}"
      "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
      "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/luke-interleaved-quality" -DINTERLEAVED=ON
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
  set_tests_properties(xrfg_luke_interleaved_quality_bundled PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
      PASS_REGULAR_EXPRESSION "Interleaved AER full quality:")
  foreach(shading_index 4 8 9) # 9 exercises live 1x1 -> 2x2 -> 4x4 -> 1x1
    add_test(NAME xrfg_luke_beta6_shading_${shading_index} COMMAND "${CMAKE_COMMAND}"
        "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
        "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/luke-beta6-shading-${shading_index}"
        "-DSHADING_RATE=${shading_index}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
    set_tests_properties(xrfg_luke_beta6_shading_${shading_index} PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
  endforeach()
  foreach(shading_index 0 4 8)
    foreach(gap 1 2)
      add_test(NAME xrfg_luke_gap_recovery_${shading_index}_${gap} COMMAND "${CMAKE_COMMAND}"
          "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
          "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/luke-gap-recovery-${shading_index}-${gap}"
          "-DSHADING_RATE=${shading_index}" "-DPUBLICATION_GAP=${gap}"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
      set_tests_properties(xrfg_luke_gap_recovery_${shading_index}_${gap} PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
    endforeach()
  endforeach()
  foreach(shading_index 4 8)
    add_test(NAME xrfg_luke_interleaved_gap_${shading_index} COMMAND "${CMAKE_COMMAND}"
        "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
        "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/luke-interleaved-gap-${shading_index}"
        "-DSHADING_RATE=${shading_index}" -DPUBLICATION_GAP=1 -DINTERLEAVED=ON
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
    set_tests_properties(xrfg_luke_interleaved_gap_${shading_index} PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
  endforeach()
  foreach(shading_index 0 4 8)
    add_test(NAME xrfg_luke_epoch_recovery_${shading_index} COMMAND "${CMAKE_COMMAND}"
        "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
        "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/luke-epoch-recovery-${shading_index}"
        "-DSHADING_RATE=${shading_index}" -DEPOCH_TRANSITION=ON
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
    set_tests_properties(xrfg_luke_epoch_recovery_${shading_index} PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
    add_test(NAME xrfg_luke_async_epoch_recovery_${shading_index} COMMAND "${CMAKE_COMMAND}"
        "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
        "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/luke-async-epoch-recovery-${shading_index}"
        "-DSHADING_RATE=${shading_index}" -DEPOCH_TRANSITION=ON -DASYNC_RESET=ON
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
    set_tests_properties(xrfg_luke_async_epoch_recovery_${shading_index} PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
  endforeach()
  foreach(shading_index 0 4 8)
    add_test(NAME xrfg_luke_geometry_recovery_${shading_index} COMMAND "${CMAKE_COMMAND}"
        "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
        "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/luke-geometry-recovery-${shading_index}"
        "-DSHADING_RATE=${shading_index}" -DGEOMETRY_TRANSITION=ON
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
    set_tests_properties(xrfg_luke_geometry_recovery_${shading_index} PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
  endforeach()
  foreach(shading_index 4 8)
    add_test(NAME xrfg_luke_async_interleaved_reset_${shading_index} COMMAND "${CMAKE_COMMAND}"
        "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
        "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/luke-async-interleaved-reset-${shading_index}"
        "-DSHADING_RATE=${shading_index}" -DEPOCH_TRANSITION=ON -DASYNC_RESET=ON -DINTERLEAVED=ON
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
    set_tests_properties(xrfg_luke_async_interleaved_reset_${shading_index} PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
  endforeach()
  add_test(NAME xrfg_luke_indiana_live_shading COMMAND "${CMAKE_COMMAND}"
      "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
      "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/indiana-live-shading" -DTITLE=INDY -DSHADING_RATE=9
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
  set_tests_properties(xrfg_luke_indiana_live_shading PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
  set_tests_properties(xrfg_luke_kcd_quality_bundled PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
      PASS_REGULAR_EXPRESSION "KCD full quality:")
  add_test(NAME xrfg_luke_indiana_quality_bundled COMMAND "${CMAKE_COMMAND}"
      "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
      "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/indiana-quality-bundled" -DTITLE=INDY
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
  set_tests_properties(xrfg_luke_indiana_quality_bundled PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
      PASS_REGULAR_EXPRESSION "Indiana full quality:")
  add_test(NAME xrfg_luke_gta_native_quality COMMAND "${CMAKE_COMMAND}"
      "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
      "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/gta-native-quality" -DTITLE=GTAVE
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
  set_tests_properties(xrfg_luke_gta_native_quality PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
  add_test(NAME xrfg_luke_gta_headlock_quality COMMAND "${CMAKE_COMMAND}"
      "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
      "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/gta-headlock-quality" -DTITLE=GTAVE
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
  set_tests_properties(xrfg_luke_gta_headlock_quality PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_GTA_HEADLOCK=1")
  add_test(NAME xrfg_osr_cheap_gpu COMMAND "${CMAKE_COMMAND}"
      "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
      "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/osr-cheap-gpu" -DTITLE=KCD2
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
  set_tests_properties(xrfg_osr_cheap_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
      ENVIRONMENT "XRFG_TEST_OSR_HEADLOCK_POSE=1;XRFG_TEST_OSR_CHEAP=1")
  foreach(headlock 0 1)
    set(osr_pose_title KCD2)
    if(headlock)
      set(osr_pose_title GTAVE)
    endif()
    add_test(NAME xrfg_osr_gta_pose_${headlock} COMMAND "${CMAKE_COMMAND}"
        "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
        "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/osr-gta-pose-${headlock}" "-DTITLE=${osr_pose_title}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
    if(headlock)
      set_tests_properties(xrfg_osr_gta_pose_${headlock} PROPERTIES ENVIRONMENT "XRFG_TEST_OSR_HEADLOCK_POSE=1;XRFG_TEST_GTA_HEADLOCK=1;XRFG_TEST_GTA_CURRENT_SCENE=1;XRFG_TEST_GTA_EYE_REFERENCE=1")
    else()
      set_tests_properties(xrfg_osr_gta_pose_${headlock} PROPERTIES ENVIRONMENT "XRFG_TEST_OSR_HEADLOCK_POSE=1")
    endif()
    set_tests_properties(xrfg_osr_gta_pose_${headlock} PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
  endforeach()
  add_test(NAME xrfg_luke_gta_current_scene_quality COMMAND "${CMAKE_COMMAND}"
      "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
      "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/xrfg_luke_gta_current_scene_quality" -DTITLE=GTAVE -DSHADING_RATE=0
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
  set_tests_properties(xrfg_luke_gta_current_scene_quality PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
      ENVIRONMENT "XRFG_TEST_GTA_HEADLOCK=1;XRFG_TEST_GTA_CURRENT_SCENE=1")
  add_test(NAME xrfg_luke_gta_current_scene_half_quality COMMAND "${CMAKE_COMMAND}"
      "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
      "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/xrfg_luke_gta_current_scene_half_quality" -DTITLE=GTAVE -DSHADING_RATE=4
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
  set_tests_properties(xrfg_luke_gta_current_scene_half_quality PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
      ENVIRONMENT "XRFG_TEST_GTA_HEADLOCK=1;XRFG_TEST_GTA_CURRENT_SCENE=1")
  add_test(NAME xrfg_luke_gta_eye_reference_quality COMMAND "${CMAKE_COMMAND}"
      "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
      "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/xrfg_luke_gta_eye_reference_quality" -DTITLE=GTAVE -DSHADING_RATE=0
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
  set_tests_properties(xrfg_luke_gta_eye_reference_quality PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
      ENVIRONMENT "XRFG_TEST_GTA_HEADLOCK=1;XRFG_TEST_GTA_CURRENT_SCENE=1;XRFG_TEST_GTA_EYE_REFERENCE=1")
  add_test(NAME xrfg_luke_gta_eye_reference_half_quality COMMAND "${CMAKE_COMMAND}"
      "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
      "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/xrfg_luke_gta_eye_reference_half_quality" -DTITLE=GTAVE -DSHADING_RATE=4
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
  set_tests_properties(xrfg_luke_gta_eye_reference_half_quality PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
      ENVIRONMENT "XRFG_TEST_GTA_HEADLOCK=1;XRFG_TEST_GTA_CURRENT_SCENE=1;XRFG_TEST_GTA_EYE_REFERENCE=1")
  add_test(NAME xrfg_luke_gta_calibration_recovery_quality COMMAND "${CMAKE_COMMAND}"
      "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
      "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/xrfg_luke_gta_calibration_recovery_quality" -DTITLE=GTAVE -DSHADING_RATE=0
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
  set_tests_properties(xrfg_luke_gta_calibration_recovery_quality PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
      ENVIRONMENT "XRFG_TEST_GTA_HEADLOCK=1;XRFG_TEST_GTA_CURRENT_SCENE=1;XRFG_TEST_GTA_CALIBRATION_RECOVERY=1")
  add_test(NAME xrfg_luke_gta_calibration_recovery_half_quality COMMAND "${CMAKE_COMMAND}"
      "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
      "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/xrfg_luke_gta_calibration_recovery_half_quality" -DTITLE=GTAVE -DSHADING_RATE=4
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
  set_tests_properties(xrfg_luke_gta_calibration_recovery_half_quality PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
      ENVIRONMENT "XRFG_TEST_GTA_HEADLOCK=1;XRFG_TEST_GTA_CURRENT_SCENE=1;XRFG_TEST_GTA_CALIBRATION_RECOVERY=1")
  add_test(NAME xrfg_luke_dead_space_native_quality COMMAND "${CMAKE_COMMAND}"
      "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_AFW_RUNTIME}"
      "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/dead-space-native-quality" -DTITLE=DS2023
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
  set_tests_properties(xrfg_luke_dead_space_native_quality PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
  set(XRFG_INDIANA_GAME_AFW_PROVIDER "" CACHE FILEPATH "Optional read-only actual Indiana PDAFW provider")
  if(EXISTS "${XRFG_INDIANA_GAME_AFW_PROVIDER}")
   add_test(NAME xrfg_luke_indiana_quality_game COMMAND "${CMAKE_COMMAND}"
       "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_INDIANA_GAME_AFW_PROVIDER}"
       "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/indiana-quality-game" -DTITLE=INDY
       -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
   set_tests_properties(xrfg_luke_indiana_quality_game PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
       PASS_REGULAR_EXPRESSION "Indiana full quality:")
  endif()
  set(XRFG_KCD_GAME_AFW_PROVIDER "" CACHE FILEPATH "Optional read-only actual KCD PDAFW provider for quality comparison")
  if(EXISTS "${XRFG_KCD_GAME_AFW_PROVIDER}")
   add_test(NAME xrfg_luke_kcd_quality_game COMMAND "${CMAKE_COMMAND}"
       "-DTEST_EXE=$<TARGET_FILE:xrfg_luke_kcd_quality_tests>" "-DPROVIDER=${XRFG_KCD_GAME_AFW_PROVIDER}"
       "-DDESTINATION=${CMAKE_CURRENT_BINARY_DIR}/kcd-quality-game"
       -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_luke_kcd_quality.cmake")
   set_tests_properties(xrfg_luke_kcd_quality_game PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
       PASS_REGULAR_EXPRESSION "KCD full quality:")
  endif()
 endif()
endif()

if(XRFG_BUILD_TESTS AND TARGET xrfg_three_slot_director_tests)
  add_test(NAME xrfg_gta_flat_scene COMMAND "${CMAKE_COMMAND}"
    "-DTEST_EXE=$<TARGET_FILE:xrfg_three_slot_director_tests>"
    "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/gta-flat-scene" -DTEST_MODE=gta-flat-scene
    -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_gta_origin_test.cmake")
  set_tests_properties(xrfg_gta_flat_scene PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
endif()

if(XRFG_BUILD_TESTS AND TARGET xrfg_private_openxr_runtime_tests)
    add_executable(xrfg_private_pacing_buffer_tests tests/private_pacing_buffer_tests.cpp)
    target_compile_features(xrfg_private_pacing_buffer_tests PRIVATE cxx_std_20)
    target_include_directories(xrfg_private_pacing_buffer_tests PRIVATE include)
    add_test(NAME xrfg_private_pacing_buffer_tests COMMAND xrfg_private_pacing_buffer_tests)
    add_test(NAME xrfg_adaptive_buffer_framework_gpu COMMAND xrfg_private_openxr_runtime_tests buffer-framework)
    add_test(NAME xrfg_adaptive_buffer_director_gpu COMMAND xrfg_private_openxr_runtime_tests buffer-director)
    set_tests_properties(xrfg_adaptive_buffer_framework_gpu xrfg_adaptive_buffer_director_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    foreach(pacing framework director)
        foreach(route ref new djules fidelity fsr hybrid dlssg djules3 dlssg3)
            add_test(NAME xrfg_adaptive_${pacing}_${route}_gpu COMMAND xrfg_private_runtime_layer_tests adaptive-${pacing}-solo-${route})
            set_tests_properties(xrfg_adaptive_${pacing}_${route}_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
        endforeach()
    endforeach()
    if(XRFG_TEST_RIFE_GPU)
        foreach(rife_case rife-tail3-buffer3 rife-tail3-buffer3-director rife-tail4-fast-buffer3-director)
            add_test(NAME xrfg_private_${rife_case}_gpu COMMAND xrfg_private_runtime_layer_tests ${rife_case})
            set_tests_properties(xrfg_private_${rife_case}_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        endforeach()
    endif()
endif()

if(TARGET xrfg_private_openxr_runtime_tests)
    add_test(NAME xrfg_buffer_early_metadata_gpu COMMAND xrfg_private_openxr_runtime_tests buffer-metadata)
    set_tests_properties(xrfg_buffer_early_metadata_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
endif()

if(TARGET xrfg_d3d12_history_tests AND EXISTS "${XRFG_FSR_RUNTIME}")
    add_custom_command(TARGET xrfg_d3d12_history_tests POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${XRFG_FSR_RUNTIME}"
            "$<TARGET_FILE_DIR:xrfg_d3d12_history_tests>/")
    add_test(NAME xrfg_fsr_temporal_continuity_gpu COMMAND xrfg_d3d12_history_tests fsr-continuity)
    set_tests_properties(xrfg_fsr_temporal_continuity_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
endif()
if(TARGET xrfg_three_slot_director_tests)
 add_test(NAME xrfg_hybrid_release_identity COMMAND xrfg_three_slot_director_tests hybrid-release-identity)
 set_tests_properties(xrfg_hybrid_release_identity PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
endif()

if(TARGET xrfg_three_slot_director_tests)
    add_test(NAME xrfg_fsr_foveated_release COMMAND xrfg_three_slot_director_tests fsr-foveated-release)
    set_tests_properties(xrfg_fsr_foveated_release PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
endif()
if(TARGET xrfg_three_slot_d3d12_tests AND EXISTS "${XRFG_FSR_RUNTIME}")
    add_test(NAME xrfg_fsr_foveated_inline_gpu COMMAND xrfg_three_slot_d3d12_tests fsr-foveated)
    add_test(NAME xrfg_fsr_foveated_queue_gpu COMMAND xrfg_three_slot_d3d12_tests fsr-queue-foveated)
    set_tests_properties(xrfg_fsr_foveated_inline_gpu xrfg_fsr_foveated_queue_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
endif()

if(TARGET xrfg_private_openxr_runtime_tests)
    add_test(NAME xrfg_buffer_cold_start_logging_off_gpu COMMAND xrfg_private_openxr_runtime_tests buffer-cold-quiet)
    set_tests_properties(xrfg_buffer_cold_start_logging_off_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
endif()

if(TARGET xrfg_private_openxr_runtime_tests)
    add_test(NAME xrfg_buffer_release_before_begin_gpu COMMAND xrfg_private_openxr_runtime_tests buffer-release-early)
    set_tests_properties(xrfg_buffer_release_before_begin_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
endif()
if(WIN32 AND XRFG_BUILD_TESTS)
  add_executable(xrfg_composition_panels_tests tests/composition_panels_tests.cpp)
  target_compile_features(xrfg_composition_panels_tests PRIVATE cxx_std_20)
  target_include_directories(xrfg_composition_panels_tests PRIVATE include external/OpenXR-SDK/include)
  add_test(NAME xrfg_composition_panels_tests COMMAND xrfg_composition_panels_tests)
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND XRFG_BUILD_LAYER)
  add_test(NAME xrfg_layer_shared_swapchain_panels COMMAND xrfg_layer_call_chain
    $<TARGET_FILE:XR_APILAYER_XRFrameBridge_diagnostic>
    "${CMAKE_CURRENT_BINARY_DIR}/shared-panels.log" flight-shared-panels)
  add_test(NAME xrfg_panel_synthesis_gpu COMMAND xrfg_d3d12_history_tests panel)
  set_tests_properties(xrfg_layer_shared_swapchain_panels xrfg_panel_synthesis_gpu PROPERTIES TIMEOUT 90)
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND XRFG_BUILD_LAYER)
  foreach(route new solo-new solo-djules3 solo-fsr solo-hybrid solo-dlssg)
    add_test(NAME xrfg_private_panels_${route}_gpu COMMAND xrfg_private_runtime_layer_tests panels-${route})
    set_tests_properties(xrfg_private_panels_${route}_gpu PROPERTIES TIMEOUT 90)
  endforeach()
  foreach(mode panel-budget-solo-new panel-close-solo-new uevr-auxiliary-pooled-budget budget-fallback-solo-new)
    add_test(NAME xrfg_${mode}_gpu COMMAND xrfg_private_runtime_layer_tests ${mode})
    set_tests_properties(xrfg_${mode}_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
  endforeach()
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND XRFG_BUILD_LAYER AND XRFG_TEST_RIFE_RUNTIME)
  foreach(route rife2 rife3 rife4 rife-overlap3-director rife-overlap4-director rife-switch rife-switch-director)
    add_test(NAME xrfg_private_panels_${route}_gpu COMMAND xrfg_private_runtime_layer_tests panels-${route})
    set_tests_properties(xrfg_private_panels_${route}_gpu PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
  endforeach()
  foreach(mode panel-budget-rife2 panel-close-rife2)
    add_test(NAME xrfg_${mode}_gpu COMMAND xrfg_private_runtime_layer_tests ${mode})
    set_tests_properties(xrfg_${mode}_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
  endforeach()
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND XRFG_BUILD_LAYER)
  add_test(NAME xrfg_panel_metadata_ownership COMMAND xrfg_private_runtime_layer_tests panel-metadata)
endif()

if(TARGET xrfg_private_openxr_runtime_tests)
 foreach(mode rife-ready-clock native-contract native-adaptive-wait native-controls native-nondraining-controls director-scope-pairs director-qualified director-aged-cycle director-normal-capacity director-native-buffer director-buffer-capacity)
  add_test(NAME xrfg_steamvr_${mode}_gpu COMMAND xrfg_private_openxr_runtime_tests ${mode})
  set_tests_properties(xrfg_steamvr_${mode}_gpu PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
 endforeach()
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND XRFG_TEST_RIFE_GPU)
 foreach(route rife2-app-overlap rife3-app-overlap rife4-app-overlap rife-switch-app-overlap rife-switch-app-overlap-director)
  add_test(NAME xrfg_private_${route}_gpu COMMAND xrfg_private_runtime_layer_tests ${route})
  set_tests_properties(xrfg_private_${route}_gpu PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
 endforeach()
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND XRFG_TEST_RIFE_GPU AND TARGET xrfg_private_runtime_layer_tests)
  foreach(route rife-msfs rife-msfs-inherited rife-msfs-inherited-buffer3-director rife-msfs-switch rife-unsupported-ack rife-msfs-memory)
    add_test(NAME xrfg_${route} COMMAND xrfg_private_runtime_layer_tests ${route})
    set_tests_properties(xrfg_${route} PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
  endforeach()
endif()

if(WIN32 AND XRFG_BUILD_TESTS)
 add_executable(xrfg_osr_peer_pose_tests tests/osr_peer_pose_tests.cpp)
 target_include_directories(xrfg_osr_peer_pose_tests PRIVATE include)
 target_compile_features(xrfg_osr_peer_pose_tests PRIVATE cxx_std_20)
 add_test(NAME xrfg_osr_peer_pose_math COMMAND xrfg_osr_peer_pose_tests)
 if(TARGET xrfg_tray_lifecycle_tests)
  add_test(NAME xrfg_check_rife_ui COMMAND xrfg_tray_lifecycle_tests rife-setup)
  add_executable(xrfg_rife_install_locator_tests tests/rife_install_locator_tests.cpp)
  target_include_directories(xrfg_rife_install_locator_tests PRIVATE include)
  target_compile_features(xrfg_rife_install_locator_tests PRIVATE cxx_std_20)
  target_compile_definitions(xrfg_rife_install_locator_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  add_test(NAME xrfg_rife_install_locator COMMAND xrfg_rife_install_locator_tests)
  add_executable(xrfg_rife_migration_tests tests/rife_migration_tests.cpp)
  target_include_directories(xrfg_rife_migration_tests PRIVATE include)
  target_compile_features(xrfg_rife_migration_tests PRIVATE cxx_std_20)
  target_compile_definitions(xrfg_rife_migration_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  add_test(NAME xrfg_rife_migration COMMAND xrfg_rife_migration_tests)
  if(XRFG_TEST_RIFE_GPU AND EXISTS "${XRFG_TEST_RIFE_RUNTIME}/python/python.exe")
   add_test(NAME xrfg_rife_installer_backend COMMAND "${XRFG_TEST_RIFE_RUNTIME}/python/python.exe" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/rife_installer_tests.py")
   set_tests_properties(xrfg_rife_installer_backend PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
  endif()
 endif()
 if(TARGET xrfg_private_runtime_layer_tests)
  add_test(NAME xrfg_fast_panel_source COMMAND xrfg_private_runtime_layer_tests fast-panel-source)
 endif()
 if(TARGET xrfg_bridge_flight_logger)
 add_executable(xrfg_origin_reader_eviction_tests tests/origin_reader_eviction_tests.cpp)
 target_include_directories(xrfg_origin_reader_eviction_tests PRIVATE include)
 target_compile_features(xrfg_origin_reader_eviction_tests PRIVATE cxx_std_20)
 target_compile_definitions(xrfg_origin_reader_eviction_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
 target_link_libraries(xrfg_origin_reader_eviction_tests PRIVATE d3d12 dxgi xrfg_bridge_flight_logger)
 add_test(NAME xrfg_origin_reader_eviction COMMAND xrfg_origin_reader_eviction_tests)
 endif()
 if(TARGET xrfg_d3d12_history)
  add_executable(xrfg_osr_scene_cut_tests tests/osr_scene_cut_tests.cpp)
  target_include_directories(xrfg_osr_scene_cut_tests PRIVATE include src/d3d12 "${XRFG_GENERATED_SHADER_DIR}")
  target_compile_features(xrfg_osr_scene_cut_tests PRIVATE cxx_std_20)
  target_compile_definitions(xrfg_osr_scene_cut_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(xrfg_osr_scene_cut_tests PRIVATE d3d12 dxgi)
  add_dependencies(xrfg_osr_scene_cut_tests xrfg_d3d12_history)
  add_test(NAME xrfg_osr_scene_cut_gpu COMMAND xrfg_osr_scene_cut_tests)
 add_executable(xrfg_osr_history_confidence_tests tests/osr_history_confidence_tests.cpp)
 target_include_directories(xrfg_osr_history_confidence_tests PRIVATE include src/d3d12 "${XRFG_GENERATED_SHADER_DIR}")
 target_compile_features(xrfg_osr_history_confidence_tests PRIVATE cxx_std_20)
 target_compile_definitions(xrfg_osr_history_confidence_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
 target_link_libraries(xrfg_osr_history_confidence_tests PRIVATE d3d12 dxgi)
 add_dependencies(xrfg_osr_history_confidence_tests xrfg_d3d12_history)
 add_test(NAME xrfg_osr_history_confidence_gpu COMMAND xrfg_osr_history_confidence_tests)
 set_tests_properties(xrfg_osr_history_confidence_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
 add_executable(xrfg_osr_history_selection_tests tests/osr_history_selection_tests.cpp)
 target_include_directories(xrfg_osr_history_selection_tests PRIVATE include src/d3d12 "${XRFG_GENERATED_SHADER_DIR}")
 target_compile_features(xrfg_osr_history_selection_tests PRIVATE cxx_std_20)
 target_compile_definitions(xrfg_osr_history_selection_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
 target_link_libraries(xrfg_osr_history_selection_tests PRIVATE d3d12 dxgi)
 add_dependencies(xrfg_osr_history_selection_tests xrfg_d3d12_history)
 add_test(NAME xrfg_osr_history_selection_gpu COMMAND xrfg_osr_history_selection_tests)
 set_tests_properties(xrfg_osr_history_selection_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
 add_executable(xrfg_osr_current_motion_tests tests/osr_current_motion_tests.cpp)
 target_include_directories(xrfg_osr_current_motion_tests PRIVATE include src/d3d12 "${XRFG_GENERATED_SHADER_DIR}")
 target_compile_features(xrfg_osr_current_motion_tests PRIVATE cxx_std_20)
 target_compile_definitions(xrfg_osr_current_motion_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
 target_link_libraries(xrfg_osr_current_motion_tests PRIVATE d3d12 dxgi)
 add_dependencies(xrfg_osr_current_motion_tests xrfg_d3d12_history)
 add_test(NAME xrfg_osr_owned_gap_gpu COMMAND xrfg_osr_current_motion_tests owned-gap)
 set_tests_properties(xrfg_osr_owned_gap_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
 add_test(NAME xrfg_osr_current_motion_gpu COMMAND xrfg_osr_current_motion_tests)
 add_test(NAME xrfg_uevr_followed_jump_gpu COMMAND xrfg_osr_current_motion_tests uevr-followed-jump)
 set_tests_properties(xrfg_uevr_followed_jump_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
 add_test(NAME xrfg_daysgone_osr_n1_gpu COMMAND xrfg_osr_current_motion_tests daysgone-n1)
 add_test(NAME xrfg_daysgone_osr_colour_phase_gpu COMMAND xrfg_osr_current_motion_tests daysgone-colour-phase)
 set_tests_properties(xrfg_daysgone_osr_colour_phase_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
 set_tests_properties(xrfg_daysgone_osr_n1_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
 set_tests_properties(xrfg_osr_current_motion_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
 add_test(NAME xrfg_osr_rdr2_classified_history COMMAND xrfg_osr_current_motion_tests classified-history)
 add_test(NAME xrfg_osr_rdr2_history_edge COMMAND xrfg_osr_current_motion_tests history-edge)
 add_test(NAME xrfg_osr_rdr2_camera_phase COMMAND xrfg_osr_current_motion_tests camera-phase)
 set_tests_properties(xrfg_osr_rdr2_history_edge xrfg_osr_rdr2_camera_phase PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
 set_tests_properties(xrfg_osr_rdr2_classified_history PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
 add_executable(xrfg_osr_screen_motion_tests tests/osr_screen_motion_tests.cpp)
 target_include_directories(xrfg_osr_screen_motion_tests PRIVATE include src/d3d12 "${XRFG_GENERATED_SHADER_DIR}")
 target_compile_features(xrfg_osr_screen_motion_tests PRIVATE cxx_std_20)
 target_compile_definitions(xrfg_osr_screen_motion_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
 target_link_libraries(xrfg_osr_screen_motion_tests PRIVATE d3d12 dxgi)
 add_dependencies(xrfg_osr_screen_motion_tests xrfg_d3d12_history)
 add_test(NAME xrfg_osr_screen_motion_gpu COMMAND xrfg_osr_screen_motion_tests)
 set_tests_properties(xrfg_osr_screen_motion_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
  set_tests_properties(xrfg_osr_scene_cut_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
 endif()
 set(XRFG_TEST_OSR_POSE_REPLAY "" CACHE FILEPATH "Optional sealed render-camera pose replay")
 if(XRFG_TEST_OSR_POSE_REPLAY)
  add_test(NAME xrfg_osr_peer_pose_replay COMMAND xrfg_osr_peer_pose_tests "${XRFG_TEST_OSR_POSE_REPLAY}")
 endif()
 if(TARGET xrfg_private_runtime_layer_tests)
  add_test(NAME xrfg_osr_peer_pose_metadata COMMAND xrfg_private_runtime_layer_tests osr-peer-pose)
 endif()
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_private_runtime_layer_tests)
 add_test(NAME xrfg_reconstruction_controls COMMAND xrfg_private_runtime_layer_tests reconstruction-controls)
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_d3d12_history)
 add_executable(xrfg_osr_inpaint_tests tests/osr_inpaint_tests.cpp)
 target_include_directories(xrfg_osr_inpaint_tests PRIVATE include src/d3d12 "${XRFG_GENERATED_SHADER_DIR}")
 target_compile_features(xrfg_osr_inpaint_tests PRIVATE cxx_std_20)
 target_compile_definitions(xrfg_osr_inpaint_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
 target_link_libraries(xrfg_osr_inpaint_tests PRIVATE d3d12 dxgi)
 add_dependencies(xrfg_osr_inpaint_tests xrfg_d3d12_history)
 add_test(NAME xrfg_osr_inpaint_gpu COMMAND xrfg_osr_inpaint_tests)
 set_tests_properties(xrfg_osr_inpaint_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)

 add_executable(xrfg_cursor_fix_d3d12_tests tests/cursor_fix_d3d12_tests.cpp)
 target_include_directories(xrfg_cursor_fix_d3d12_tests PRIVATE include src/d3d12 "${XRFG_GENERATED_SHADER_DIR}")
 target_compile_features(xrfg_cursor_fix_d3d12_tests PRIVATE cxx_std_20)
 target_compile_definitions(xrfg_cursor_fix_d3d12_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
 target_link_libraries(xrfg_cursor_fix_d3d12_tests PRIVATE d3d12 dxgi)
 add_dependencies(xrfg_cursor_fix_d3d12_tests xrfg_d3d12_history)
 add_test(NAME xrfg_cursor_fix_d3d12_gpu COMMAND xrfg_cursor_fix_d3d12_tests)
 set_tests_properties(xrfg_cursor_fix_d3d12_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
endif()

if(WIN32 AND TARGET xrfg_d3d12_history)
 add_custom_command(OUTPUT "${XRFG_GENERATED_SHADER_DIR}/rdr2_camera_phase_shader.hpp"
  COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E CameraPhase /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
   /Fh "${XRFG_GENERATED_SHADER_DIR}/rdr2_camera_phase_shader.hpp" /Vn g_xrfg_rdr2_camera_phase_shader "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/rdr2_camera_phase.hlsl"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/rdr2_camera_phase.hlsl")
 add_custom_target(xrfg_rdr2_phase_shader DEPENDS "${XRFG_GENERATED_SHADER_DIR}/rdr2_camera_phase_shader.hpp")
 add_dependencies(xrfg_d3d12_history xrfg_rdr2_phase_shader)
 add_custom_command(OUTPUT "${XRFG_GENERATED_SHADER_DIR}/osr_full_resolve_lower_shader.hpp"
  COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E OsrFullResolveLower /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
   /Fh "${XRFG_GENERATED_SHADER_DIR}/osr_full_resolve_lower_shader.hpp" /Vn g_xrfg_osr_full_resolve_lower_shader "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_full_warp.hlsl"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_full_warp.hlsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/motion_interval.hlsli")
 add_custom_target(xrfg_osr_lower_shader DEPENDS "${XRFG_GENERATED_SHADER_DIR}/osr_full_resolve_lower_shader.hpp")
 add_dependencies(xrfg_d3d12_history xrfg_osr_lower_shader)

 add_custom_command(OUTPUT "${XRFG_GENERATED_SHADER_DIR}/osr_full_resolve_map_shader.hpp"
  COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_1 /E OsrFullResolveMap /O3 /WX /Ges /Qstrip_debug /Qstrip_reflect
   /Fh "${XRFG_GENERATED_SHADER_DIR}/osr_full_resolve_map_shader.hpp" /Vn g_xrfg_osr_full_resolve_map_shader "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_full_warp.hlsl"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/osr_full_warp.hlsl"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12/motion_interval.hlsli")
 add_custom_target(xrfg_osr_map_shader DEPENDS "${XRFG_GENERATED_SHADER_DIR}/osr_full_resolve_map_shader.hpp")
 add_dependencies(xrfg_d3d12_history xrfg_osr_map_shader)
 if(XRFG_BUILD_TESTS)
 add_executable(xrfg_osr_quality_bench tests/osr_quality_bench.cpp)
 target_include_directories(xrfg_osr_quality_bench PRIVATE include src/d3d12 "${XRFG_GENERATED_SHADER_DIR}")
 target_compile_features(xrfg_osr_quality_bench PRIVATE cxx_std_20)
 target_compile_definitions(xrfg_osr_quality_bench PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
 target_link_libraries(xrfg_osr_quality_bench PRIVATE d3d12 dxgi)
 add_dependencies(xrfg_osr_quality_bench xrfg_d3d12_history)
 endif()
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND XRFG_TEST_RIFE_GPU)
    add_executable(xrfg_rife_queue_tests tests/rife_queue_tests.cpp)
    target_include_directories(xrfg_rife_queue_tests PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}/generated-shaders" "${XRFG_DLSS_SDK_ROOT}/include")
    target_compile_features(xrfg_rife_queue_tests PRIVATE cxx_std_20)
    target_compile_definitions(xrfg_rife_queue_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(xrfg_rife_queue_tests PRIVATE xrfg_d3d12_history d3d12 dxgi)
    add_test(NAME xrfg_rife_queue_gpu COMMAND xrfg_rife_queue_tests)
    set_tests_properties(xrfg_rife_queue_gpu PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_private_runtime_layer_tests)
    add_test(NAME xrfg_rife_source_handoff COMMAND xrfg_private_runtime_layer_tests rife-source-handoff)
    set_tests_properties(xrfg_rife_source_handoff PROPERTIES TIMEOUT 15)
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND XRFG_TEST_RIFE_GPU AND TARGET xrfg_private_runtime_layer_tests)
    foreach(route rife-overlap3-capture rife-overlap3-capture-director)
        add_test(NAME xrfg_private_${route}_gpu COMMAND xrfg_private_runtime_layer_tests ${route})
        set_tests_properties(xrfg_private_${route}_gpu PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    endforeach()
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_private_runtime_layer_tests)
    foreach(route rife-output-banks rife-output-bank-policy)
        add_test(NAME xrfg_${route} COMMAND xrfg_private_runtime_layer_tests ${route})
        set_tests_properties(xrfg_${route} PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    endforeach()
    if(XRFG_TEST_RIFE_GPU)
        foreach(route rife-bank-switch rife-bank-switch-director)
            add_test(NAME xrfg_${route} COMMAND xrfg_private_runtime_layer_tests ${route})
            set_tests_properties(xrfg_${route} PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
        endforeach()
    endif()
endif()

if(WIN32 AND XRFG_BUILD_TESTS)
    add_executable(xrfg_rife_dependency_timing_tests tests/rife_dependency_timing_tests.cpp)
    target_include_directories(xrfg_rife_dependency_timing_tests PRIVATE include)
    target_compile_features(xrfg_rife_dependency_timing_tests PRIVATE cxx_std_20)
    target_compile_definitions(xrfg_rife_dependency_timing_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(xrfg_rife_dependency_timing_tests PRIVATE xrfg_bridge_flight_logger d3d12 dxgi)
    add_test(NAME xrfg_rife_dependency_timing COMMAND xrfg_rife_dependency_timing_tests)
    set_tests_properties(xrfg_rife_dependency_timing PROPERTIES TIMEOUT 15 RUN_SERIAL TRUE)

    add_executable(xrfg_rife_inproc_tests tests/rife_inproc_tests.cpp)
    target_include_directories(xrfg_rife_inproc_tests PRIVATE include)
    target_compile_features(xrfg_rife_inproc_tests PRIVATE cxx_std_20)
    target_compile_definitions(xrfg_rife_inproc_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(xrfg_rife_inproc_tests PRIVATE xrfg_d3d12_history d3d12 dxgi bcrypt)
    add_test(NAME xrfg_rife_inproc_unit COMMAND xrfg_rife_inproc_tests)
    set_tests_properties(xrfg_rife_inproc_unit PROPERTIES TIMEOUT 30)
endif()

if(TARGET xrfg_three_slot_director_tests)
    add_test(NAME xrfg_luke_private_startup COMMAND xrfg_three_slot_director_tests luke-private-startup)
    set_tests_properties(xrfg_luke_private_startup PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
endif()

if(TARGET xrfg_three_slot_director_tests)
    add_test(NAME xrfg_luke_private_clock COMMAND xrfg_three_slot_director_tests luke-private-clock)
    set_tests_properties(xrfg_luke_private_clock PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
endif()

if(XRFG_BUILD_TESTS)
    add_executable(xrfg_ofr_reconstruction_tests tests/ofr_reconstruction_tests.cpp)
    target_include_directories(xrfg_ofr_reconstruction_tests PRIVATE include)
    target_compile_features(xrfg_ofr_reconstruction_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_ofr_reconstruction COMMAND xrfg_ofr_reconstruction_tests)
endif()
if(TARGET xrfg_d3d12_history_tests)
    add_test(NAME xrfg_ofr_endpoints_gpu COMMAND xrfg_d3d12_history_tests ofr)
    set_tests_properties(xrfg_ofr_endpoints_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
endif()

if(TARGET xrfg_private_runtime_layer_tests)
    add_test(NAME xrfg_ofr_controls COMMAND xrfg_private_runtime_layer_tests ofr-controls)
    add_test(NAME xrfg_aer_input_warning COMMAND xrfg_private_runtime_layer_tests aer-input-warning)
    add_test(NAME xrfg_aer_stereo_fallback COMMAND xrfg_private_runtime_layer_tests aer-stereo-fallback)
    set_tests_properties(xrfg_aer_stereo_fallback PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
    set_tests_properties(xrfg_ofr_controls PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
endif()

if(TARGET xrfg_d3d12_history_tests AND XRFG_TEST_RIFE_GPU)
    add_test(NAME xrfg_aer_rife_endpoints_gpu COMMAND xrfg_d3d12_history_tests ofr-rife)
    set_tests_properties(xrfg_aer_rife_endpoints_gpu PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE)
endif()

if(TARGET xrfg_private_runtime_layer_tests)
    add_test(NAME xrfg_aer_director_gpu COMMAND xrfg_private_runtime_layer_tests aer-solo-new)
    add_test(NAME xrfg_aer_director_swap_gpu COMMAND xrfg_private_runtime_layer_tests aer-swap-solo-new)
    add_test(NAME xrfg_aer_fidelity_delivery_gpu COMMAND xrfg_private_runtime_layer_tests aer-solo-fidelity)
    set_tests_properties(xrfg_aer_director_gpu xrfg_aer_director_swap_gpu xrfg_aer_fidelity_delivery_gpu PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
endif()

if(TARGET xrfg_private_openxr_runtime_tests)
    add_test(NAME xrfg_clean_all_off_bypass COMMAND xrfg_private_openxr_runtime_tests clean-bypass)
    set_tests_properties(xrfg_clean_all_off_bypass PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_private_openxr_runtime_tests)
    add_test(NAME xrfg_aer_optical_handoff_gpu COMMAND xrfg_private_openxr_runtime_tests aer-optical-handoff)
    set_tests_properties(xrfg_aer_optical_handoff_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE ENVIRONMENT "XRFG_TEST_WARP=1")
    add_test(NAME xrfg_aer_held_virtual_gpu COMMAND xrfg_private_openxr_runtime_tests held-aer)
    set_tests_properties(xrfg_aer_held_virtual_gpu PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
endif()
if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_d3d12_history_tests)
    add_test(NAME xrfg_luke_producer_factories_gpu COMMAND xrfg_d3d12_history_tests luke-producer-probe)
    set_tests_properties(xrfg_luke_producer_factories_gpu PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    add_executable(xrfg_luke_aer_guide_geometry_tests tests/luke_aer_guide_geometry_tests.cpp)
    target_compile_features(xrfg_luke_aer_guide_geometry_tests PRIVATE cxx_std_20)
    target_compile_definitions(xrfg_luke_aer_guide_geometry_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(xrfg_luke_aer_guide_geometry_tests PRIVATE include)
    target_link_libraries(xrfg_luke_aer_guide_geometry_tests PRIVATE xrfg_d3d12_history)
    add_test(NAME xrfg_luke_aer_guide_geometry COMMAND xrfg_luke_aer_guide_geometry_tests)
    add_test(NAME xrfg_aer_guide_fsr_gpu COMMAND xrfg_d3d12_history_tests aer-guide-fsr)
    foreach(route hybrid fsr native)
        add_test(NAME xrfg_uevr_aer_crop_${route}_gpu COMMAND xrfg_d3d12_history_tests uevr-aer-crop-${route})
        set_tests_properties(xrfg_uevr_aer_crop_${route}_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
    endforeach()
    add_test(NAME xrfg_aer_native_span_compose_gpu COMMAND xrfg_d3d12_history_tests aer-native-compose)
    set_tests_properties(xrfg_aer_native_span_compose_gpu PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
    add_test(NAME xrfg_aer_guide_native_gpu COMMAND xrfg_d3d12_history_tests aer-guide-native)
    add_test(NAME xrfg_ngx_owned_parameters COMMAND xrfg_d3d12_history_tests owned-ngx-parameters)
    add_test(NAME xrfg_aer_native_isolated_gpu COMMAND xrfg_d3d12_history_tests aer-native-isolated)
    add_test(NAME xrfg_aer_guide_alias_gpu COMMAND xrfg_d3d12_history_tests aer-guide-alias)
    add_test(NAME xrfg_aer_native_alias_gpu COMMAND xrfg_d3d12_history_tests aer-native-alias)
    add_test(NAME xrfg_aer_guide_opaque_gpu COMMAND xrfg_d3d12_history_tests aer-guide-opaque)
    add_test(NAME xrfg_aer_native_opaque_gpu COMMAND xrfg_d3d12_history_tests aer-native-opaque)
    set_tests_properties(xrfg_aer_guide_opaque_gpu xrfg_aer_native_opaque_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
    set_tests_properties(xrfg_aer_guide_alias_gpu xrfg_aer_native_alias_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
    set_tests_properties(xrfg_aer_native_isolated_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
    set_tests_properties(xrfg_aer_guide_fsr_gpu xrfg_aer_guide_native_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_private_runtime_layer_tests)
    add_test(NAME xrfg_aer_native_guide_cache COMMAND xrfg_private_runtime_layer_tests aer-native-guide-cache)
    add_test(NAME xrfg_aer_variable_motion_interval COMMAND xrfg_private_runtime_layer_tests aer-motion-interval)
    add_test(NAME xrfg_aer_native_guide_join_gpu COMMAND xrfg_private_runtime_layer_tests aer-native-guide-join)
    set_tests_properties(xrfg_aer_native_guide_join_gpu PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
    set_tests_properties(xrfg_aer_native_guide_cache PROPERTIES TIMEOUT 15)
    foreach(route framework framework-buffer director director-buffer framework-missing-guides director-buffer-missing-guides framework-hybrid-missing-guides director-buffer-hybrid-missing-guides independent-hybrid-missing-guides framework-static-first director-buffer-static-last framework-d12-static-first director-buffer-d12-static-last)
        add_test(NAME xrfg_aer_alternate_${route}_gpu COMMAND xrfg_private_runtime_layer_tests aer-alternate-${route})
        set_tests_properties(xrfg_aer_alternate_${route}_gpu PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
    endforeach()
endif()

if(TARGET xrfg_private_runtime_layer_tests)
    add_test(NAME xrfg_aer_consumer_status COMMAND xrfg_private_runtime_layer_tests aer-consumer-status)
    set_tests_properties(xrfg_aer_consumer_status PROPERTIES TIMEOUT 15)
endif()
if(TARGET xrfg_d3d12_history_tests AND XRFG_TEST_RIFE_GPU)
    add_test(NAME xrfg_rife_switch_lifecycle_gpu COMMAND xrfg_d3d12_history_tests rife-switch-lifecycle)
    set_tests_properties(xrfg_rife_switch_lifecycle_gpu PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE)
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_private_runtime_layer_tests)
    foreach(vdxr_case 2 3 4 3-fast 4-fast switch switch-fast switch-overlap switch-overlap-fast 3-fidelity 4-fidelity 3-reference 4-reference 3-hybrid 4-hybrid switch-hybrid switch-unpaced)
        add_test(NAME xrfg_native_vdxr_${vdxr_case} COMMAND xrfg_private_runtime_layer_tests native-vdxr-${vdxr_case})
        set_tests_properties(xrfg_native_vdxr_${vdxr_case} PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    endforeach()
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_private_runtime_layer_tests)
    foreach(framework_case 2 3 4 3-fast 4-fast switch switch-fast switch-overlap switch-overlap-fast switch-hybrid)
        add_test(NAME xrfg_steamvr_framework_${framework_case} COMMAND xrfg_private_runtime_layer_tests steamvr-framework-${framework_case})
        set_tests_properties(xrfg_steamvr_framework_${framework_case} PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    endforeach()
    add_test(NAME xrfg_optical_pressure_recovery COMMAND xrfg_private_runtime_layer_tests optical-pressure-recovery)
    set_tests_properties(xrfg_optical_pressure_recovery PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    add_test(NAME xrfg_optical_pressure_delivery COMMAND xrfg_private_runtime_layer_tests pressure-delivery-multi4-solo-fidelity-director)
    set_tests_properties(xrfg_optical_pressure_delivery PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    add_test(NAME xrfg_optical_high_memory_fast COMMAND xrfg_private_runtime_layer_tests pressure-fast-multi4-solo-fidelity-director)
    set_tests_properties(xrfg_optical_high_memory_fast PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_three_slot_director_tests)
    add_test(NAME xrfg_native_multiframe_pacing COMMAND xrfg_three_slot_director_tests native-multiframe-pacing)
    set_tests_properties(xrfg_native_multiframe_pacing PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    foreach(osr_factor 2 3 4)
        add_test(NAME xrfg_native_vdxr_osr${osr_factor} COMMAND xrfg_three_slot_director_tests native-osr${osr_factor})
        set_tests_properties(xrfg_native_vdxr_osr${osr_factor} PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
    endforeach()
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_three_slot_director_tests)
    foreach(osr_factor 3 4)
        add_test(NAME xrfg_native_vdxr_osr${osr_factor}_fidelity COMMAND xrfg_three_slot_director_tests native-osr${osr_factor}-fidelity)
        set_tests_properties(xrfg_native_vdxr_osr${osr_factor}_fidelity PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
    endforeach()
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_private_runtime_layer_tests)
    foreach(native_runtime pimax other)
        foreach(native_case 2 3 4 3-fast 4-fast switch switch-fast switch-overlap)
            add_test(NAME xrfg_native_${native_runtime}_${native_case} COMMAND xrfg_private_runtime_layer_tests native-${native_runtime}-${native_case})
            set_tests_properties(xrfg_native_${native_runtime}_${native_case} PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        endforeach()
    endforeach()
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_private_runtime_layer_tests)
    foreach(batch_runtime vdxr pimax other)
        foreach(batch_case 3-batch 4-batch 3-fast-batch 4-fast-batch 3-hybrid-batch 4-hybrid-batch 3-fidelity-batch 4-fidelity-batch)
            add_test(NAME xrfg_native_${batch_runtime}_${batch_case} COMMAND xrfg_private_runtime_layer_tests native-${batch_runtime}-${batch_case})
            set_tests_properties(xrfg_native_${batch_runtime}_${batch_case} PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
        endforeach()
    endforeach()
endif()

if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_private_runtime_layer_tests)
    foreach(pub_runtime vdxr pimax other)
        foreach(pub_case 3-publication 4-publication 3-fast-publication 4-fast-publication 3-hybrid-publication 4-hybrid-publication)
            add_test(NAME xrfg_native_${pub_runtime}_${pub_case} COMMAND xrfg_private_runtime_layer_tests native-${pub_runtime}-${pub_case})
            set_tests_properties(xrfg_native_${pub_runtime}_${pub_case} PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
        endforeach()
    endforeach()
endif()

# Native optical publication budget: exercise three-image runtime sinks,
# forced image-index reuse, packed stereo, and both work-bank widths.
if(WIN32 AND XRFG_BUILD_TESTS AND TARGET xrfg_private_runtime_layer_tests)
    foreach(vram_case 3-vram 4-vram 3-fast-vram-reuse 4-fast-vram-reuse 3-vram-packed 4-vram-packed)
        add_test(NAME xrfg_native_pimax_${vram_case} COMMAND xrfg_private_runtime_layer_tests native-pimax-${vram_case})
        set_tests_properties(xrfg_native_pimax_${vram_case} PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
    endforeach()
endif()

if(XRFG_BUILD_TESTS AND WIN32 AND NOT XRFG_X86 AND TARGET xrfg_bridge_flight_logger)
    add_executable(xrfg_guide_device_proxy_tests tests/guide_device_proxy_tests.cpp)
    target_include_directories(xrfg_guide_device_proxy_tests PRIVATE "${XRFG_OPENXR_SDK_ROOT}/include")
    target_compile_features(xrfg_guide_device_proxy_tests PRIVATE cxx_std_20)
    target_compile_definitions(xrfg_guide_device_proxy_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(xrfg_guide_device_proxy_tests PRIVATE xrfg_bridge_flight_logger d3d12 dxgi)
    add_test(NAME xrfg_guide_device_proxy_tests COMMAND xrfg_guide_device_proxy_tests)
endif()

if(TARGET xrfg_d3d12_history_tests)
    add_test(NAME xrfg_native_private_context_warp COMMAND xrfg_d3d12_history_tests native-context-isolation)
    set_tests_properties(xrfg_native_private_context_warp PROPERTIES RUN_SERIAL TRUE TIMEOUT 30)
endif()

if(WIN32 AND XRFG_BUILD_TESTS)
    add_executable(xrfg_native_batch_admission_tests tests/native_batch_admission_tests.cpp)
    target_include_directories(xrfg_native_batch_admission_tests PRIVATE include)
    target_compile_features(xrfg_native_batch_admission_tests PRIVATE cxx_std_20)
    add_test(NAME xrfg_native_batch_admission COMMAND xrfg_native_batch_admission_tests)
endif()

if(TARGET xrfg_private_runtime_layer_tests)
    add_test(NAME xrfg_legacy_latency_scope COMMAND xrfg_private_runtime_layer_tests legacy-latency-scope)
    set_tests_properties(xrfg_legacy_latency_scope PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
endif()

if(TARGET xrfg_private_runtime_layer_tests)
    foreach(factor 3 4)
        add_test(NAME xrfg_legacy_native_early_${factor} COMMAND xrfg_private_runtime_layer_tests native-vdxr-early-${factor})
        set_tests_properties(xrfg_legacy_native_early_${factor} PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
    endforeach()
endif()

if(TARGET xrfg_private_openxr_runtime_tests)
    add_test(NAME xrfg_legacy_optical_clock COMMAND xrfg_private_openxr_runtime_tests legacy-optical-clock)
    set_tests_properties(xrfg_legacy_optical_clock PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
endif()

if(XRFG_BUILD_TESTS AND TARGET xrfg_private_runtime_layer_tests)
    foreach(kind soft-gap-d12 soft-gap-d11 soft-gap-transfer nonmixed-gap layout-gap failed-gap-owner disabled-gap-owner resized-gap-owner)
        add_test(NAME xrfg_aer4_resource_${kind} COMMAND xrfg_private_runtime_layer_tests aer4-${kind})
        set_tests_properties(xrfg_aer4_resource_${kind} PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
    endforeach()
endif()

if(XRFG_BUILD_TESTS AND TARGET xrfg_d3d12_history_tests)
    add_test(NAME xrfg_aer4_optical_reprime_memory COMMAND xrfg_d3d12_history_tests optical-reprime-memory)
    set_tests_properties(xrfg_aer4_optical_reprime_memory PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
endif()

if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    option(XRFG_BUILD_RIFE_CUDA "Build the standalone AirFrameXR worker for distribution" OFF)
    if(XRFG_BUILD_RIFE_CUDA)
        add_subdirectory(native/rife_cuda)
    endif()
endif()
