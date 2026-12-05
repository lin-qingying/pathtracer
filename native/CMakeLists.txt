cmake_minimum_required(VERSION 3.20)
project(mcptracer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(MSVC)
    # 源码与日志包含中文注释与 UTF-8 文本，强制 MSVC 按 UTF-8 解析源文件与执行字符集
    add_compile_options(/utf-8)
    add_compile_definitions(NOMINMAX)
endif()

# Vulkan headers are vendored; the loader (vulkan-1.lib) is found via Windows SDK.
set(VK_HEADERS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/vulkan-headers/include")

add_library(frame_bridge SHARED
    bridge/jni_bridge.cpp
)
target_include_directories(frame_bridge PRIVATE
    include
    ${VK_HEADERS}
    $ENV{JAVA_HOME}/include
    $ENV{JAVA_HOME}/include/win32
)

# RT core library: device, buffer, BLAS/TLAS builders.
add_library(rt_core STATIC
    rt/vk_loader.cpp
    rt/rt_core.cpp
)
target_include_directories(rt_core PUBLIC include ${VK_HEADERS})

# Interop spike: standalone executable to verify RT device + external memory.
add_executable(interop_spike spike/interop_spike.cpp)
# Dynamically loads vulkan-1.dll at runtime; no import lib required.
target_include_directories(interop_spike PRIVATE ${VK_HEADERS})

# AS spike: build BLAS x2 + TLAS end-to-end via rt_core.
add_executable(as_spike spike/as_spike.cpp)
target_link_libraries(as_spike PRIVATE rt_core)

# PT spike: ray-query compute shader trace of the TLAS + pixel verification.
add_executable(pt_spike spike/pt_spike.cpp)
target_link_libraries(pt_spike PRIVATE rt_core)

# World spike: voxel sections -> batch BLAS -> TLAS -> render with per-block colors.
add_library(voxel_mesh STATIC
    world/voxel_mesh.cpp
    world/section_manager.cpp
)
target_include_directories(voxel_mesh PUBLIC include ${VK_HEADERS})

add_executable(world_spike spike/world_spike.cpp)
target_link_libraries(world_spike PRIVATE rt_core voxel_mesh)

# Shared compute renderer (image + pipeline + descriptors + verify helpers).
add_library(pt_renderer STATIC
    render/pt_renderer.cpp
    render/post_fx.cpp
)
target_include_directories(pt_renderer PUBLIC include ${VK_HEADERS})
target_link_libraries(pt_renderer PUBLIC rt_core)

# M2 spike: SectionManager incremental rebuild verification.
add_executable(m2_spike spike/m2_spike.cpp)
target_link_libraries(m2_spike PRIVATE rt_core voxel_mesh pt_renderer)

# Incremental rebuild spike: dirty-only meshing + BLAS keep verification.
add_executable(incr_spike spike/incr_spike.cpp)
target_link_libraries(incr_spike PRIVATE rt_core voxel_mesh pt_renderer)

# Light & sky spike: sun shadow, emissive blocks, day/night continuity.
add_executable(light_spike spike/light_spike.cpp)
target_link_libraries(light_spike PRIVATE rt_core voxel_mesh pt_renderer)

# Denoise & temporal accumulation spike (M3).
add_executable(denoise_spike spike/denoise_spike.cpp)
target_link_libraries(denoise_spike PRIVATE rt_core voxel_mesh pt_renderer)

# FSR upscaling spike (M6): CPU port of EASU + RCAS.
add_executable(fsr_spike spike/fsr_spike.cpp)
target_link_libraries(fsr_spike PRIVATE rt_core voxel_mesh pt_renderer)

# M4/M5/M7 feature spike: transparency + animated entity proxy + GI bounce.
add_executable(features_spike spike/features_spike.cpp)
target_link_libraries(features_spike PRIVATE rt_core voxel_mesh pt_renderer)

# M8 particle proxies + M9 stability harness.
add_executable(m8_spike spike/m8_spike.cpp)
target_link_libraries(m8_spike PRIVATE rt_core voxel_mesh pt_renderer)
add_executable(m9_spike spike/m9_spike.cpp)
target_link_libraries(m9_spike PRIVATE rt_core voxel_mesh pt_renderer)

# M2.3 spike: cross-VkDevice external memory import (compose path).
add_executable(m3_spike spike/m3_spike.cpp)
target_link_libraries(m3_spike PRIVATE rt_core voxel_mesh pt_renderer)

# M2.2 bridge DLL: Java SectionFull/SectionDelta -> SectionManager -> render.
add_library(section_bridge SHARED
    bridge/section_bridge.cpp
)
target_include_directories(section_bridge PRIVATE
    include
    ${VK_HEADERS}
    $ENV{JAVA_HOME}/include
    $ENV{JAVA_HOME}/include/win32
)
target_link_libraries(section_bridge PRIVATE rt_core voxel_mesh pt_renderer)

# P9 compose bridge DLL: imports self-device frames into the game device.
add_library(compose_bridge SHARED
    compose/compose_bridge.cpp
)
target_include_directories(compose_bridge PRIVATE include ${VK_HEADERS}
    $ENV{JAVA_HOME}/include $ENV{JAVA_HOME}/include/win32)
target_link_libraries(compose_bridge PRIVATE rt_core)

# Compile GLSL shaders to SPIR-V with the vendored glslang.
find_program(GLSLANG_EXE glslang
    HINTS "${CMAKE_CURRENT_SOURCE_DIR}/../tools/glslang/bin"
    REQUIRED)

# 新架构共享输出验证着色器（硬件 rayQueryEXT + 重心插值）并嵌入头文件
set(RT_DIAG_SPV "${CMAKE_CURRENT_BINARY_DIR}/shaders/rt_diagnostic.comp.spv")
set(RT_DIAG_HDR "${CMAKE_CURRENT_BINARY_DIR}/generated/rt_diagnostic_spv.h")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/shaders")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")

add_custom_command(
    OUTPUT "${RT_DIAG_SPV}"
    COMMAND "${GLSLANG_EXE}" -V --target-env vulkan1.3
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/rt_diagnostic.comp"
            -o "${RT_DIAG_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/rt_diagnostic.comp"
    COMMENT "Compiling rt_diagnostic.comp to SPIR-V")

add_custom_command(
    OUTPUT "${RT_DIAG_HDR}"
    COMMAND "${CMAKE_COMMAND}"
            -DINPUT_SPV="${RT_DIAG_SPV}"
            -DOUTPUT_HEADER="${RT_DIAG_HDR}"
            -DVAR_NAME=kRtDiagnosticSpv
            -P "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
    DEPENDS "${RT_DIAG_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
    COMMENT "Embedding rt_diagnostic.comp.spv into C++ header")

add_custom_target(rt_diagnostic_shader DEPENDS "${RT_DIAG_HDR}")

# 正式多弹射硬件路径追踪着色器（GL_EXT_ray_query + GL_EXT_buffer_reference）并嵌入头文件
set(PT_MAIN_SPV "${CMAKE_CURRENT_BINARY_DIR}/shaders/path_tracer.comp.spv")
set(PT_MAIN_HDR "${CMAKE_CURRENT_BINARY_DIR}/generated/path_tracer_spv.h")

add_custom_command(
    OUTPUT "${PT_MAIN_SPV}"
    COMMAND "${GLSLANG_EXE}" -V --target-env vulkan1.3
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/path_tracer.comp"
            -o "${PT_MAIN_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/path_tracer.comp"
    COMMENT "Compiling path_tracer.comp to SPIR-V")

add_custom_command(
    OUTPUT "${PT_MAIN_HDR}"
    COMMAND "${CMAKE_COMMAND}"
            -DINPUT_SPV="${PT_MAIN_SPV}"
            -DOUTPUT_HEADER="${PT_MAIN_HDR}"
            -DVAR_NAME=kPathTracerSpv
            -P "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
    DEPENDS "${PT_MAIN_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
    COMMENT "Embedding path_tracer.comp.spv into C++ header")

set(SKY_CLOUDS_SPV "${CMAKE_CURRENT_BINARY_DIR}/shaders/sky_clouds.comp.spv")
set(SKY_CLOUDS_HDR "${CMAKE_CURRENT_BINARY_DIR}/generated/sky_clouds_spv.h")
add_custom_command(
    OUTPUT "${SKY_CLOUDS_SPV}"
    COMMAND "${GLSLANG_EXE}" -V --target-env vulkan1.3
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sky_clouds.comp"
            -o "${SKY_CLOUDS_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sky_clouds.comp"
    COMMENT "Compiling sky_clouds.comp to SPIR-V")
add_custom_command(
    OUTPUT "${SKY_CLOUDS_HDR}"
    COMMAND "${CMAKE_COMMAND}"
            -DINPUT_SPV="${SKY_CLOUDS_SPV}"
            -DOUTPUT_HEADER="${SKY_CLOUDS_HDR}"
            -DVAR_NAME=kSkyCloudsSpv
            -P "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
    DEPENDS "${SKY_CLOUDS_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
    COMMENT "Embedding sky_clouds.comp.spv into C++ header")

add_custom_target(path_tracer_shader DEPENDS "${PT_MAIN_HDR}" "${SKY_CLOUDS_HDR}")

# NRD->FSR 合成与最终 ACES 色调映射着色器并嵌入头文件
set(NRD_COMPOSE_SPV "${CMAKE_CURRENT_BINARY_DIR}/shaders/nrd_to_fsr_compose.comp.spv")
set(NRD_COMPOSE_HDR "${CMAKE_CURRENT_BINARY_DIR}/generated/nrd_to_fsr_compose_spv.h")
add_custom_command(
    OUTPUT "${NRD_COMPOSE_SPV}"
    COMMAND "${GLSLANG_EXE}" -V --target-env vulkan1.3
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/nrd_to_fsr_compose.comp"
            -o "${NRD_COMPOSE_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/nrd_to_fsr_compose.comp"
    COMMENT "Compiling nrd_to_fsr_compose.comp to SPIR-V")
add_custom_command(
    OUTPUT "${NRD_COMPOSE_HDR}"
    COMMAND "${CMAKE_COMMAND}"
            -DINPUT_SPV="${NRD_COMPOSE_SPV}"
            -DOUTPUT_HEADER="${NRD_COMPOSE_HDR}"
            -DVAR_NAME=kNrdToFsrComposeSpv
            -P "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
    DEPENDS "${NRD_COMPOSE_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
    COMMENT "Embedding nrd_to_fsr_compose.comp.spv into C++ header")

set(FINAL_TM_SPV "${CMAKE_CURRENT_BINARY_DIR}/shaders/final_tonemap.comp.spv")
set(FINAL_TM_HDR "${CMAKE_CURRENT_BINARY_DIR}/generated/final_tonemap_spv.h")
add_custom_command(
    OUTPUT "${FINAL_TM_SPV}"
    COMMAND "${GLSLANG_EXE}" -V --target-env vulkan1.3
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/final_tonemap.comp"
            -o "${FINAL_TM_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/final_tonemap.comp"
    COMMENT "Compiling final_tonemap.comp to SPIR-V")
add_custom_command(
    OUTPUT "${FINAL_TM_HDR}"
    COMMAND "${CMAKE_COMMAND}"
            -DINPUT_SPV="${FINAL_TM_SPV}"
            -DOUTPUT_HEADER="${FINAL_TM_HDR}"
            -DVAR_NAME=kFinalTonemapSpv
            -P "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
    DEPENDS "${FINAL_TM_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
    COMMENT "Embedding final_tonemap.comp.spv into C++ header")

set(BLOOM_PASS_SPV "${CMAKE_CURRENT_BINARY_DIR}/shaders/bloom_pass.comp.spv")
set(BLOOM_PASS_HDR "${CMAKE_CURRENT_BINARY_DIR}/generated/bloom_pass_spv.h")
add_custom_command(
    OUTPUT "${BLOOM_PASS_SPV}"
    COMMAND "${GLSLANG_EXE}" -V --target-env vulkan1.3
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/bloom_pass.comp"
            -o "${BLOOM_PASS_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/bloom_pass.comp"
    COMMENT "Compiling bloom_pass.comp to SPIR-V")
add_custom_command(
    OUTPUT "${BLOOM_PASS_HDR}"
    COMMAND "${CMAKE_COMMAND}"
            -DINPUT_SPV="${BLOOM_PASS_SPV}"
            -DOUTPUT_HEADER="${BLOOM_PASS_HDR}"
            -DVAR_NAME=kBloomPassSpv
            -P "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
    DEPENDS "${BLOOM_PASS_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
    COMMENT "Embedding bloom_pass.comp.spv into C++ header")

add_custom_target(world_post_shaders DEPENDS "${NRD_COMPOSE_HDR}" "${FINAL_TM_HDR}" "${BLOOM_PASS_HDR}")

# 全新自研“确定性光学介质与光传输物理引擎”计算着色器组（GLSL 460 -> Vulkan 1.3 SPIR-V）
set(OPTICAL_SHADER_COMMON "${CMAKE_CURRENT_SOURCE_DIR}/shaders/optical_common.glsl")
set(OPTICAL_SHADER_HDRS)
macro(add_optical_shader _name _var)
    set(_spv "${CMAKE_CURRENT_BINARY_DIR}/shaders/${_name}.comp.spv")
    set(_hdr "${CMAKE_CURRENT_BINARY_DIR}/generated/${_name}_spv.h")
    add_custom_command(
        OUTPUT "${_spv}"
        COMMAND "${GLSLANG_EXE}" -V --target-env vulkan1.3
                "-I${CMAKE_CURRENT_SOURCE_DIR}/shaders"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${_name}.comp"
                -o "${_spv}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${_name}.comp" "${OPTICAL_SHADER_COMMON}"
        COMMENT "Compiling ${_name}.comp to Vulkan 1.3 SPIR-V")
    add_custom_command(
        OUTPUT "${_hdr}"
        COMMAND "${CMAKE_COMMAND}"
                -DINPUT_SPV="${_spv}"
                -DOUTPUT_HEADER="${_hdr}"
                -DVAR_NAME=${_var}
                -P "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
        DEPENDS "${_spv}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
        COMMENT "Embedding ${_name}.comp.spv into C++ header")
    list(APPEND OPTICAL_SHADER_HDRS "${_hdr}")
endmacro()

add_optical_shader(optical_water_caustics   kOpticalWaterCausticsSpv)
add_optical_shader(optical_froxel_medium    kOpticalFroxelMediumSpv)
add_optical_shader(optical_primary          kOpticalPrimarySpv)
add_optical_shader(optical_light_solve      kOpticalLightSolveSpv)
add_optical_shader(optical_direct_gi        kOpticalDirectGiSpv)
add_optical_shader(optical_penumbra         kOpticalPenumbraSpv)
add_optical_shader(optical_wavefront_spec   kOpticalWavefrontSpecSpv)
add_optical_shader(optical_compose          kOpticalComposeSpv)
add_optical_shader(optical_prepare_indirect kOpticalPrepareIndirectSpv)
add_custom_target(optical_engine_shaders DEPENDS ${OPTICAL_SHADER_HDRS} "${SKY_CLOUDS_HDR}")

# ---------------------------------------------------------------------------
# 现行新架构模块（按实施方案 §3 职责拆分，不带阶段号）
# ---------------------------------------------------------------------------
add_library(mcptracer_diagnostics STATIC
    diagnostics/diagnostics.cpp
    diagnostics/gpu_profiler.cpp
)
target_include_directories(mcptracer_diagnostics PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${VK_HEADERS}"
)

add_library(mcptracer_device STATIC
    device/vk_dispatch.cpp
    device/rt_device.cpp
)
target_include_directories(mcptracer_device PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${VK_HEADERS}"
)
target_link_libraries(mcptracer_device PUBLIC mcptracer_diagnostics)

add_library(mcptracer_resource STATIC
    resource/gpu_timeline.cpp
    resource/paged_arena.cpp
    resource/staging_ring.cpp
    resource/texture_atlas.cpp
)
target_include_directories(mcptracer_resource PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${VK_HEADERS}"
)
target_link_libraries(mcptracer_resource PUBLIC mcptracer_device)

add_library(mcptracer_scene STATIC
    scene/scene_database.cpp
    geometry/section_mesher.cpp
)
target_include_directories(mcptracer_scene PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

add_library(mcptracer_acceleration STATIC
    acceleration/as_manager.cpp
)
target_include_directories(mcptracer_acceleration PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${VK_HEADERS}"
)
target_link_libraries(mcptracer_acceleration PUBLIC mcptracer_resource mcptracer_scene)

add_library(mcptracer_present STATIC
    present/shared_output_pool.cpp
    present/ui_importer.cpp
    present/diagnostic_rt_pass.cpp
)
target_include_directories(mcptracer_present PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
    "${VK_HEADERS}"
)
target_link_libraries(mcptracer_present PUBLIC mcptracer_device)
add_dependencies(mcptracer_present rt_diagnostic_shader)

add_library(mcptracer_render STATIC
    render/path_tracer_pipeline.cpp
)
target_include_directories(mcptracer_render PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
    "${VK_HEADERS}"
)
target_link_libraries(mcptracer_render PUBLIC mcptracer_present mcptracer_acceleration)
add_dependencies(mcptracer_render path_tracer_shader)

# 全新自研确定性光学物理与多阶段波前光传输引擎核心库
add_library(mcptracer_optical STATIC
    optical/optical_brick_world.cpp
    optical/optical_engine_pipeline.cpp
)
target_include_directories(mcptracer_optical PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
    "${VK_HEADERS}"
)
target_link_libraries(mcptracer_optical PUBLIC mcptracer_render)
add_dependencies(mcptracer_optical optical_engine_shaders)

# 跨端呈现桥接 DLL（C ABI + JNI: com.minecraftpathtracer.bridge.PresentBridge）
# 内含完整 WorldFrameGraph（自研原生分辨率确定性光学物理引擎 + 兼容参考 PT/NRD/FSR2）
add_library(present_bridge SHARED
    present/present_bridge.cpp
    present/world_frame_graph.cpp
)
target_include_directories(present_bridge PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
    "${VK_HEADERS}"
    "$ENV{JAVA_HOME}/include"
    "$ENV{JAVA_HOME}/include/win32"
)
target_link_libraries(present_bridge PRIVATE mcptracer_present mcptracer_optical mcptracer_temporal)
add_dependencies(present_bridge world_post_shaders)

# 独立离线双设备验证程序（同物理 GPU 双 VkDevice + 外部信号量双向循环 + 多轮 Epoch 重建）
add_executable(dual_device_present_test
    test/dual_device_present_test.cpp
)
target_include_directories(dual_device_present_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${VK_HEADERS}"
)
target_compile_definitions(dual_device_present_test PRIVATE MCPTRACER_PRESENT_USE_DLL)
target_link_libraries(dual_device_present_test PRIVATE present_bridge mcptracer_device)

# 离线分页 Arena / u32 场景数据库 / 增量 AS 单元测试
add_executable(scene_arena_test
    test/scene_arena_test.cpp
)
target_link_libraries(scene_arena_test PRIVATE mcptracer_acceleration)

# 离线全链路双设备多弹射路径追踪与 G-Buffer 验证
add_executable(path_tracer_dual_device_test
    test/path_tracer_dual_device_test.cpp
)
target_link_libraries(path_tracer_dual_device_test PRIVATE mcptracer_render)

# 离线纹理 Cutout、视距32大规模显存压测与 256-spp 参考能量收敛验证
add_executable(scale_and_reference_test
    test/scale_and_reference_test.cpp
)
target_link_libraries(scale_and_reference_test PRIVATE mcptracer_render)

# 独立物理、线性 HDR 误差、双向动态残差与原生 1080p 性能基准验收程序
add_executable(deterministic_physics_bench
    test/deterministic_physics_bench.cpp
)
target_link_libraries(deterministic_physics_bench PRIVATE mcptracer_optical)

# ---------------------------------------------------------------------------
# 官方第三方算法库集成（锁定版本见 docs/p0-native-dependencies.md）
# ---------------------------------------------------------------------------

# 1. AMD FidelityFX FSR 2 v2.2.1（MIT，官方 Vulkan 后端 + GLSL->SPIR-V 排列编译）
set(FSR2_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fsr2")
set(FSR2_API_DIR "${FSR2_ROOT}/src/ffx-fsr2-api")
set(FSR2_SC_EXE "${FSR2_ROOT}/tools/sc/FidelityFX_SC.exe")
set(FSR2_SHADER_OUT "${CMAKE_CURRENT_BINARY_DIR}/fsr2_shaders/vk")
file(MAKE_DIRECTORY "${FSR2_SHADER_OUT}")

set(FSR2_PASS_SHADERS
    "${FSR2_API_DIR}/shaders/ffx_fsr2_tcr_autogen_pass.glsl"
    "${FSR2_API_DIR}/shaders/ffx_fsr2_autogen_reactive_pass.glsl"
    "${FSR2_API_DIR}/shaders/ffx_fsr2_accumulate_pass.glsl"
    "${FSR2_API_DIR}/shaders/ffx_fsr2_compute_luminance_pyramid_pass.glsl"
    "${FSR2_API_DIR}/shaders/ffx_fsr2_depth_clip_pass.glsl"
    "${FSR2_API_DIR}/shaders/ffx_fsr2_lock_pass.glsl"
    "${FSR2_API_DIR}/shaders/ffx_fsr2_reconstruct_previous_depth_pass.glsl"
    "${FSR2_API_DIR}/shaders/ffx_fsr2_rcas_pass.glsl"
)
set(FSR2_SC_COMMON_ARGS
    -reflection -DFFX_GPU=1
    -DFFX_FSR2_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0
    -DFFX_FSR2_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0
    -DFFX_FSR2_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1
    -DFFX_FSR2_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0
    -DFFX_FSR2_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2
    -compiler=glslang -e main --target-env vulkan1.1 -S comp -Os -DFFX_GLSL=1
    "-DFFX_FSR2_OPTION_REPROJECT_USE_LANCZOS_TYPE={0,1}"
    "-DFFX_FSR2_OPTION_HDR_COLOR_INPUT={0,1}"
    "-DFFX_FSR2_OPTION_LOW_RESOLUTION_MOTION_VECTORS={0,1}"
    "-DFFX_FSR2_OPTION_JITTERED_MOTION_VECTORS={0,1}"
    "-DFFX_FSR2_OPTION_INVERTED_DEPTH={0,1}"
    "-DFFX_FSR2_OPTION_APPLY_SHARPENING={0,1}"
)
set(FSR2_PERM_HEADERS)
foreach(_fsr_shader ${FSR2_PASS_SHADERS})
    get_filename_component(_fsr_name "${_fsr_shader}" NAME_WE)
    set(_fsr_hdr "${FSR2_SHADER_OUT}/${_fsr_name}_permutations.h")
    if(_fsr_name STREQUAL "ffx_fsr2_compute_luminance_pyramid_pass")
        set(_fsr_half_arg "-DFFX_HALF=0")
    else()
        set(_fsr_half_arg "-DFFX_HALF={0,1}")
    endif()
    add_custom_command(
        OUTPUT "${_fsr_hdr}"
        COMMAND "${FSR2_SC_EXE}" ${FSR2_SC_COMMON_ARGS} "${_fsr_half_arg}"
                "-name=${_fsr_name}" "-I${FSR2_API_DIR}/vk/shaders"
                "-output=${FSR2_SHADER_OUT}" "${_fsr_shader}"
        DEPENDS "${_fsr_shader}"
        COMMENT "Compiling FSR2 v2.2.1 Vulkan shader permutations: ${_fsr_name}"
    )
    list(APPEND FSR2_PERM_HEADERS "${_fsr_hdr}")
endforeach()
add_custom_target(fsr2_vk_shaders DEPENDS ${FSR2_PERM_HEADERS})

add_library(ffx_fsr2_vk_static STATIC
    "${FSR2_API_DIR}/ffx_assert.cpp"
    "${FSR2_API_DIR}/ffx_fsr2.cpp"
    "${FSR2_API_DIR}/vk/ffx_fsr2_vk.cpp"
    "${FSR2_API_DIR}/vk/shaders/ffx_fsr2_shaders_vk.cpp"
    temporal/fsr2_vk_loader_shims.cpp
)
target_include_directories(ffx_fsr2_vk_static PUBLIC
    "${FSR2_API_DIR}"
    "${FSR2_SHADER_OUT}"
    "${VK_HEADERS}"
)
target_compile_definitions(ffx_fsr2_vk_static PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
if(MSVC)
    target_compile_options(ffx_fsr2_vk_static PRIVATE /W0)
endif()
add_dependencies(ffx_fsr2_vk_static fsr2_vk_shaders)

add_library(mcptracer_temporal STATIC
    temporal/fsr2_upscaler.cpp
)
target_include_directories(mcptracer_temporal PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${VK_HEADERS}"
)
target_link_libraries(mcptracer_temporal PUBLIC mcptracer_device ffx_fsr2_vk_static)

add_executable(fsr2_upscale_test
    test/fsr2_upscale_test.cpp
)
target_link_libraries(fsr2_upscale_test PRIVATE mcptracer_render mcptracer_temporal)

# 2. NVIDIA NRD v4.18.0（NVIDIA RTX SDKs License，纯库 + 嵌入 SPIR-V 着色器，不启用 NRI）
# 使用 ShaderMake 自动拉取的官方 DXC（含 SPIR-V CodeGen，Windows SDK 自带 dxc 未编入 SPIR-V 后端）
set(NRD_STATIC_LIBRARY ON CACHE BOOL "" FORCE)
set(NRD_NRI OFF CACHE BOOL "" FORCE)
set(NRD_EMBEDS_SPIRV_SHADERS ON CACHE BOOL "" FORCE)
set(NRD_EMBEDS_DXIL_SHADERS OFF CACHE BOOL "" FORCE)
set(NRD_EMBEDS_DXBC_SHADERS OFF CACHE BOOL "" FORCE)
set(NRD_SUPPORTS_QUAD_INTRINSICS OFF CACHE BOOL "" FORCE)
# NormalEncoding=2 (R10_G10_B10_A2_UNORM，NVIDIA 官方推荐默认值，省 50% G-Buffer 显存带宽)
set(NRD_NORMAL_ENCODING "2" CACHE STRING "" FORCE)
set(SHADERMAKE_DXC_VK_PATH "${CMAKE_CURRENT_BINARY_DIR}/_deps/dxc-src/bin/x64/dxc.exe" CACHE FILEPATH "" FORCE)
add_subdirectory(third_party/nrd EXCLUDE_FROM_ALL)

# 3. NVIDIA RTXDI-Library（NVIDIA RTX SDKs License，ReSTIR DI/GI 运行时库）
add_subdirectory(third_party/rtxdi)

# 使用 ShaderMake 拉取的官方 DXC (SPIR-V) 编译 RTXDI HLSL 重采样着色器
set(RTXDI_SPV "${CMAKE_CURRENT_BINARY_DIR}/shaders/rtxdi_di_resample.spv")
set(RTXDI_HDR "${CMAKE_CURRENT_BINARY_DIR}/generated/rtxdi_di_resample_spv.h")
add_custom_command(
    OUTPUT "${RTXDI_SPV}"
    COMMAND "${SHADERMAKE_DXC_VK_PATH}" -T cs_6_6 -E main -spirv -fspv-target-env=vulkan1.3
            -I "${CMAKE_CURRENT_SOURCE_DIR}/third_party/rtxdi/Include"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/rtxdi_di_resample.hlsl"
            -Fo "${RTXDI_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/rtxdi_di_resample.hlsl"
    COMMENT "Compiling RTXDI HLSL ReSTIR DI shader to SPIR-V via DXC"
)
add_custom_command(
    OUTPUT "${RTXDI_HDR}"
    COMMAND "${CMAKE_COMMAND}"
            -DINPUT_SPV="${RTXDI_SPV}"
            -DOUTPUT_HEADER="${RTXDI_HDR}"
            -DVAR_NAME=kRtxdiDiResampleSpv
            -P "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
    DEPENDS "${RTXDI_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/embed_spv.cmake"
    COMMENT "Embedding rtxdi_di_resample.spv into C++ header"
)
add_custom_target(rtxdi_shader DEPENDS "${RTXDI_HDR}")

target_sources(mcptracer_render PRIVATE
    render/rtxdi_sampler.cpp
)
target_link_libraries(mcptracer_render PUBLIC Rtxdi)
add_dependencies(mcptracer_render rtxdi_shader)

target_sources(mcptracer_temporal PRIVATE
    temporal/nrd_relax_denoiser.cpp
)
target_link_libraries(mcptracer_temporal PUBLIC NRD)

add_executable(nrd_relax_test
    test/nrd_relax_test.cpp
)
target_link_libraries(nrd_relax_test PRIVATE mcptracer_render mcptracer_temporal)

add_executable(rtxdi_sampler_test
    test/rtxdi_sampler_test.cpp
)
target_link_libraries(rtxdi_sampler_test PRIVATE mcptracer_render)

# 完整 present_bridge.dll 端到端 C ABI 闭环测试（IDL v3 分页 -> PT -> NRD RELAX -> FSR 2 -> 共享输出 -> UI）
add_executable(full_engine_bridge_test
    test/full_engine_bridge_test.cpp
)
target_include_directories(full_engine_bridge_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${VK_HEADERS}"
)
target_compile_definitions(full_engine_bridge_test PRIVATE MCPTRACER_PRESENT_USE_DLL)
target_link_libraries(full_engine_bridge_test PRIVATE present_bridge mcptracer_device)

# 现行新架构目标统一启用 /W4 严格警告检查（不影响旧 spike 与第三方目录）
if(MSVC)
    foreach(_pt_target
            mcptracer_diagnostics mcptracer_device mcptracer_resource
            mcptracer_scene mcptracer_acceleration mcptracer_present
            mcptracer_render mcptracer_optical mcptracer_temporal present_bridge
            dual_device_present_test scene_arena_test
            path_tracer_dual_device_test scale_and_reference_test
            deterministic_physics_bench
            fsr2_upscale_test nrd_relax_test rtxdi_sampler_test
            full_engine_bridge_test)
        target_compile_options(${_pt_target} PRIVATE /W4)
    endforeach()
endif()

add_custom_command(
    OUTPUT "${CMAKE_CURRENT_SOURCE_DIR}/shaders/pt.comp.spv"
    COMMAND "${GLSLANG_EXE}" -V --target-env vulkan1.3
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/pt.comp"
            -o "${CMAKE_CURRENT_SOURCE_DIR}/shaders/pt.comp.spv"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/pt.comp"
    COMMENT "Compiling pt.comp to SPIR-V")
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_SOURCE_DIR}/shaders/world.comp.spv"
    COMMAND "${GLSLANG_EXE}" -V --target-env vulkan1.3
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/world.comp"
            -o "${CMAKE_CURRENT_SOURCE_DIR}/shaders/world.comp.spv"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/world.comp"
    COMMENT "Compiling world.comp to SPIR-V")
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_SOURCE_DIR}/shaders/accum.comp.spv"
    COMMAND "${GLSLANG_EXE}" -V --target-env vulkan1.3
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/accum.comp"
            -o "${CMAKE_CURRENT_SOURCE_DIR}/shaders/accum.comp.spv"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/accum.comp"
    COMMENT "Compiling accum.comp to SPIR-V")
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_SOURCE_DIR}/shaders/denoise.comp.spv"
    COMMAND "${GLSLANG_EXE}" -V --target-env vulkan1.3
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/denoise.comp"
            -o "${CMAKE_CURRENT_SOURCE_DIR}/shaders/denoise.comp.spv"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/denoise.comp"
    COMMENT "Compiling denoise.comp to SPIR-V")
add_custom_target(compile_shaders DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/pt.comp.spv"
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/world.comp.spv"
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/accum.comp.spv"
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/denoise.comp.spv"
    "${RT_DIAG_HDR}")
add_dependencies(pt_spike compile_shaders)
add_dependencies(world_spike compile_shaders)
add_dependencies(section_bridge compile_shaders)
add_dependencies(m3_spike compile_shaders)


# Offline mesher test: greedy quads vs an independent exposed-face oracle.
# No GPU: it runs on CI and before any in-game measurement, because a mesh
# bug that only shows up on screen costs a full game launch to find.
add_executable(mesh_test test/mesh_test.cpp)
target_link_libraries(mesh_test PRIVATE rt_core voxel_mesh)

# Copy the JNI headers note: JAVA_HOME must be set at configure time.
