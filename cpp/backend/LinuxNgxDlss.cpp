// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// ============================================================================
// Orion backend — Native Linux NVIDIA NGX Vulkan DLSS-RR & DLSS-SR Adapter
//
// NVIDIA Streamline (sl.interposer.dll) is Windows-only, while NVIDIA's
// underlying NGX SDK (libnvidia-ngx.so.1 + libnvidia-ngx-dlssd.so +
// libnvidia-ngx-dlss.so) natively supports Linux Vulkan for both DLSS Ray
// Reconstruction and DLSS Super Resolution.
//
// This translation unit implements the subset of Streamline function pointers
// consumed by Frame.cpp / Streamline.cpp (g_slDLSSD*, g_slDLSS*,
// g_slSetConstants, g_slEvaluateFeature, g_slGetNewFrameToken,
// g_slFreeResources, g_slShutdown) directly on top of NGX Vulkan on Linux,
// keeping the entire rendering pipeline intact with zero changes to Frame.cpp.
// ============================================================================

#include "OrionInternal.h"

#if !defined(_WIN32)

#include <nvsdk_ngx_vk.h>
#include <nvsdk_ngx_helpers_vk.h>
#include <nvsdk_ngx_helpers_dlssd_vk.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <pthread.h>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr unsigned long long kOrionNgxAppId = 231313132ULL;

// libnvidia-ngx.so.1 allocates a 1 MiB stack buffer (`sub $0x100000, %rsp`)
// inside its file/signature verification path during Init and CreateFeature.
// JVM render threads on Linux default to a 1 MiB stack (-Xss1m), so calling
// NGX directly on the render thread jumps past the stack guard page (SIGSEGV).
// Run Init/CreateFeature synchronously on a pthread with an 8 MiB stack so
// Orion works reliably on Linux regardless of JVM -Xss settings.
void runOnLargeStack(const std::function<void()>& fn) {
    struct Payload {
        const std::function<void()>* fn;
    } payload{&fn};

    auto entry = [](void* arg) -> void* {
        auto* p = static_cast<Payload*>(arg);
        (*p->fn)();
        return nullptr;
    };

    pthread_attr_t attr{};
    if (pthread_attr_init(&attr) == 0) {
        pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);
        pthread_t tid{};
        if (pthread_create(&tid, &attr, entry, &payload) == 0) {
            pthread_join(tid, nullptr);
            pthread_attr_destroy(&attr);
            return;
        }
        pthread_attr_destroy(&attr);
    }
    fn();
}

struct LinuxFrameTokenImpl {
    uint32_t frameIndex = 0u;
};

struct NgxFeatureState {
    NVSDK_NGX_Handle* handle = nullptr;
    uint32_t renderWidth = 0u;
    uint32_t renderHeight = 0u;
    uint32_t outputWidth = 0u;
    uint32_t outputHeight = 0u;
    int perfQuality = -1;
    int createFlags = 0;
    uint32_t roughnessMode = 0u;
    uint32_t depthType = 0u;
    uint32_t preset = 0u;
};

std::mutex g_ngxMutex;
bool g_ngxInitialized = false;
VkDevice g_ngxDevice = VK_NULL_HANDLE;
NVSDK_NGX_Parameter* g_ngxCapParams = nullptr;
NVSDK_NGX_Parameter* g_ngxEvalParams = nullptr;

NgxFeatureState g_rrState{};
NgxFeatureState g_srState{};

sl::DLSSDOptions g_cachedRrOptions{};
sl::DLSSOptions g_cachedSrOptions{};
sl::Constants g_cachedConstants{};
bool g_hasCachedConstants = false;

LinuxFrameTokenImpl g_frameTokens[8]{};
std::atomic<uint32_t> g_frameTokenCursor{0u};

std::wstring utf8ToWide(const std::string& s) {
    std::wstring w;
    w.reserve(s.size());
    for (unsigned char c : s) {
        w.push_back(static_cast<wchar_t>(c));
    }
    return w;
}

NVSDK_NGX_PerfQuality_Value toNgxPerfQuality(sl::DLSSMode mode) {
    switch (mode) {
        case sl::DLSSMode::eMaxPerformance:   return NVSDK_NGX_PerfQuality_Value_MaxPerf;
        case sl::DLSSMode::eBalanced:         return NVSDK_NGX_PerfQuality_Value_Balanced;
        case sl::DLSSMode::eMaxQuality:       return NVSDK_NGX_PerfQuality_Value_MaxQuality;
        case sl::DLSSMode::eUltraPerformance: return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
        case sl::DLSSMode::eUltraQuality:     return NVSDK_NGX_PerfQuality_Value_UltraQuality;
        case sl::DLSSMode::eDLAA:             return NVSDK_NGX_PerfQuality_Value_DLAA;
        default:                              return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    }
}

uint32_t activeRrPreset(const sl::DLSSDOptions& opts) {
    switch (opts.mode) {
        case sl::DLSSMode::eDLAA:             return static_cast<uint32_t>(opts.dlaaPreset);
        case sl::DLSSMode::eMaxQuality:       return static_cast<uint32_t>(opts.qualityPreset);
        case sl::DLSSMode::eBalanced:         return static_cast<uint32_t>(opts.balancedPreset);
        case sl::DLSSMode::eMaxPerformance:   return static_cast<uint32_t>(opts.performancePreset);
        case sl::DLSSMode::eUltraPerformance: return static_cast<uint32_t>(opts.ultraPerformancePreset);
        case sl::DLSSMode::eUltraQuality:     return static_cast<uint32_t>(opts.ultraQualityPreset);
        default:                              return static_cast<uint32_t>(sl::DLSSDPreset::eDefault);
    }
}

