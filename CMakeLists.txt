cmake_minimum_required(VERSION 3.25)
project(Dlss5NeuralFilter VERSION 0.3.0 LANGUAGES CXX)
if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "DLSS5 Neural Filter needs Windows x64")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(OBS_SOURCE_ROOT "" CACHE PATH "OBS headers; build baseline only, no runtime version restriction")
set(NGX_SDK_ROOT "" CACHE PATH "External NVIDIA DLSS SDK")
set(FIDELITYFX_SDK_ROOT "" CACHE PATH "External FidelityFX v2.3.0 SDK")
set(NVOF_SDK_ROOT "" CACHE PATH "External NVIDIA D3D11 optical-flow API headers")
set(LAMINAR_SDK_ROOT "C:/Users/81443/Documents/Laminar" CACHE PATH "External Project Laminar v0.5.0 optical-flow SDK")
set(DXC_PATH "" CACHE FILEPATH "DXC compiler for FidelityFX shaders")
set(FFX_ROOT "${FIDELITYFX_SDK_ROOT}/Kits/FidelityFX")
foreach(required IN ITEMS "${OBS_SOURCE_ROOT}/libobs/obs.h" "${NGX_SDK_ROOT}/include/nvsdk_ngx.h"
    "${NGX_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib" "${FFX_ROOT}/backend/dx12/ffx_dx12.cpp"
    "${NVOF_SDK_ROOT}/nvOpticalFlowD3D11.h" "${LAMINAR_SDK_ROOT}/include/laminar/laminar_engine.h"
    "${LAMINAR_SDK_ROOT}/src/laminar_engine.cpp" "${LAMINAR_SDK_ROOT}/src/laminar_shaders.cpp"
    "${DXC_PATH}")
    if(NOT EXISTS "${required}")
        message(FATAL_ERROR "Dependency missing: ${required}")
    endif()
endforeach()
get_filename_component(DXC_DIR "${DXC_PATH}" DIRECTORY)
find_program(FXC_EXECUTABLE
    NAMES fxc.exe fxc
    HINTS "${DXC_DIR}"
    PATHS
        "C:/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64"
        "C:/Program Files (x86)/Windows Kits/10/bin/10.0.22621.0/x64"
        "C:/Program Files (x86)/Windows Kits/10/bin/10.0.22000.0/x64"
        "C:/Program Files (x86)/Windows Kits/10/bin/10.0.19041.0/x64"
)
if(NOT FXC_EXECUTABLE)
    message(FATAL_ERROR "fxc.exe not found! Install Windows 10/11 SDK.")
endif()
message(STATUS "Using FXC: ${FXC_EXECUTABLE}")

set(FFX_SHADERS "${CMAKE_BINARY_DIR}/FidelityFXOpticalFlow")
add_custom_target(GenerateOpticalFlowShaders
    COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass -File "${CMAKE_CURRENT_SOURCE_DIR}/scripts/Generate-FidelityFXOpticalFlowShaders.ps1"
        -SdkDirectory "${FIDELITYFX_SDK_ROOT}" -OutputDirectory "${FFX_SHADERS}" -DxcPath "${DXC_PATH}"
    VERBATIM)

# Project Laminar v0.5.0 static shader compilation (19 SM 5.0 compute shaders, zero extra runtime DLLs)
set(LAMINAR_SHADER_DIR "${CMAKE_BINARY_DIR}/generated/laminar_shaders")
file(MAKE_DIRECTORY "${LAMINAR_SHADER_DIR}")
set(LAMINAR_SHADER_COMMON "${LAMINAR_SDK_ROOT}/shaders/lam_common.hlsli")
set(LAMINAR_GENERATED_HEADERS "")
function(obs_compile_laminar_cs SHADER_FILE ENTRY_POINT HEADER_NAME VAR_NAME)
    set(SRC_PATH "${LAMINAR_SDK_ROOT}/shaders/${SHADER_FILE}")
    set(OUT_HDR "${LAMINAR_SHADER_DIR}/${HEADER_NAME}")
    add_custom_command(
        OUTPUT "${OUT_HDR}"
        COMMAND "${FXC_EXECUTABLE}" /nologo /T cs_5_0 /E "${ENTRY_POINT}" /O3 /WX
            /I "${LAMINAR_SDK_ROOT}/shaders" /Vn "${VAR_NAME}" /Fh "${OUT_HDR}" "${SRC_PATH}"
        DEPENDS "${SRC_PATH}" "${LAMINAR_SHADER_COMMON}"
        COMMENT "Compiling Laminar cs_5_0: ${SHADER_FILE} [${ENTRY_POINT}]"
        VERBATIM)
    list(APPEND LAMINAR_GENERATED_HEADERS "${OUT_HDR}")
    set(LAMINAR_GENERATED_HEADERS "${LAMINAR_GENERATED_HEADERS}" PARENT_SCOPE)
