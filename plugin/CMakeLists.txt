cmake_minimum_required(VERSION 3.20)
project(re2_dlss_backend LANGUAGES CXX)

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

set(DLSS_SDK "${CMAKE_CURRENT_SOURCE_DIR}/../src/DLSS" CACHE PATH "NVIDIA DLSS SDK root")
set(PDPERF_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../src/REFramework/dependencies/pd-perfmod/include" CACHE PATH "REFramework PDPerfPlugin.h")

# The sharpening compute shader, compiled into a header the plugin embeds (fxc is on PATH after vcvars64)
find_program(FXC_EXECUTABLE fxc HINTS "$ENV{WindowsSdkVerBinPath}/x64" REQUIRED)
set(SHARPEN_CS_HEADER "${CMAKE_CURRENT_BINARY_DIR}/sharpen_cs.h")
add_custom_command(
    OUTPUT "${SHARPEN_CS_HEADER}"
    COMMAND "${FXC_EXECUTABLE}" /nologo /T cs_5_0 /E main /O3 /Vn kSharpenCs /Fh "${SHARPEN_CS_HEADER}" "${CMAKE_CURRENT_SOURCE_DIR}/src/sharpen.hlsl"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/sharpen.hlsl"
    COMMENT "Compiling sharpen.hlsl")

add_library(PDPerfPlugin SHARED src/PDPerfPlugin.cpp src/PDPerfPlugin.rc "${SHARPEN_CS_HEADER}")
target_compile_features(PDPerfPlugin PRIVATE cxx_std_20)
target_compile_definitions(PDPerfPlugin PRIVATE UNICODE _UNICODE)
target_compile_options(PDPerfPlugin PRIVATE /W3 /permissive- /utf-8)
target_include_directories(PDPerfPlugin PRIVATE "${PDPERF_INCLUDE}" "${DLSS_SDK}/include" "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(PDPerfPlugin PRIVATE "${DLSS_SDK}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib" d3d12)
set_target_properties(PDPerfPlugin PROPERTIES OUTPUT_NAME "PDPerfPlugin")