uint32_t activeSrPreset(const sl::DLSSOptions& opts) {
    switch (opts.mode) {
        case sl::DLSSMode::eDLAA:             return static_cast<uint32_t>(opts.dlaaPreset);
        case sl::DLSSMode::eMaxQuality:       return static_cast<uint32_t>(opts.qualityPreset);
        case sl::DLSSMode::eBalanced:         return static_cast<uint32_t>(opts.balancedPreset);
        case sl::DLSSMode::eMaxPerformance:   return static_cast<uint32_t>(opts.performancePreset);
        case sl::DLSSMode::eUltraPerformance: return static_cast<uint32_t>(opts.ultraPerformancePreset);
        case sl::DLSSMode::eUltraQuality:     return static_cast<uint32_t>(opts.ultraQualityPreset);
        default:                              return static_cast<uint32_t>(sl::DLSSPreset::eDefault);
    }
}

void releaseFeatureLocked(NgxFeatureState& state) {
    if (state.handle != nullptr) {
        if (g_ngxDevice != VK_NULL_HANDLE) {
            vkDeviceWaitIdle(g_ngxDevice);
        }
        NVSDK_NGX_VULKAN_ReleaseFeature(state.handle);
        state.handle = nullptr;
    }
    state = NgxFeatureState{};
}

sl::Result ngxToSlResult(NVSDK_NGX_Result r) {
    if (NVSDK_NGX_SUCCEED(r)) {
        return sl::Result::eOk;
    }
    if (r == NVSDK_NGX_Result_FAIL_OutOfGPUMemory) {
        return sl::Result::eWarnOutOfVRAM;
    }
    return sl::Result::eErrorNGXFailed;
}

sl::Result linuxNgxGetNewFrameToken(sl::FrameToken*& frameToken, const uint32_t* frameIndex) {
    const uint32_t slot = g_frameTokenCursor.fetch_add(1u, std::memory_order_relaxed) & 7u;
    g_frameTokens[slot].frameIndex = frameIndex ? *frameIndex : slot;
    frameToken = reinterpret_cast<sl::FrameToken*>(&g_frameTokens[slot]);
    return sl::Result::eOk;
}

sl::Result linuxNgxSetConstants(
    const sl::Constants& values,
    const sl::FrameToken&,
    const sl::ViewportHandle&) {
    std::lock_guard<std::mutex> lock(g_ngxMutex);
    g_cachedConstants = values;
    g_hasCachedConstants = true;
    return sl::Result::eOk;
}

sl::Result linuxNgxDLSSDGetOptimalSettings(
    const sl::DLSSDOptions& options,
    sl::DLSSDOptimalSettings& settings) {
    std::lock_guard<std::mutex> lock(g_ngxMutex);
    if (!g_ngxInitialized || !g_ngxCapParams || options.mode == sl::DLSSMode::eOff) {
        return sl::Result::eErrorFeatureNotSupported;
    }

    void* callback = nullptr;
    NVSDK_NGX_Parameter_GetVoidPointer(
        g_ngxCapParams,
        NVSDK_NGX_Parameter_DLSSDOptimalSettingsCallback,
        &callback);
    if (!callback) {
        return sl::Result::eErrorFeatureNotSupported;
    }

    const NVSDK_NGX_PerfQuality_Value pq = toNgxPerfQuality(options.mode);
    NVSDK_NGX_Parameter_SetUI(g_ngxCapParams, NVSDK_NGX_Parameter_Width, options.outputWidth);
    NVSDK_NGX_Parameter_SetUI(g_ngxCapParams, NVSDK_NGX_Parameter_Height, options.outputHeight);
    NVSDK_NGX_Parameter_SetI(g_ngxCapParams, NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(pq));
    NVSDK_NGX_Parameter_SetI(g_ngxCapParams, NVSDK_NGX_Parameter_RTXValue, 0);

    auto fn = reinterpret_cast<PFN_NVSDK_NGX_DLSS_GetOptimalSettingsCallback>(callback);
    const NVSDK_NGX_Result res = fn(g_ngxCapParams);
    if (NVSDK_NGX_FAILED(res)) {
        return ngxToSlResult(res);
    }

    unsigned int optW = 0u, optH = 0u, maxW = 0u, maxH = 0u, minW = 0u, minH = 0u;
    float sharp = 0.0f;
    NVSDK_NGX_Parameter_GetUI(g_ngxCapParams, NVSDK_NGX_Parameter_OutWidth, &optW);
    NVSDK_NGX_Parameter_GetUI(g_ngxCapParams, NVSDK_NGX_Parameter_OutHeight, &optH);
    maxW = minW = optW;
    maxH = minH = optH;
    NVSDK_NGX_Parameter_GetUI(g_ngxCapParams, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width, &maxW);
    NVSDK_NGX_Parameter_GetUI(g_ngxCapParams, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height, &maxH);
    NVSDK_NGX_Parameter_GetUI(g_ngxCapParams, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width, &minW);
    NVSDK_NGX_Parameter_GetUI(g_ngxCapParams, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height, &minH);
    NVSDK_NGX_Parameter_GetF(g_ngxCapParams, NVSDK_NGX_Parameter_Sharpness, &sharp);

    if (optW == 0u || optH == 0u) {
        return sl::Result::eErrorInvalidParameter;
    }

    settings.optimalRenderWidth = optW;
    settings.optimalRenderHeight = optH;
    settings.optimalSharpness = sharp;
    settings.renderWidthMin = minW;
    settings.renderHeightMin = minH;
    settings.renderWidthMax = maxW;
    settings.renderHeightMax = maxH;
    return sl::Result::eOk;
}

