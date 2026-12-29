cmake_minimum_required(VERSION 3.20)
project(rtx_backend VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 查找 JNI 与 Vulkan SDK
find_package(JNI REQUIRED)
if(UNIX AND NOT APPLE)
    set(ORION_LINUX TRUE)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/deps/Vulkan-Headers/include/vulkan/vulkan.h")
        set(Vulkan_INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/deps/Vulkan-Headers/include")
    else()
        find_package(Vulkan REQUIRED)
    endif()
    find_library(VULKAN_LIB NAMES vulkan REQUIRED)
    set(Vulkan_LIBRARIES "${VULKAN_LIB}")
else()
    set(ORION_LINUX FALSE)
    find_package(Vulkan REQUIRED)
endif()

# 包含路径设置（保留 Streamline 头文件目录）
if(ORION_LINUX)
    set(VK_OIDN_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/vk_oidn/vk_oidn-0.3.1-linux-x64/include")
    set(VK_OIDN_LIB "${CMAKE_CURRENT_SOURCE_DIR}/deps/vk_oidn/vk_oidn-0.3.1-linux-x64/lib/libvk_oidn.a")
    set(NRD_LIB "${CMAKE_CURRENT_SOURCE_DIR}/deps/NRD/_Bin/libNRD.a")
    set(NRD_SHADERMAKE_BLOB_LIB "${CMAKE_CURRENT_SOURCE_DIR}/deps/NRD/build-linux/_deps/shadermake-build/libShaderMakeBlob.a")
    set(NGX_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/DLSS/include")
    set(NGX_LIB "${CMAKE_CURRENT_SOURCE_DIR}/deps/DLSS/lib/Linux_x86_64/libnvsdk_ngx.a")
    if(NOT EXISTS "${NGX_LIB}")
        message(FATAL_ERROR "libnvsdk_ngx.a not found at ${NGX_LIB}. Clone NVIDIA/DLSS into cpp/deps/DLSS/.")
    endif()
else()
    set(VK_OIDN_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/vk_oidn/vk_oidn-0.3.1-windows-x64/include")
    set(VK_OIDN_LIB "${CMAKE_CURRENT_SOURCE_DIR}/deps/vk_oidn/vk_oidn-0.3.1-windows-x64/lib/vk_oidn.lib")
    set(NRD_LIB "${CMAKE_CURRENT_SOURCE_DIR}/deps/NRD/_Bin/Release/NRD.lib")
    set(NRD_SHADERMAKE_BLOB_LIB "${CMAKE_CURRENT_SOURCE_DIR}/deps/NRD/build/_deps/shadermake-build/Release/ShaderMakeBlob.lib")
endif()

include_directories(
        ${JNI_INCLUDE_DIRS}
        ${Vulkan_INCLUDE_DIRS}
        ${CMAKE_CURRENT_SOURCE_DIR}/deps/streamline/include
        ${CMAKE_CURRENT_SOURCE_DIR}/deps/NRD/Include
        # 2026-12-28：vk_oidn v0.3.1（Apache 2.0，Intel OIDN 3.0 实时光追时域降噪/超分 Vulkan 静态库）。
        ${VK_OIDN_INCLUDE_DIR}
        # 2026-10-29：BC7 编码器（bc7enc_rdo，MIT / public domain，
        # 见 external/bc7enc/LICENSE-bc7enc.txt）。只用于运行时把 PBR 图集压成
        # VK_FORMAT_BC7_UNORM_BLOCK，与 RTX Remix 的"消费 BC7"口径一致。
        ${CMAKE_CURRENT_SOURCE_DIR}/external/bc7enc
)
if(ORION_LINUX)
    include_directories(${NGX_INCLUDE_DIR})
endif()

if(NOT EXISTS "${NRD_LIB}")
    message(FATAL_ERROR "NRD static library not found at ${NRD_LIB}. Build cpp/deps/NRD first (NRD_STATIC_LIBRARY=ON, NRD_NRI=OFF, NRD_SUPPORTS_QUAD_INTRINSICS=OFF).")
endif()

if(NOT EXISTS "${NRD_SHADERMAKE_BLOB_LIB}")
    message(FATAL_ERROR "ShaderMakeBlob static library not found at ${NRD_SHADERMAKE_BLOB_LIB}. It is produced by the NRD build.")
endif()

if(NOT EXISTS "${VK_OIDN_LIB}")
    message(FATAL_ERROR "vk_oidn static library not found at ${VK_OIDN_LIB}. Extract vk_oidn-0.3.1 into cpp/deps/vk_oidn/.")
endif()

# 源文件
# 2026-11-01 规范化拆分：原单文件 VulkanCore.cpp（约 7.1 万行）拆为 backend/ 下
# 按领域划分的编译单元；共享声明在 backend/OrionInternal.h，全局变量定义集中在
# backend/State.cpp（保持原声明顺序以复现静态初始化次序）。模块说明见
# backend/README.md。
set(SOURCES
        backend/As.cpp
        backend/Cleanup.cpp
        backend/Clouds.cpp
        backend/Device.cpp
        # 2026-11-23：Windows 高级颜色（系统 HDR）状态查询，供 hdrOutputActive()
        # 门控使用，见 backend/DisplayHdr.cpp 头注释。
        backend/DisplayHdr.cpp
        backend/Entities.cpp
        backend/Frame.cpp
        backend/Geometry.cpp
        backend/Glass.cpp
        backend/JniSettings.cpp
        backend/Lights.cpp
        backend/Lod.cpp
        backend/Memory.cpp
        backend/NativeLod.cpp
        backend/FarVoxelRt.cpp
        backend/Nrd.cpp
        backend/Oidn3.cpp
        backend/Particles.cpp
        backend/Perf.cpp
        backend/PipelineCache.cpp
        # 2026-11-02 P0：管线冷编耗时分解（[PERF PIPE]，只做观测）
        backend/PipelineDiag.cpp
        backend/Platform.cpp
        backend/PostFx.cpp
        backend/RtPipeline.cpp
        # 2026-11-02 P1.5：主 RT 管线的分片异步重建（deferred host operations）
        backend/RtPipelineAsync.cpp
        # 2026-11-02：屏幕空间降级链（SSR + SSPT），见 backend/ScreenSpace.cpp 头注释
        backend/ScreenSpace.cpp
        backend/Sections.cpp
        backend/Settings.cpp
        backend/Shaders.cpp
        backend/Shadow.cpp
        backend/Sharc.cpp
        backend/Sky.cpp
        backend/State.cpp
        backend/Streamline.cpp
        backend/LinuxNgxDlss.cpp
        backend/Textures.cpp
        backend/Tracking.cpp
        backend/Vli.cpp
        backend/VolRestir.cpp
        backend/LavaFlow.cpp
        backend/Water.cpp
        backend/WorldGeometry.cpp
        # 2026-10-29：BC7 编码器（独立 TU；backend/Textures.cpp 只 include 它的头）。
        external/bc7enc/bc7enc.cpp
)

# 生成动态链接库
add_library(rtx_backend SHARED ${SOURCES})

# ---------------------------------------------------------------------------
# 离线工具（可选）
#
# 2026-10-23：这些工具的源码在 tools/ 下，而 tools/ **不进公开仓库**
# （仓库只保留 mod 与 RT 后端源码）。因此这里全部改成"文件存在才建 target"，
# 只要 tools/ 不在，cmake 配置就能正常通过 —— 否则 configure 阶段会因为
# 找不到 ../tools/**.cpp 直接失败。
# ---------------------------------------------------------------------------

# 2026-10-18 体积云离线预览器：跑 cloud_preview.comp.spv（与游戏内 v3 共用
# cloud_v3_core.glsl），不需要启动客户端就能看到形状/明暗。
# 用法见 tools/cloudpreview/preview.py。
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../tools/cloudpreview/preview.cpp)
    add_executable(cloudpreview ../tools/cloudpreview/preview.cpp)
    target_include_directories(cloudpreview PRIVATE ${Vulkan_INCLUDE_DIRS})
    target_link_libraries(cloudpreview PRIVATE ${Vulkan_LIBRARIES})
    if(MSVC)
        target_compile_options(cloudpreview PRIVATE /utf-8)
    endif()
else()
    message(STATUS "skip cloudpreview (tools/ 不在仓库内)")
endif()

# 2026-10-23 后处理离线验证器（⚠ 2026-11-29 起仍引用已删除的 rr_sdr_post.comp.spv / 32 B push，待移植到 rr_display_post.comp）：跑在 headless
# Vulkan compute 上，把 ACES 2.0 等色彩映射的 GPU 结果读回 CPU（tools/aces2/gputest.py）。
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../tools/aces2/gputest.cpp)
    add_executable(aces2gputest ../tools/aces2/gputest.cpp)
    target_include_directories(aces2gputest PRIVATE ${Vulkan_INCLUDE_DIRS})
    target_link_libraries(aces2gputest PRIVATE ${Vulkan_LIBRARIES})
    if(MSVC)
        target_compile_options(aces2gputest PRIVATE /utf-8)
    endif()
else()
    message(STATUS "skip aces2gputest (tools/ 不在仓库内)")
endif()

# 2026-10-18 交互式预览器：开窗口实时飞行查看（同一份 cloud_v3_core.glsl）。
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../tools/cloudpreview/viewer.cpp)
    add_executable(cloudviewer
        ../tools/cloudpreview/viewer.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/external/imgui/imgui.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/external/imgui/imgui_draw.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/external/imgui/imgui_tables.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/external/imgui/imgui_widgets.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/external/imgui/backends/imgui_impl_win32.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/external/imgui/backends/imgui_impl_vulkan.cpp)
    target_include_directories(cloudviewer PRIVATE ${Vulkan_INCLUDE_DIRS}
        ${CMAKE_CURRENT_SOURCE_DIR}/external/imgui
        ${CMAKE_CURRENT_SOURCE_DIR}/external/imgui/backends)
    target_link_libraries(cloudviewer PRIVATE ${Vulkan_LIBRARIES})
    if(MSVC)
        target_compile_options(cloudviewer PRIVATE /utf-8)
    endif()
else()
    message(STATUS "skip cloudviewer (tools/ 不在仓库内)")
endif()

# 仅链接 Vulkan 标准库，移除对 sl.interposer.lib 的强制链接
target_link_libraries(rtx_backend PRIVATE
        ${Vulkan_LIBRARIES}
        "${NRD_LIB}"
        "${NRD_SHADERMAKE_BLOB_LIB}"
        "${VK_OIDN_LIB}"
)
if(WIN32)
    target_link_libraries(rtx_backend PRIVATE psapi)
elseif(ORION_LINUX)
    target_link_libraries(rtx_backend PRIVATE "${NGX_LIB}" dl pthread)
endif()

# 编译宏定义
target_compile_definitions(rtx_backend PRIVATE
        NRD_STATIC_LIBRARY=1
)
if(WIN32)
    target_compile_definitions(rtx_backend PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

if(MSVC)
    target_compile_options(rtx_backend PRIVATE /utf-8 /MP)

    target_precompile_headers(rtx_backend PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/backend/OrionInternal.h)

    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/external/bc7enc/bc7enc.cpp
            PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
elseif(ORION_LINUX)
    target_compile_options(rtx_backend PRIVATE
            -fPIC
            -Wno-deprecated-declarations
            -Wno-missing-field-initializers
            -Wno-unused-variable
            -Wno-unused-function)
    set_target_properties(rtx_backend PROPERTIES
            CXX_VISIBILITY_PRESET default
            BUILD_WITH_INSTALL_RPATH TRUE
            INSTALL_RPATH "$ORIGIN")
    target_precompile_headers(rtx_backend PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/backend/OrionInternal.h)
    set_source_files_properties(
            ${CMAKE_CURRENT_SOURCE_DIR}/external/bc7enc/bc7enc.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/backend/Clouds.cpp
            PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tools/precache/main.cpp)
    add_executable(orion_precache
            tools/precache/main.cpp
            ${SOURCES})

    target_link_libraries(orion_precache PRIVATE
            ${Vulkan_LIBRARIES}
            "${NRD_LIB}"
            "${NRD_SHADERMAKE_BLOB_LIB}"
            "${VK_OIDN_LIB}"
    )
    if(WIN32)
        target_link_libraries(orion_precache PRIVATE psapi)
        target_compile_definitions(orion_precache PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    elseif(ORION_LINUX)
        target_link_libraries(orion_precache PRIVATE "${NGX_LIB}" dl pthread)
    endif()

    target_compile_definitions(orion_precache PRIVATE
            NRD_STATIC_LIBRARY=1
    )

    if(MSVC)
        target_compile_options(orion_precache PRIVATE /utf-8 /MP)

        target_precompile_headers(orion_precache PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/backend/OrionInternal.h)

        set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/tools/precache/main.cpp
                PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
    endif()
else()
    message(STATUS "skip orion_precache (tools/precache/main.cpp 不在仓库内)")
endif()
