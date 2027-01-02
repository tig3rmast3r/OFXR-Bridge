# The worker is an x64 child of both x86 and x64 layers.
find_package(CUDAToolkit REQUIRED)
set(json_dir "${CMAKE_CURRENT_BINARY_DIR}/json")
file(MAKE_DIRECTORY "${json_dir}")
foreach(name IN ITEMS json.hpp LICENSE.MIT)
    if(name STREQUAL "json.hpp")
        set(path single_include/nlohmann/json.hpp)
        set(hash aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63)
    else()
        set(path LICENSE.MIT)
        set(hash 46a65cffd1ea955132d95a8dd921640714a8d6b537d2e4e482d31145ae95b603)
    endif()
    file(DOWNLOAD "https://raw.githubusercontent.com/nlohmann/json/v3.12.0/${path}"
         "${json_dir}/${name}" EXPECTED_HASH SHA256=${hash} TLS_VERIFY ON)
endforeach()
set(ptx "${CMAKE_CURRENT_BINARY_DIR}/planes.ptx")
add_custom_command(OUTPUT "${ptx}"
    COMMAND "${CUDAToolkit_NVCC_EXECUTABLE}" -ccbin "${CMAKE_CXX_COMPILER}"
            -allow-unsupported-compiler -D_ALLOW_COMPILER_AND_STL_VERSION_MISMATCH
            -arch=compute_86 -ptx "${CMAKE_CURRENT_SOURCE_DIR}/planes.cu" -o "${ptx}"
    DEPENDS planes.cu VERBATIM)
add_executable(ofxr_rife_cuda worker.cpp "${ptx}")
target_include_directories(ofxr_rife_cuda PRIVATE "${json_dir}")
target_compile_features(ofxr_rife_cuda PRIVATE cxx_std_20)
target_compile_definitions(ofxr_rife_cuda PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(ofxr_rife_cuda PRIVATE CUDA::cuda_driver bcrypt)
set_target_properties(ofxr_rife_cuda PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