sl::Result linuxNgxDLSSGetOptimalSettings(
    const sl::DLSSOptions& options,
    sl::DLSSOptimalSettings& settings) {
    std::lock_guard<std::mutex> lock(g_ngxMutex);
    if (!g_ngxInitialized || !g_ngxCapParams || options.mode == sl::DLSSMode::eOff) {
        return sl::Result::eErrorFeatureNotSupported;
    }

    void* callback = nullptr;
    NVSDK_NGX_Parameter_GetVoidPointer(
        g_ngxCapParams,
        NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback,
        &callback);
    if (!callback) {
        return sl::Result::eErrorFeatureNotSupported;
    }

    NVSDK_NGX_Parameter_SetUI(g_ngxCapParams, NVSDK_NGX_Parameter_Width, options.outputWidth);
    NVSDK_NGX_Parameter_SetUI(g_ngxCapParams, NVSDK_NGX_Parameter_Height, options.outputHeight);
    NVSDK_NGX_Parameter_SetI(g_ngxCapParams, NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(toNgxPerfQuality(options.mode)));
    NVSDK_NGX_Parameter_SetI(g_ngxCapParams, NVSDK_NGX_Parameter_RTXValue, 0);

    auto fn = reinterpret_cast<PFN_NVSDK_NGX_DLSS_GetOptimalSettingsCallback>(callback);
    const NVSDK_NGX_Result res = fn(g_ngxCapParams);
    if (NVSDK_NGX_FAILED(res)) {
        return ngxToSlResult(res);
    }

    unsigned int optW = 0u, optH = 0u, maxW = 0u, maxH = 0u, minW = 0u, minH = 0u;
    float sharp = 0.0f;
    NVSDK_NGX_Parameter_GetUI(g_ngxCapParams, NVSDK_NGX_Parameter_OutWidth, &optW);
    NVSDK_NGX_Parameter_GetUI(g_ngxCapParams, NVSDK_NGX_Parameter_OutHeight, &optH);
    maxW = minW = optW;
    maxH = minH = optH;
    NVSDK_NGX_Parameter_GetUI(g_ngxCapParams, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width, &maxW);
    NVSDK_NGX_Parameter_GetUI(g_ngxCapParams, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height, &maxH);
    NVSDK_NGX_Parameter_GetUI(g_ngxCapParams, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width, &minW);
    NVSDK_NGX_Parameter_GetUI(g_ngxCapParams, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height, &minH);
    NVSDK_NGX_Parameter_GetF(g_ngxCapParams, NVSDK_NGX_Parameter_Sharpness, &sharp);
    if (optW == 0u || optH == 0u) {
        return sl::Result::eErrorInvalidParameter;
    }

    settings.optimalRenderWidth = optW;
    settings.optimalRenderHeight = optH;
    settings.optimalSharpness = sharp;
    settings.renderWidthMin = minW;
    settings.renderHeightMin = minH;
    settings.renderWidthMax = maxW;
    settings.renderHeightMax = maxH;
    return sl::Result::eOk;
}

sl::Result linuxNgxDLSSDSetOptions(
    const sl::ViewportHandle&,
    const sl::DLSSDOptions& options) {
    std::lock_guard<std::mutex> lock(g_ngxMutex);
    if (!g_ngxInitialized || !g_ngxEvalParams) {
        return sl::Result::eErrorFeatureNotSupported;
    }
    g_cachedRrOptions = options;
    NVSDK_NGX_Parameter_SetUI(g_ngxEvalParams, NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_DLAA, static_cast<unsigned int>(options.dlaaPreset));
    NVSDK_NGX_Parameter_SetUI(g_ngxEvalParams, NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Quality, static_cast<unsigned int>(options.qualityPreset));
    NVSDK_NGX_Parameter_SetUI(g_ngxEvalParams, NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Balanced, static_cast<unsigned int>(options.balancedPreset));
    NVSDK_NGX_Parameter_SetUI(g_ngxEvalParams, NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Performance, static_cast<unsigned int>(options.performancePreset));
    NVSDK_NGX_Parameter_SetUI(g_ngxEvalParams, NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_UltraPerformance, static_cast<unsigned int>(options.ultraPerformancePreset));
    NVSDK_NGX_Parameter_SetUI(g_ngxEvalParams, NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_UltraQuality, static_cast<unsigned int>(options.ultraQualityPreset));
    return sl::Result::eOk;
}

sl::Result linuxNgxDLSSSetOptions(
    const sl::ViewportHandle&,
    const sl::DLSSOptions& options) {
    std::lock_guard<std::mutex> lock(g_ngxMutex);
    if (!g_ngxInitialized || !g_ngxEvalParams) {
        return sl::Result::eErrorFeatureNotSupported;
    }
    g_cachedSrOptions = options;
    NVSDK_NGX_Parameter_SetUI(g_ngxEvalParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, static_cast<unsigned int>(options.dlaaPreset));
    NVSDK_NGX_Parameter_SetUI(g_ngxEvalParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, static_cast<unsigned int>(options.qualityPreset));
    NVSDK_NGX_Parameter_SetUI(g_ngxEvalParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, static_cast<unsigned int>(options.balancedPreset));
    NVSDK_NGX_Parameter_SetUI(g_ngxEvalParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, static_cast<unsigned int>(options.performancePreset));
    NVSDK_NGX_Parameter_SetUI(g_ngxEvalParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, static_cast<unsigned int>(options.ultraPerformancePreset));
    NVSDK_NGX_Parameter_SetUI(g_ngxEvalParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, static_cast<unsigned int>(options.ultraQualityPreset));
    return sl::Result::eOk;
}

sl::Result linuxNgxDLSSDGetState(const sl::ViewportHandle&, sl::DLSSDState& state) {
    std::lock_guard<std::mutex> lock(g_ngxMutex);
    state.estimatedVRAMUsageInBytes = 0u;
    if (!g_ngxInitialized || !g_ngxCapParams || !g_rrState.handle) {
        return sl::Result::eOk;
    }
    void* callback = nullptr;
    NVSDK_NGX_Parameter_GetVoidPointer(g_ngxCapParams, NVSDK_NGX_Parameter_DLSSDGetStatsCallback, &callback);
    if (callback) {
        auto fn = reinterpret_cast<PFN_NVSDK_NGX_DLSS_GetStatsCallback>(callback);
        if (NVSDK_NGX_SUCCEED(fn(g_ngxCapParams))) {
            unsigned long long bytes = 0ull;
            NVSDK_NGX_Parameter_GetULL(g_ngxCapParams, NVSDK_NGX_Parameter_SizeInBytes, &bytes);
            state.estimatedVRAMUsageInBytes = static_cast<uint64_t>(bytes);
        }
    }
    return sl::Result::eOk;
}