endfunction()
obs_compile_laminar_cs("lam_feature_prep.hlsl"  "CS_PrepL0"                 "cs_prep_l0.h"                "g_cs_prep_l0")
obs_compile_laminar_cs("lam_feature_prep.hlsl"  "CS_DownsampleAntialiased"  "cs_downsample_aa.h"          "g_cs_downsample_aa")
obs_compile_laminar_cs("lam_feature_prep.hlsl"  "CS_ScdAccumulate"          "cs_scd_accumulate.h"         "g_cs_scd_accumulate")
obs_compile_laminar_cs("lam_feature_prep.hlsl"  "CS_ScdResolve"             "cs_scd_resolve.h"            "g_cs_scd_resolve")
obs_compile_laminar_cs("lam_flat_prop.hlsl"     "CS_FlatPropTile"           "cs_flat_prop_tile.h"         "g_cs_flat_prop_tile")
obs_compile_laminar_cs("lam_flat_prop.hlsl"     "CS_RefineAuxL1"            "cs_refine_aux_l1.h"          "g_cs_refine_aux_l1")
obs_compile_laminar_cs("lam_solver_dis.hlsl"    "CS_DisCoarseSeed"          "cs_dis_coarse_seed.h"        "g_cs_dis_coarse_seed")
obs_compile_laminar_cs("lam_solver_dis.hlsl"    "CS_DisRefine"              "cs_dis_refine.h"             "g_cs_dis_refine")
obs_compile_laminar_cs("lam_solver_dis.hlsl"    "CS_DisConsistencyFill"     "cs_dis_consistency_fill.h"   "g_cs_dis_consistency_fill")
obs_compile_laminar_cs("lam_solver_dis.hlsl"    "CS_DisEdgeMedian"          "cs_dis_edge_median.h"        "g_cs_dis_edge_median")
obs_compile_laminar_cs("lam_solver_cpm.hlsl"    "CS_CpmCoarseSeed"          "cs_cpm_coarse_seed.h"        "g_cs_cpm_coarse_seed")
obs_compile_laminar_cs("lam_solver_cpm.hlsl"    "CS_CpmJfaPropagate"        "cs_cpm_jfa_propagate.h"      "g_cs_cpm_jfa_propagate")
obs_compile_laminar_cs("lam_solver_cpm.hlsl"    "CS_CpmConsistencyFill"     "cs_cpm_consistency_fill.h"   "g_cs_cpm_consistency_fill")
obs_compile_laminar_cs("lam_solver_cpm.hlsl"    "CS_CpmMedianParabolic"     "cs_cpm_median_parabolic.h"   "g_cs_cpm_median_parabolic")
obs_compile_laminar_cs("lam_solver_cpm.hlsl"    "CS_CpmMedianOnly"          "cs_cpm_median_only.h"        "g_cs_cpm_median_only")
obs_compile_laminar_cs("lam_refine_lk.hlsl"     "CS_RefineInverseLK"        "cs_refine_inverse_lk.h"      "g_cs_refine_inverse_lk")
obs_compile_laminar_cs("lam_upsample_pack.hlsl" "CS_UpsamplePack"           "cs_upsample_pack.h"          "g_cs_upsample_pack")
obs_compile_laminar_cs("lam_upsample_pack.hlsl" "CS_GlobalMetaReduce"       "cs_global_meta_reduce.h"     "g_cs_global_meta_reduce")
obs_compile_laminar_cs("lam_upsample_pack.hlsl" "CS_UpsampleForward"        "cs_upsample_forward.h"       "g_cs_upsample_forward")
add_custom_target(GenerateLaminarShaders DEPENDS ${LAMINAR_GENERATED_HEADERS})
set_source_files_properties("${LAMINAR_SDK_ROOT}/src/laminar_shaders.cpp" PROPERTIES OBJECT_DEPENDS "${LAMINAR_GENERATED_HEADERS}")

