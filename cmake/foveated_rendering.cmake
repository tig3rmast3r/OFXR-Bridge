# Companion OpenXR implicit layer for Foveated DLSS Super Resolution.
# Isolated in its own DLL (XR_APILAYER_OFXR_foveated.dll) and static shader lib.

if(NOT XRFG_X86 AND XRFG_BUILD_LAYER)
    set(XRFG_FOVEATED_PACK_CENTER_HEADER "${XRFG_GENERATED_SHADER_DIR}/foveated_pack_center_shader.hpp")
    set(XRFG_FOVEATED_PACK_MV_FULL_HEADER "${XRFG_GENERATED_SHADER_DIR}/foveated_pack_mv_full_shader.hpp")
    set(XRFG_FOVEATED_DOWNSAMPLE_PERIPH_HEADER "${XRFG_GENERATED_SHADER_DIR}/foveated_downsample_periphery_shader.hpp")
    set(XRFG_FOVEATED_PACK_AUX_HEADER "${XRFG_GENERATED_SHADER_DIR}/foveated_pack_aux_shader.hpp")
    set(XRFG_FOVEATED_COMPOSITE_HEADER "${XRFG_GENERATED_SHADER_DIR}/foveated_composite_shader.hpp")

    add_custom_command(
        OUTPUT "${XRFG_FOVEATED_PACK_CENTER_HEADER}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${XRFG_GENERATED_SHADER_DIR}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_0 /E CSPackCenterCrop
            /Fh "${XRFG_FOVEATED_PACK_CENTER_HEADER}"
            /Vn g_xrfg_foveated_pack_center_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/foveated/foveated_pack.hlsl"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/foveated/foveated_pack.hlsl"
        VERBATIM)

    add_custom_command(
        OUTPUT "${XRFG_FOVEATED_PACK_MV_FULL_HEADER}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${XRFG_GENERATED_SHADER_DIR}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_0 /E CSPackCenterMvFullRes
            /Fh "${XRFG_FOVEATED_PACK_MV_FULL_HEADER}"
            /Vn g_xrfg_foveated_pack_mv_full_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/foveated/foveated_pack.hlsl"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/foveated/foveated_pack.hlsl"
        VERBATIM)

    add_custom_command(
        OUTPUT "${XRFG_FOVEATED_DOWNSAMPLE_PERIPH_HEADER}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${XRFG_GENERATED_SHADER_DIR}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_0 /E CSDownsamplePeriphery
            /Fh "${XRFG_FOVEATED_DOWNSAMPLE_PERIPH_HEADER}"
            /Vn g_xrfg_foveated_downsample_periphery_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/foveated/foveated_pack.hlsl"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/foveated/foveated_pack.hlsl"
        VERBATIM)

    add_custom_command(
        OUTPUT "${XRFG_FOVEATED_PACK_AUX_HEADER}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${XRFG_GENERATED_SHADER_DIR}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_0 /E CSPackAux2D
            /Fh "${XRFG_FOVEATED_PACK_AUX_HEADER}"
            /Vn g_xrfg_foveated_pack_aux_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/foveated/foveated_pack.hlsl"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/foveated/foveated_pack.hlsl"
        VERBATIM)

    add_custom_command(
        OUTPUT "${XRFG_FOVEATED_COMPOSITE_HEADER}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${XRFG_GENERATED_SHADER_DIR}"
        COMMAND "${XRFG_FXC_EXECUTABLE}" /nologo /T cs_5_0 /E CSCompositeFoveated
            /Fh "${XRFG_FOVEATED_COMPOSITE_HEADER}"
            /Vn g_xrfg_foveated_composite_shader
            "${CMAKE_CURRENT_SOURCE_DIR}/src/foveated/foveated_composite.hlsl"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/foveated/foveated_composite.hlsl"
        VERBATIM)

    add_library(xrfg_foveated_shaders STATIC
        src/foveated/foveated_d3d12_shaders.cpp
        src/foveated/foveated_d3d11_shaders.cpp
        "${XRFG_FOVEATED_PACK_CENTER_HEADER}"
        "${XRFG_FOVEATED_PACK_MV_FULL_HEADER}"
        "${XRFG_FOVEATED_DOWNSAMPLE_PERIPH_HEADER}"
        "${XRFG_FOVEATED_PACK_AUX_HEADER}"
        "${XRFG_FOVEATED_COMPOSITE_HEADER}")
    target_include_directories(xrfg_foveated_shaders PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/foveated"
        "${XRFG_GENERATED_SHADER_DIR}"
        "${XRFG_DLSS_SDK_ROOT}/include")
    target_compile_features(xrfg_foveated_shaders PUBLIC cxx_std_20)
    target_compile_definitions(xrfg_foveated_shaders PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
        _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)
    target_link_libraries(xrfg_foveated_shaders PUBLIC d3d12 d3d11 dxgi)
    if(MSVC)
        target_compile_options(xrfg_foveated_shaders PRIVATE /W4 /permissive- /EHsc)
    endif()

    add_library(XR_APILAYER_OFXR_foveated SHARED
        src/foveated/foveated_openxr_layer.cpp
        src/foveated/d3d12_foveated_dlss.cpp
        src/foveated/d3d11_foveated_dlss.cpp
        src/foveated/vulkan_foveated_dlss.cpp
        src/foveated/foveated_layer.def)
    target_include_directories(XR_APILAYER_OFXR_foveated PRIVATE
        include
        "${CMAKE_CURRENT_SOURCE_DIR}/src/foveated"
        "${XRFG_GENERATED_SHADER_DIR}"
        "${XRFG_OPENXR_SDK_ROOT}/include"
        "${XRFG_DLSS_SDK_ROOT}/include"
        "${XRFG_VULKAN_INCLUDE_DIR}")
    target_link_libraries(XR_APILAYER_OFXR_foveated PRIVATE
        xrfg_foveated_shaders
        xrfg_implicit_layer
        d3d12
        d3d11
        dxgi)
    target_compile_features(XR_APILAYER_OFXR_foveated PRIVATE cxx_std_20)
    target_compile_definitions(XR_APILAYER_OFXR_foveated PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR
        XR_USE_PLATFORM_WIN32
        VK_NO_PROTOTYPES)
    if(MSVC)
        target_compile_options(XR_APILAYER_OFXR_foveated PRIVATE /W4 /permissive- /EHsc)
    endif()

    if(XRFG_BUILD_TESTS)
        add_executable(xrfg_foveated_math_tests tests/foveated_math_tests.cpp)
        target_include_directories(xrfg_foveated_math_tests PRIVATE include)
        target_link_libraries(xrfg_foveated_math_tests PRIVATE xrfg_autonomous_control xrfg_standalone_core)
        target_compile_features(xrfg_foveated_math_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_foveated_math_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)
        if(MSVC)
            target_compile_options(xrfg_foveated_math_tests PRIVATE /W4 /permissive- /EHsc)
        endif()
        add_test(NAME xrfg_foveated_math_tests COMMAND xrfg_foveated_math_tests)

        add_executable(xrfg_foveated_d3d12_gpu_tests tests/foveated_d3d12_gpu_tests.cpp)
        target_include_directories(xrfg_foveated_d3d12_gpu_tests PRIVATE include src/foveated)
        target_link_libraries(xrfg_foveated_d3d12_gpu_tests PRIVATE xrfg_foveated_shaders d3d12 dxgi)
        target_compile_features(xrfg_foveated_d3d12_gpu_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_foveated_d3d12_gpu_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)
        if(MSVC)
            target_compile_options(xrfg_foveated_d3d12_gpu_tests PRIVATE /W4 /permissive- /EHsc)
        endif()
        add_test(NAME xrfg_foveated_d3d12_gpu_tests COMMAND xrfg_foveated_d3d12_gpu_tests)

        add_executable(xrfg_foveated_d3d11_gpu_tests tests/foveated_d3d11_gpu_tests.cpp)
        target_include_directories(xrfg_foveated_d3d11_gpu_tests PRIVATE include src/foveated "${XRFG_DLSS_SDK_ROOT}/include")
        target_link_libraries(xrfg_foveated_d3d11_gpu_tests PRIVATE xrfg_foveated_shaders d3d11 dxgi)
        target_compile_features(xrfg_foveated_d3d11_gpu_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_foveated_d3d11_gpu_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)
        if(MSVC)
            target_compile_options(xrfg_foveated_d3d11_gpu_tests PRIVATE /W4 /permissive- /EHsc)
        endif()
        add_test(NAME xrfg_foveated_d3d11_gpu_tests COMMAND xrfg_foveated_d3d11_gpu_tests)

        add_executable(xrfg_foveated_vulkan_gpu_tests tests/foveated_vulkan_gpu_tests.cpp)
        target_include_directories(xrfg_foveated_vulkan_gpu_tests PRIVATE include src/foveated "${XRFG_VULKAN_INCLUDE_DIR}" "${XRFG_DLSS_SDK_ROOT}/include")
        target_compile_features(xrfg_foveated_vulkan_gpu_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_foveated_vulkan_gpu_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR VK_NO_PROTOTYPES)
        if(MSVC)
            target_compile_options(xrfg_foveated_vulkan_gpu_tests PRIVATE /W4 /permissive- /EHsc)
        endif()
        add_test(NAME xrfg_foveated_vulkan_gpu_tests COMMAND xrfg_foveated_vulkan_gpu_tests)

        add_executable(xrfg_foveated_layer_chain_tests tests/foveated_layer_chain_tests.cpp)
        target_include_directories(xrfg_foveated_layer_chain_tests PRIVATE "${XRFG_OPENXR_SDK_ROOT}/include")
        target_compile_features(xrfg_foveated_layer_chain_tests PRIVATE cxx_std_20)
        target_compile_definitions(xrfg_foveated_layer_chain_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR XR_USE_PLATFORM_WIN32)
        if(MSVC)
            target_compile_options(xrfg_foveated_layer_chain_tests PRIVATE /W4 /permissive- /EHsc)
        endif()
        add_test(NAME xrfg_foveated_layer_chain_tests
            COMMAND xrfg_foveated_layer_chain_tests
                "$<TARGET_FILE:XR_APILAYER_XRFrameBridge_diagnostic>"
                "$<TARGET_FILE:XR_APILAYER_OFXR_foveated>")
        set_tests_properties(xrfg_foveated_layer_chain_tests PROPERTIES
            ENVIRONMENT "OFXR_BRIDGE_PROFILE_DIR=${CMAKE_CURRENT_BINARY_DIR}/foveated-chain-test-profile")
    endif()
endif()