sl::Result linuxNgxDLSSGetState(const sl::ViewportHandle&, sl::DLSSState& state) {
    std::lock_guard<std::mutex> lock(g_ngxMutex);
    state.estimatedVRAMUsageInBytes = 0u;
    if (!g_ngxInitialized || !g_ngxCapParams || !g_srState.handle) {
        return sl::Result::eOk;
    }
    void* callback = nullptr;
    NVSDK_NGX_Parameter_GetVoidPointer(g_ngxCapParams, NVSDK_NGX_Parameter_DLSSGetStatsCallback, &callback);
    if (callback) {
        auto fn = reinterpret_cast<PFN_NVSDK_NGX_DLSS_GetStatsCallback>(callback);
        if (NVSDK_NGX_SUCCEED(fn(g_ngxCapParams))) {
            unsigned long long bytes = 0ull;
            NVSDK_NGX_Parameter_GetULL(g_ngxCapParams, NVSDK_NGX_Parameter_SizeInBytes, &bytes);
            state.estimatedVRAMUsageInBytes = static_cast<uint64_t>(bytes);
        }
    }
    return sl::Result::eOk;
}

sl::Result linuxNgxFreeResources(sl::Feature feature, const sl::ViewportHandle&) {
    std::lock_guard<std::mutex> lock(g_ngxMutex);
    if (feature == sl::kFeatureDLSS_RR) {
        releaseFeatureLocked(g_rrState);
    } else if (feature == sl::kFeatureDLSS) {
        releaseFeatureLocked(g_srState);
    }
    return sl::Result::eOk;
}

sl::Result linuxNgxSetFeatureLoaded(sl::Feature, bool) {
    return sl::Result::eErrorFeatureNotSupported;
}

sl::Result linuxNgxGetFeatureFunction(sl::Feature, const char*, void*& outFn) {
    outFn = nullptr;
    return sl::Result::eErrorFeatureNotSupported;
}

sl::Result linuxNgxIsFeatureSupported(sl::Feature feature, const sl::AdapterInfo&) {
    if (feature == sl::kFeatureDLSS_RR && g_dlssRRReady) {
        return sl::Result::eOk;
    }
    if (feature == sl::kFeatureDLSS && g_dlssReady) {
        return sl::Result::eOk;
    }
    return sl::Result::eErrorFeatureNotSupported;
}

sl::Result linuxNgxShutdown() {
    shutdownLinuxNgx();
    return sl::Result::eOk;
}

struct TaggedRes {
    const sl::Resource* res = nullptr;
    sl::Extent extent{};
    NVSDK_NGX_Resource_VK vkRes{};
    bool valid = false;

    void fill(const sl::ResourceTag& tag, bool readWrite) {
        if (!tag.resource || !tag.resource->native || !tag.resource->view) {
            return;
        }
        res = tag.resource;
        extent = tag.extent;
        if (extent.width == 0u) extent.width = res->width;
        if (extent.height == 0u) extent.height = res->height;

        VkImageSubresourceRange range{};
        range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        range.baseMipLevel = 0u;
        range.levelCount = 1u;
        range.baseArrayLayer = 0u;
        range.layerCount = 1u;

        vkRes = NVSDK_NGX_Create_ImageView_Resource_VK(
            reinterpret_cast<VkImageView>(res->view),
            reinterpret_cast<VkImage>(res->native),
            range,
            static_cast<VkFormat>(res->nativeFormat),
            res->width,
            res->height,
            readWrite);
        valid = true;
    }

    NVSDK_NGX_Resource_VK* ptr() {
        return valid ? &vkRes : nullptr;
    }
};

void pushUniqueImage(std::vector<VkImage>& list, const TaggedRes& r) {
    if (!r.valid || !r.res || !r.res->native) {
        return;
    }
    VkImage img = reinterpret_cast<VkImage>(r.res->native);
    if (std::find(list.begin(), list.end(), img) == list.end()) {
        list.push_back(img);
    }
}

void transitionNgxResources(
    VkCommandBuffer cmd,
    const std::vector<VkImage>& readOnlyInputs,
    VkImage outputImage,
    bool enteringNgx) {
    std::vector<VkImageMemoryBarrier> barriers;
    barriers.reserve(readOnlyInputs.size() + 1u);

    for (VkImage img : readOnlyInputs) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        if (enteringNgx) {
            b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        } else {
            b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        }
        barriers.push_back(b);
    }

    if (outputImage != VK_NULL_HANDLE) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = outputImage;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        if (enteringNgx) {
            b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        } else {
            b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        }
        barriers.push_back(b);
    }

    if (!barriers.empty()) {
        vkCmdPipelineBarrier(
            cmd,
            enteringNgx ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            enteringNgx ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            0u,
            0u, nullptr,
            0u, nullptr,
            static_cast<uint32_t>(barriers.size()),
            barriers.data());
    }
}