add_library(neural_flow STATIC src/FlowGpu.cpp
    "${LAMINAR_SDK_ROOT}/src/laminar_engine.cpp"
    "${LAMINAR_SDK_ROOT}/src/laminar_shaders.cpp"
    "${FFX_ROOT}/api/internal/ffx_assert.cpp"
    "${FFX_ROOT}/api/internal/ffx_message.cpp"
    "${FFX_ROOT}/api/internal/ffx_object_management.cpp"
    "${FFX_ROOT}/backend/dx12/ffx_dx12.cpp"
    "${FFX_ROOT}/backend/dx12/ffx_backends_dx12.cpp"
    "${FFX_ROOT}/framegeneration/fsr3/internal/ffx_opticalflow.cpp"
    "${FFX_ROOT}/framegeneration/fsr3/internal/ffx_opticalflow_shaderblobs.cpp")
add_dependencies(neural_flow GenerateOpticalFlowShaders GenerateLaminarShaders)
target_include_directories(neural_flow PRIVATE "${FFX_SHADERS}" "${NVOF_SDK_ROOT}"
    "${LAMINAR_SDK_ROOT}/include" "${LAMINAR_SDK_ROOT}/src" "${LAMINAR_SHADER_DIR}"
    "${FFX_ROOT}/backend/dx12" "${FFX_ROOT}/framegeneration/fsr3/include" src/compat)
target_link_libraries(neural_flow PUBLIC d3d11 d3d12 dxgi)

# Build-time FXC (/O3 /WX) precompilation of data/neural.hlsl (15 CS entry points)
set(NEURAL_SHADER_DIR "${CMAKE_BINARY_DIR}/generated/neural_shaders")
file(MAKE_DIRECTORY "${NEURAL_SHADER_DIR}")
set(NEURAL_GENERATED_SHADERS "")
function(obs_compile_neural_cs ENTRY_POINT)
    set(OUT_HDR "${NEURAL_SHADER_DIR}/cs_${ENTRY_POINT}.h")
    set(EXTRA_FLAGS ${ARGN})
    add_custom_command(
        OUTPUT "${OUT_HDR}"
        COMMAND "${FXC_EXECUTABLE}" /nologo /T cs_5_0 /E "${ENTRY_POINT}" /O3 /WX ${EXTRA_FLAGS}
            /Vn "kCs_${ENTRY_POINT}" /Fh "${OUT_HDR}" "${CMAKE_CURRENT_SOURCE_DIR}/data/neural.hlsl"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/data/neural.hlsl"
        COMMENT "Compiling neural.hlsl cs_5_0 [${ENTRY_POINT}]"
        VERBATIM)
    list(APPEND NEURAL_GENERATED_SHADERS "${OUT_HDR}")
    set(NEURAL_GENERATED_SHADERS "${NEURAL_GENERATED_SHADERS}" PARENT_SCOPE)
endfunction()
foreach(entry IN ITEMS Proxy ProxyVertical ProxyHorizontal ModelTest Delta Dense DenseFloat
        FlowColor FlowLuma Zero Temporal Compose Reuse)
    obs_compile_neural_cs("${entry}")
endforeach()
foreach(entry IN ITEMS ClearChanged CompareInput)
    obs_compile_neural_cs("${entry}" /D VERIFY_INPUT=1)
endforeach()
add_custom_target(GenerateNeuralShaders DEPENDS ${NEURAL_GENERATED_SHADERS})
configure_file(cmake/NeuralShaders.h.in "${CMAKE_BINARY_DIR}/generated/NeuralShaders.h" @ONLY)

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/data/neural.hlsl" NEURAL_SHADER_HEX HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "static_cast<char>(0x\\1)," NEURAL_SHADER_BYTES "${NEURAL_SHADER_HEX}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS data/neural.hlsl)
configure_file(cmake/ShaderSource.h.in "${CMAKE_BINARY_DIR}/generated/ShaderSource.h" @ONLY)
file(WRITE "${CMAKE_BINARY_DIR}/generated/obsconfig.h"
    "#pragma once\n#define OBS_DATA_PATH \"data/obs-studio\"\n#define OBS_INSTALL_PREFIX \"\"\n#define OBS_RELEASE_CANDIDATE 0\n#define OBS_BETA 0\n")