sl::Result linuxNgxEvaluateFeature(
    sl::Feature feature,
    const sl::FrameToken&,
    const sl::BaseStructure** inputs,
    uint32_t numInputs,
    sl::CommandBuffer* slCmd) {
    std::lock_guard<std::mutex> lock(g_ngxMutex);

    if (!g_ngxInitialized || !g_ngxEvalParams || !g_hasCachedConstants || !slCmd || !inputs) {
        return sl::Result::eErrorMissingInputParameter;
    }

    const bool isRR = (feature == sl::kFeatureDLSS_RR);
    const bool isSR = (feature == sl::kFeatureDLSS);
    if (!isRR && !isSR) {
        return sl::Result::eErrorFeatureNotSupported;
    }

    VkCommandBuffer cmd = reinterpret_cast<VkCommandBuffer>(slCmd);

    TaggedRes colorIn{}, colorOut{}, hwDepth{}, linearDepth{}, mvec{};
    TaggedRes albedo{}, specAlbedo{}, normals{}, roughness{};
    TaggedRes specHitDist{}, specMvec{}, transparencyHint{}, exposure{};

    for (uint32_t i = 0u; i < numInputs; ++i) {
        if (!inputs[i] || inputs[i]->structType != sl::ResourceTag::s_structType) {
            continue;
        }
        const auto& tag = *reinterpret_cast<const sl::ResourceTag*>(inputs[i]);
        switch (tag.type) {
            case sl::kBufferTypeScalingInputColor:      colorIn.fill(tag, false); break;
            case sl::kBufferTypeScalingOutputColor:     colorOut.fill(tag, true); break;
            case sl::kBufferTypeDepth:                  hwDepth.fill(tag, false); break;
            case sl::kBufferTypeLinearDepth:            linearDepth.fill(tag, false); break;
            case sl::kBufferTypeMotionVectors:          mvec.fill(tag, false); break;
            case sl::kBufferTypeAlbedo:                 albedo.fill(tag, false); break;
            case sl::kBufferTypeSpecularAlbedo:         specAlbedo.fill(tag, false); break;
            case sl::kBufferTypeNormalRoughness:        normals.fill(tag, false); break;
            case sl::kBufferTypeNormals:                normals.fill(tag, false); break;
            case sl::kBufferTypeRoughness:              roughness.fill(tag, false); break;
            case sl::kBufferTypeSpecularHitDistance:    specHitDist.fill(tag, false); break;
            case sl::kBufferTypeSpecularMotionVectors:  specMvec.fill(tag, false); break;
            case sl::kBufferTypeTransparencyHint:       transparencyHint.fill(tag, false); break;
            case sl::kBufferTypeExposure:               exposure.fill(tag, false); break;
            default: break;
        }
    }

    TaggedRes& depth = linearDepth.valid ? linearDepth : hwDepth;
    if (!colorIn.valid || !colorOut.valid || !depth.valid || !mvec.valid) {
        return sl::Result::eErrorMissingInputParameter;
    }
    if (isRR && (!albedo.valid || !specAlbedo.valid || !normals.valid)) {
        return sl::Result::eErrorMissingInputParameter;
    }

    const uint32_t renderWidth = colorIn.extent.width;
    const uint32_t renderHeight = colorIn.extent.height;
    const uint32_t outputWidth = isRR
        ? (g_cachedRrOptions.outputWidth != sl::INVALID_UINT && g_cachedRrOptions.outputWidth > 0u
               ? g_cachedRrOptions.outputWidth : colorOut.extent.width)
        : (g_cachedSrOptions.outputWidth != sl::INVALID_UINT && g_cachedSrOptions.outputWidth > 0u
               ? g_cachedSrOptions.outputWidth : colorOut.extent.width);
    const uint32_t outputHeight = isRR
        ? (g_cachedRrOptions.outputHeight != sl::INVALID_UINT && g_cachedRrOptions.outputHeight > 0u
               ? g_cachedRrOptions.outputHeight : colorOut.extent.height)
        : (g_cachedSrOptions.outputHeight != sl::INVALID_UINT && g_cachedSrOptions.outputHeight > 0u
               ? g_cachedSrOptions.outputHeight : colorOut.extent.height);

    const sl::DLSSMode mode = isRR ? g_cachedRrOptions.mode : g_cachedSrOptions.mode;
    if (mode == sl::DLSSMode::eOff) {
        return sl::Result::eErrorInvalidIntegration;
    }
    const NVSDK_NGX_PerfQuality_Value pq = toNgxPerfQuality(mode);

    int createFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    if (mvec.extent.width > renderWidth || mvec.extent.height > renderHeight) {
        createFlags &= ~NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    }
    const bool isHdr = isRR
        ? (g_cachedRrOptions.colorBuffersHDR == sl::Boolean::eTrue)
        : (g_cachedSrOptions.colorBuffersHDR == sl::Boolean::eTrue);
    if (isHdr) {
        createFlags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
    }
    if (g_cachedConstants.depthInverted == sl::Boolean::eTrue) {
        createFlags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    }
    if (g_cachedConstants.motionVectorsJittered == sl::Boolean::eTrue) {
        createFlags |= NVSDK_NGX_DLSS_Feature_Flags_MVJittered;
    }
    const bool alphaUpscale = isRR
        ? (g_cachedRrOptions.alphaUpscalingEnabled == sl::Boolean::eTrue)
        : (g_cachedSrOptions.alphaUpscalingEnabled == sl::Boolean::eTrue);
    if (alphaUpscale) {
        createFlags |= NVSDK_NGX_DLSS_Feature_Flags_AlphaUpscaling;
    }

    const uint32_t roughnessMode = isRR
        ? (g_cachedRrOptions.normalRoughnessMode == sl::DLSSDNormalRoughnessMode::eUnpacked
               ? static_cast<uint32_t>(NVSDK_NGX_DLSS_Roughness_Mode_Unpacked)
               : static_cast<uint32_t>(NVSDK_NGX_DLSS_Roughness_Mode_Packed))
        : 0u;
    const uint32_t depthType = linearDepth.valid
        ? static_cast<uint32_t>(NVSDK_NGX_DLSS_Depth_Type_Linear)
        : static_cast<uint32_t>(NVSDK_NGX_DLSS_Depth_Type_HW);
    const uint32_t preset = isRR ? activeRrPreset(g_cachedRrOptions) : activeSrPreset(g_cachedSrOptions);

    NgxFeatureState& state = isRR ? g_rrState : g_srState;
    const bool needCreate =
        state.handle == nullptr ||
        state.renderWidth != renderWidth ||
        state.renderHeight != renderHeight ||
        state.outputWidth != outputWidth ||
        state.outputHeight != outputHeight ||
        state.perfQuality != static_cast<int>(pq) ||
        state.createFlags != createFlags ||
        state.roughnessMode != roughnessMode ||
        state.depthType != depthType ||
        state.preset != preset;

    bool justCreated = false;
    if (needCreate) {
        releaseFeatureLocked(state);

        NVSDK_NGX_Result createRes = NVSDK_NGX_Result_Fail;
        runOnLargeStack([&]() {
            if (isRR) {
                NVSDK_NGX_DLSSD_Create_Params cp{};
                cp.InWidth = renderWidth;
                cp.InHeight = renderHeight;
                cp.InTargetWidth = outputWidth;
                cp.InTargetHeight = outputHeight;
                cp.InPerfQualityValue = pq;
                cp.InFeatureCreateFlags = createFlags;
                cp.InEnableOutputSubrects = false;
                cp.InDenoiseMode = NVSDK_NGX_DLSS_Denoise_Mode_DLUnified;
                cp.InRoughnessMode = static_cast<NVSDK_NGX_DLSS_Roughness_Mode>(roughnessMode);
                cp.InUseHWDepth = static_cast<NVSDK_NGX_DLSS_Depth_Type>(depthType);

                NVSDK_NGX_Parameter_SetI(g_ngxEvalParams, NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);
                createRes = NGX_VULKAN_CREATE_DLSSD_EXT1(
                    g_ngxDevice, cmd, 1u, 1u, &state.handle, g_ngxEvalParams, &cp);
            } else {
                NVSDK_NGX_DLSS_Create_Params cp{};
                cp.Feature.InWidth = renderWidth;
                cp.Feature.InHeight = renderHeight;
                cp.Feature.InTargetWidth = outputWidth;
                cp.Feature.InTargetHeight = outputHeight;
                cp.Feature.InPerfQualityValue = pq;
                cp.InFeatureCreateFlags = createFlags;
                cp.InEnableOutputSubrects = false;

                NVSDK_NGX_Parameter_SetI(g_ngxEvalParams, NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);
                createRes = NGX_VULKAN_CREATE_DLSS_EXT1(
                    g_ngxDevice, cmd, 1u, 1u, &state.handle, g_ngxEvalParams, &cp);
            }
        });

        fprintf(
            stderr,
            "[LINUX NGX] CreateFeature(%s) %ux%u -> %ux%u pq=%d flags=0x%x preset=%u res=0x%x handle=%p\n",
            isRR ? "DLSS-RR" : "DLSS-SR",
            renderWidth, renderHeight,
            outputWidth, outputHeight,
            static_cast<int>(pq),
            createFlags,
            preset,
            static_cast<unsigned>(createRes),
            reinterpret_cast<void*>(state.handle));
        fflush(stderr);

        {
            std::ostringstream oss;
            oss << "[LINUX NGX] CreateFeature(" << (isRR ? "DLSS-RR" : "DLSS-SR") << ") "
                << renderWidth << "x" << renderHeight << " -> "
                << outputWidth << "x" << outputHeight
                << " pq=" << static_cast<int>(pq)
                << " flags=0x" << std::hex << createFlags << std::dec
                << " preset=" << preset
                << " res=0x" << std::hex << static_cast<unsigned>(createRes) << std::dec;
            RTLogFlushed(oss.str());
        }

        if (NVSDK_NGX_FAILED(createRes) || state.handle == nullptr) {
            state = NgxFeatureState{};
            return ngxToSlResult(createRes);
        }

        state.renderWidth = renderWidth;
        state.renderHeight = renderHeight;
        state.outputWidth = outputWidth;
        state.outputHeight = outputHeight;
        state.perfQuality = static_cast<int>(pq);
        state.createFlags = createFlags;
        state.roughnessMode = roughnessMode;
        state.depthType = depthType;
        state.preset = preset;
        justCreated = true;
    }

    std::vector<VkImage> readOnlyInputs;
    readOnlyInputs.reserve(12u);
    pushUniqueImage(readOnlyInputs, colorIn);
    pushUniqueImage(readOnlyInputs, depth);
    pushUniqueImage(readOnlyInputs, mvec);
    pushUniqueImage(readOnlyInputs, albedo);
    pushUniqueImage(readOnlyInputs, specAlbedo);
    pushUniqueImage(readOnlyInputs, normals);
    pushUniqueImage(readOnlyInputs, roughness);
    pushUniqueImage(readOnlyInputs, specHitDist);
    pushUniqueImage(readOnlyInputs, specMvec);
    pushUniqueImage(readOnlyInputs, transparencyHint);
    pushUniqueImage(readOnlyInputs, exposure);

    VkImage outputImg = reinterpret_cast<VkImage>(colorOut.res->native);
    transitionNgxResources(cmd, readOnlyInputs, outputImg, true);

    const float mvScaleX = g_cachedConstants.mvecScale.x * static_cast<float>(renderWidth);
    const float mvScaleY = g_cachedConstants.mvecScale.y * static_cast<float>(renderHeight);
    const int resetFlag = (g_cachedConstants.reset == sl::Boolean::eTrue || justCreated) ? 1 : 0;

    NVSDK_NGX_Result evalRes = NVSDK_NGX_Result_Fail;
    if (isRR) {
        NVSDK_NGX_VK_DLSSD_Eval_Params ep{};
        ep.pInColor = colorIn.ptr();
        ep.pInOutput = colorOut.ptr();
        ep.pInDepth = depth.ptr();
        ep.pInMotionVectors = mvec.ptr();
        ep.pInDiffuseAlbedo = albedo.ptr();
        ep.pInSpecularAlbedo = specAlbedo.ptr();
        ep.pInNormals = normals.ptr();
        ep.pInRoughness = roughness.ptr();
        ep.pInSpecularHitDistance = specHitDist.ptr();
        ep.pInMotionVectorsReflections = specMvec.ptr();
        ep.pInTransparencyMask = transparencyHint.ptr();
        ep.pInExposureTexture = exposure.ptr();

        ep.InJitterOffsetX = g_cachedConstants.jitterOffset.x;
        ep.InJitterOffsetY = g_cachedConstants.jitterOffset.y;
        ep.InMVScaleX = mvScaleX;
        ep.InMVScaleY = mvScaleY;
        ep.InReset = resetFlag;
        ep.InRenderSubrectDimensions = {renderWidth, renderHeight};
        ep.InColorSubrectBase = {colorIn.extent.left, colorIn.extent.top};
        ep.InOutputSubrectBase = {colorOut.extent.left, colorOut.extent.top};
        ep.InDepthSubrectBase = {depth.extent.left, depth.extent.top};
        ep.InMVSubrectBase = {mvec.extent.left, mvec.extent.top};
        ep.InDiffuseAlbedoSubrectBase = {albedo.extent.left, albedo.extent.top};
        ep.InSpecularAlbedoSubrectBase = {specAlbedo.extent.left, specAlbedo.extent.top};
        ep.InNormalsSubrectBase = {normals.extent.left, normals.extent.top};
        ep.InRoughnessSubrectBase = {roughness.extent.left, roughness.extent.top};
        ep.InSpecularHitDistanceSubrectBase = {specHitDist.extent.left, specHitDist.extent.top};
        ep.InTranslucencySubrectBase = {transparencyHint.extent.left, transparencyHint.extent.top};
        ep.InPreExposure = g_cachedRrOptions.preExposure;
        ep.InExposureScale = g_cachedRrOptions.exposureScale;
        ep.pInWorldToViewMatrix = reinterpret_cast<float*>(&g_cachedRrOptions.worldToCameraView);
        ep.pInViewToClipMatrix = reinterpret_cast<float*>(&g_cachedConstants.cameraViewToClip);

        evalRes = NGX_VULKAN_EVALUATE_DLSSD_EXT(cmd, state.handle, g_ngxEvalParams, &ep);
    } else {
        NVSDK_NGX_VK_DLSS_Eval_Params ep{};
        ep.Feature.pInColor = colorIn.ptr();
        ep.Feature.pInOutput = colorOut.ptr();
        ep.pInDepth = depth.ptr();
        ep.pInMotionVectors = mvec.ptr();
        ep.pInExposureTexture = exposure.ptr();
        ep.pInTransparencyMask = transparencyHint.ptr();

        ep.InJitterOffsetX = g_cachedConstants.jitterOffset.x;
        ep.InJitterOffsetY = g_cachedConstants.jitterOffset.y;
        ep.InMVScaleX = mvScaleX;
        ep.InMVScaleY = mvScaleY;
        ep.InReset = resetFlag;
        ep.InRenderSubrectDimensions = {renderWidth, renderHeight};
        ep.InColorSubrectBase = {colorIn.extent.left, colorIn.extent.top};
        ep.InOutputSubrectBase = {colorOut.extent.left, colorOut.extent.top};
        ep.InDepthSubrectBase = {depth.extent.left, depth.extent.top};
        ep.InMVSubrectBase = {mvec.extent.left, mvec.extent.top};
        ep.InPreExposure = g_cachedSrOptions.preExposure;
        ep.InExposureScale = g_cachedSrOptions.exposureScale;

        evalRes = NGX_VULKAN_EVALUATE_DLSS_EXT(cmd, state.handle, g_ngxEvalParams, &ep);
    }

    transitionNgxResources(cmd, readOnlyInputs, outputImg, false);

    return ngxToSlResult(evalRes);
}

} // namespace

void initLinuxNgxEarly() {
    std::lock_guard<std::mutex> lock(g_ngxMutex);

    g_slInitialized = true;
    g_fgRequirementsReady = false;
    g_slDeviceConfigured = false;
    g_dlssGSupported = false;
    g_dlssGReady = false;
    g_reflexSupported = false;
    g_reflexLowLatencyAvailable = false;
    g_pclSupported = false;

    g_slGetNewFrameToken = &linuxNgxGetNewFrameToken;
    g_slSetConstants = &linuxNgxSetConstants;
    g_slEvaluateFeature = &linuxNgxEvaluateFeature;
    g_slFreeResources = &linuxNgxFreeResources;
    g_slShutdown = &linuxNgxShutdown;
    g_slSetFeatureLoaded = &linuxNgxSetFeatureLoaded;
    g_slGetFeatureFunction = &linuxNgxGetFeatureFunction;
    g_slIsFeatureSupported = &linuxNgxIsFeatureSupported;

    fprintf(stderr, "[LINUX NGX] Early init ready (native Vulkan NGX DLSS-RR/SR backend)\n");
    fflush(stderr);
}

void initLinuxNgxInternal() {
    std::lock_guard<std::mutex> lock(g_ngxMutex);

    if (g_instance == VK_NULL_HANDLE ||
        g_physicalDevice == VK_NULL_HANDLE ||
        g_device == VK_NULL_HANDLE) {
        return;
    }

    if (g_ngxInitialized && g_ngxDevice == g_device) {
        return;
    }

    if (g_ngxInitialized && g_ngxDevice != VK_NULL_HANDLE) {
        releaseFeatureLocked(g_rrState);
        releaseFeatureLocked(g_srState);
        if (g_ngxEvalParams) {
            NVSDK_NGX_VULKAN_DestroyParameters(g_ngxEvalParams);
            g_ngxEvalParams = nullptr;
        }
        if (g_ngxCapParams) {
            NVSDK_NGX_VULKAN_DestroyParameters(g_ngxCapParams);
            g_ngxCapParams = nullptr;
        }
        NVSDK_NGX_VULKAN_Shutdown1(g_ngxDevice);
        g_ngxInitialized = false;
        g_ngxDevice = VK_NULL_HANDLE;
    }

    const std::string backendDir = GetRTXBackendDirectory();
    std::string dataDir = ResolveRTXRuntimePath("ngx_cache");
    if (dataDir.empty()) {
        dataDir = "/tmp/orion_ngx_cache";
    }
    std::error_code ec;
    std::filesystem::create_directories(dataDir, ec);

    std::vector<std::wstring> searchPathStorage;
    if (!backendDir.empty()) {
        searchPathStorage.push_back(utf8ToWide(backendDir));
    }
    searchPathStorage.push_back(L"/usr/lib");
    searchPathStorage.push_back(L"/usr/lib64");
    searchPathStorage.push_back(L"/usr/lib/x86_64-linux-gnu");

    std::vector<const wchar_t*> searchPathPtrs;
    searchPathPtrs.reserve(searchPathStorage.size());
    for (const auto& ws : searchPathStorage) {
        searchPathPtrs.push_back(ws.c_str());
    }

    NVSDK_NGX_FeatureCommonInfo commonInfo{};
    commonInfo.PathListInfo.Path = searchPathPtrs.data();
    commonInfo.PathListInfo.Length = static_cast<unsigned int>(searchPathPtrs.size());

    const std::wstring dataDirW = utf8ToWide(dataDir);

    NVSDK_NGX_Result initRes = NVSDK_NGX_Result_Fail;
    NVSDK_NGX_Result capRes = NVSDK_NGX_Result_Fail;
    NVSDK_NGX_Result allocRes = NVSDK_NGX_Result_Fail;
    runOnLargeStack([&]() {
        initRes = NVSDK_NGX_VULKAN_Init(
            kOrionNgxAppId,
            dataDirW.c_str(),
            g_instance,
            g_physicalDevice,
            g_device,
            vkGetInstanceProcAddr,
            vkGetDeviceProcAddr,
            &commonInfo,
            NVSDK_NGX_Version_API);
        if (NVSDK_NGX_SUCCEED(initRes)) {
            capRes = NVSDK_NGX_VULKAN_GetCapabilityParameters(&g_ngxCapParams);
            allocRes = NVSDK_NGX_VULKAN_AllocateParameters(&g_ngxEvalParams);
        }
    });

    if (NVSDK_NGX_FAILED(initRes)) {
        fprintf(
            stderr,
            "[LINUX NGX] NVSDK_NGX_VULKAN_Init failed res=0x%x backendDir=%s\n",
            static_cast<unsigned>(initRes),
            backendDir.c_str());
        fflush(stderr);
        RTLogFlushed("[LINUX NGX] NVSDK_NGX_VULKAN_Init failed res=0x" + RTXHex(static_cast<uint64_t>(static_cast<uint32_t>(initRes))));
        g_dlssRRSupported = false;
        g_dlssRRReady = false;
        g_dlssReady = false;
        return;
    }

    if (NVSDK_NGX_FAILED(capRes) || NVSDK_NGX_FAILED(allocRes) || !g_ngxCapParams || !g_ngxEvalParams) {
        fprintf(
            stderr,
            "[LINUX NGX] Parameter allocation failed cap=0x%x alloc=0x%x\n",
            static_cast<unsigned>(capRes),
            static_cast<unsigned>(allocRes));
        fflush(stderr);
        if (g_ngxEvalParams) {
            NVSDK_NGX_VULKAN_DestroyParameters(g_ngxEvalParams);
            g_ngxEvalParams = nullptr;
        }
        if (g_ngxCapParams) {
            NVSDK_NGX_VULKAN_DestroyParameters(g_ngxCapParams);
            g_ngxCapParams = nullptr;
        }
        NVSDK_NGX_VULKAN_Shutdown1(g_device);
        return;
    }

    int srAvail = 0;
    int rrAvail = 0;
    NVSDK_NGX_Parameter_GetI(g_ngxCapParams, NVSDK_NGX_Parameter_SuperSampling_Available, &srAvail);
    NVSDK_NGX_Parameter_GetI(g_ngxCapParams, NVSDK_NGX_Parameter_SuperSamplingDenoising_Available, &rrAvail);

    g_ngxInitialized = true;
    g_ngxDevice = g_device;
    g_slInitialized = true;
    g_slDeviceConfigured = false; // Keep swapchain/surface on native Vulkan (no Streamline interposer on Linux)
    g_dlssRRSupported = (rrAvail != 0);
    g_dlssRRReady = (rrAvail != 0);
    g_dlssReady = (srAvail != 0);
    g_dlssGSupported = false;
    g_dlssGReady = false;

    g_slGetNewFrameToken = &linuxNgxGetNewFrameToken;
    g_slSetConstants = &linuxNgxSetConstants;
    g_slEvaluateFeature = &linuxNgxEvaluateFeature;
    g_slFreeResources = &linuxNgxFreeResources;
    g_slShutdown = &linuxNgxShutdown;
    g_slSetFeatureLoaded = &linuxNgxSetFeatureLoaded;
    g_slGetFeatureFunction = &linuxNgxGetFeatureFunction;
    g_slIsFeatureSupported = &linuxNgxIsFeatureSupported;

    g_slDLSSDGetOptimalSettings = g_dlssRRReady ? &linuxNgxDLSSDGetOptimalSettings : nullptr;
    g_slDLSSDSetOptions = g_dlssRRReady ? &linuxNgxDLSSDSetOptions : nullptr;
    g_slDLSSDGetState = g_dlssRRReady ? &linuxNgxDLSSDGetState : nullptr;

    g_slDLSSGetOptimalSettings = g_dlssReady ? &linuxNgxDLSSGetOptimalSettings : nullptr;
    g_slDLSSSetOptions = g_dlssReady ? &linuxNgxDLSSSetOptions : nullptr;
    g_slDLSSGetState = g_dlssReady ? &linuxNgxDLSSGetState : nullptr;

    g_slSessionEpoch.fetch_add(1u, std::memory_order_relaxed);

    fprintf(
        stderr,
        "[LINUX NGX] Initialized successfully: DLSS-RR=%d DLSS-SR=%d backendDir=%s\n",
        g_dlssRRReady ? 1 : 0,
        g_dlssReady ? 1 : 0,
        backendDir.c_str());
    fflush(stderr);

    RTLogFlushed(
        std::string("[LINUX NGX] Initialized: DLSS-RR=") + (g_dlssRRReady ? "1" : "0") +
        " DLSS-SR=" + (g_dlssReady ? "1" : "0") +
        " backendDir=" + backendDir);
}

void shutdownLinuxNgx() {
    std::lock_guard<std::mutex> lock(g_ngxMutex);
    if (!g_ngxInitialized) {
        return;
    }
    releaseFeatureLocked(g_rrState);
    releaseFeatureLocked(g_srState);
    if (g_ngxEvalParams) {
        NVSDK_NGX_VULKAN_DestroyParameters(g_ngxEvalParams);
        g_ngxEvalParams = nullptr;
    }
    if (g_ngxCapParams) {
        NVSDK_NGX_VULKAN_DestroyParameters(g_ngxCapParams);
        g_ngxCapParams = nullptr;
    }
    if (g_ngxDevice != VK_NULL_HANDLE) {
        NVSDK_NGX_VULKAN_Shutdown1(g_ngxDevice);
    }
    g_ngxDevice = VK_NULL_HANDLE;
    g_ngxInitialized = false;
    g_dlssRRReady = false;
    g_dlssReady = false;
}

#endif // !_WIN32