add_library(neural_backend STATIC src/NgxSession.cpp src/GpuBackend.cpp)
add_dependencies(neural_backend GenerateNeuralShaders)
set_source_files_properties(src/GpuBackend.cpp PROPERTIES OBJECT_DEPENDS "${NEURAL_GENERATED_SHADERS}")
target_include_directories(neural_backend PUBLIC src PRIVATE "${CMAKE_BINARY_DIR}/generated" "${NGX_SDK_ROOT}/include")
target_link_libraries(neural_backend PUBLIC neural_flow d3d11 d3d12 dxgi d3dcompiler bcrypt version wintrust shell32 ole32
    "${NGX_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib")
add_library(obs-dlss5 MODULE src/ObsApi.cpp src/Filter.cpp)
target_include_directories(obs-dlss5 PRIVATE src "${CMAKE_BINARY_DIR}/generated")
target_include_directories(obs-dlss5 SYSTEM PRIVATE "${OBS_SOURCE_ROOT}/libobs")
target_link_libraries(obs-dlss5 PRIVATE neural_backend)
target_compile_definitions(obs-dlss5 PRIVATE NEURAL_PLUGIN_VERSION="${PROJECT_VERSION}")
set_target_properties(obs-dlss5 PROPERTIES PREFIX "")
foreach(target IN ITEMS neural_flow neural_backend obs-dlss5)
    target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    target_compile_options(${target} PRIVATE /utf-8 /EHsc)
endforeach()
target_compile_options(neural_backend PRIVATE /W4 /permissive-)
target_compile_options(obs-dlss5 PRIVATE /W4 /permissive-)
add_custom_command(TARGET obs-dlss5 POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/package/obs-dlss5/bin/64bit"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:obs-dlss5>" "${CMAKE_BINARY_DIR}/package/obs-dlss5/bin/64bit/"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/data" "${CMAKE_BINARY_DIR}/package/obs-dlss5/data"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/licenses" "${CMAKE_BINARY_DIR}/package/obs-dlss5/data/licenses"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" "${CMAKE_BINARY_DIR}/package/obs-dlss5/data/licenses/GPL-3.0.txt"
    VERBATIM)
enable_testing()
add_executable(realtime_contracts tests/RealtimeContracts.cpp)
target_link_libraries(realtime_contracts PRIVATE neural_backend)
target_compile_definitions(realtime_contracts PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(realtime_contracts PRIVATE /utf-8 /W4 /permissive-)
add_test(NAME RealtimeOutputContracts COMMAND realtime_contracts)
set_tests_properties(RealtimeOutputContracts PROPERTIES RUN_SERIAL TRUE TIMEOUT 30)
add_executable(fence_contracts tests/FenceContracts.cpp)
target_include_directories(fence_contracts PRIVATE src)
target_link_libraries(fence_contracts PRIVATE d3d12 dxgi)
target_compile_definitions(fence_contracts PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(fence_contracts PRIVATE /utf-8 /W4 /permissive-)
add_test(NAME FenceCompletionContracts COMMAND fence_contracts)
add_executable(core_contracts tests/CoreContracts.cpp)
target_include_directories(core_contracts PRIVATE src)
target_compile_options(core_contracts PRIVATE /utf-8 /W4 /permissive-)
add_test(NAME CoreContracts COMMAND core_contracts)
add_executable(gpu_contracts tests/GpuContracts.cpp)
target_include_directories(gpu_contracts PRIVATE src)
target_link_libraries(gpu_contracts PRIVATE neural_backend winmm)
target_compile_definitions(gpu_contracts PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(gpu_contracts PRIVATE /utf-8 /W4 /permissive-)
add_test(NAME GpuIdentityContracts COMMAND gpu_contracts)
set_tests_properties(GpuIdentityContracts PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
add_executable(binding_contracts tests/BindingContracts.cpp src/ObsApi.cpp)
target_include_directories(binding_contracts PRIVATE src "${CMAKE_BINARY_DIR}/generated")
target_include_directories(binding_contracts SYSTEM PRIVATE "${OBS_SOURCE_ROOT}/libobs")
target_compile_definitions(binding_contracts PRIVATE NEURAL_PLUGIN_VERSION="${PROJECT_VERSION}" NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(binding_contracts PRIVATE /utf-8 /W4 /permissive-)
add_test(NAME CapabilityContracts COMMAND binding_contracts)
add_executable(obs_harness tests/ObsHarness.cpp)
target_include_directories(obs_harness PRIVATE src "${CMAKE_BINARY_DIR}/generated")
target_include_directories(obs_harness SYSTEM PRIVATE "${OBS_SOURCE_ROOT}/libobs")
target_link_libraries(obs_harness PRIVATE d3d11 dxgi)
target_compile_definitions(obs_harness PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(obs_harness PRIVATE /utf-8 /W4 /permissive-)
add_executable(host_performance_probe tests/HostPerformanceProbe.cpp)
target_include_directories(host_performance_probe PRIVATE src "${CMAKE_BINARY_DIR}/generated")
target_include_directories(host_performance_probe SYSTEM PRIVATE "${OBS_SOURCE_ROOT}/libobs")
target_link_libraries(host_performance_probe PRIVATE d3d11 dxgi)
target_compile_definitions(host_performance_probe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(host_performance_probe PRIVATE /utf-8 /W4 /permissive-)
add_library(obs-identity MODULE src/ObsApi.cpp src/Filter.cpp)
target_include_directories(obs-identity PRIVATE src "${CMAKE_BINARY_DIR}/generated")
target_include_directories(obs-identity SYSTEM PRIVATE "${OBS_SOURCE_ROOT}/libobs")
target_link_libraries(obs-identity PRIVATE neural_backend)
target_compile_definitions(obs-identity PRIVATE NEURAL_IDENTITY_TEST NEURAL_PLUGIN_VERSION="identity-test" NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(obs-identity PRIVATE /utf-8 /W4 /permissive-)
set_target_properties(obs-identity PROPERTIES PREFIX "")
add_executable(flow_contracts tests/FlowContracts.cpp)
target_link_libraries(flow_contracts PRIVATE neural_backend)
target_compile_definitions(flow_contracts PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(flow_contracts PRIVATE /utf-8 /W4 /permissive-)
add_test(NAME AmdFlowContracts COMMAND flow_contracts 1 1)
add_test(NAME NvidiaFlowContracts COMMAND flow_contracts 2 2)
add_test(NAME LaminarDisFlowContracts COMMAND flow_contracts 3 2)
add_test(NAME LaminarCpmLkFlowContracts COMMAND flow_contracts 4 2)
set_tests_properties(AmdFlowContracts NvidiaFlowContracts LaminarDisFlowContracts LaminarCpmLkFlowContracts PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)
add_executable(temporal_contracts tests/TemporalContracts.cpp)
target_link_libraries(temporal_contracts PRIVATE neural_backend)
target_compile_definitions(temporal_contracts PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(temporal_contracts PRIVATE /utf-8 /W4 /permissive-)
add_test(NAME TemporalGpuContracts COMMAND temporal_contracts)
set_tests_properties(TemporalGpuContracts PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)
add_executable(shader_color_reuse_contracts tests/ShaderColorReuseContracts.cpp)
target_include_directories(shader_color_reuse_contracts PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(shader_color_reuse_contracts PRIVATE d3d11 dxgi d3dcompiler)
target_compile_definitions(shader_color_reuse_contracts PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(shader_color_reuse_contracts PRIVATE /utf-8 /W4 /permissive-)
add_test(NAME ShaderColorReuseContracts COMMAND shader_color_reuse_contracts)
set_tests_properties(ShaderColorReuseContracts PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)
add_executable(backend_policy_contracts tests/BackendPolicyContracts.cpp)
target_include_directories(backend_policy_contracts PRIVATE src)
target_compile_options(backend_policy_contracts PRIVATE /utf-8 /W4 /permissive-)
add_test(NAME BackendPolicyContracts COMMAND backend_policy_contracts)
add_executable(backend_performance_contracts tests/BackendPerformanceContracts.cpp)
target_link_libraries(backend_performance_contracts PRIVATE neural_backend)
target_include_directories(backend_performance_contracts PRIVATE "${NGX_SDK_ROOT}/include")
target_compile_definitions(backend_performance_contracts PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(backend_performance_contracts PRIVATE /utf-8 /W4 /permissive-)
add_test(NAME BackendPerformanceContracts COMMAND backend_performance_contracts)
set_tests_properties(BackendPerformanceContracts PROPERTIES RUN_SERIAL TRUE TIMEOUT 180)
