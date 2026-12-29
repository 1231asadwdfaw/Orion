// SPDX-License-Identifier: Apache-2.0
#include "OrionInternal.h"
#include <dlfcn.h>

std::string GetRTXBackendDirectory() {
    static const auto directory = [] {
        Dl_info info{};
        if (!dladdr(reinterpret_cast<void*>(&GetRTXBackendDirectory), &info))
            throw std::runtime_error("Cannot locate Orion library");
        return std::filesystem::absolute(info.dli_fname).parent_path().string();
    }();
    return directory;
}
std::string ResolveRTXRuntimePath(const char* path) {
    if (!path || !*path) return {};
    std::string normalized(path);
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    return (std::filesystem::path(GetRTXBackendDirectory()) / normalized).string();
}
void RTLog(const std::string& msg) { std::fprintf(stderr, "[Orion] %s\n", msg.c_str()); }
void RTLogFlushed(const std::string& msg) { RTLog(msg); std::fflush(stderr); }
void RTXMarkPhase(const char* name) { g_rtxPhaseCurrent.store(name); }
void RTXTerminateHandler() {
    std::fprintf(stderr, "[Orion] terminate in %s\n", g_rtxPhaseCurrent.load());
    if (auto ex = std::current_exception()) {
        try { std::rethrow_exception(ex); }
        catch (const std::exception& e) { std::fprintf(stderr, "%s\n", e.what()); }
        catch (...) {}
    }
    std::abort();
}
void logDeviceFaultDiagnostics(const char* where) {
    std::fprintf(stderr, "[Orion] GPU fault at %s in %s\n", where, g_rtxPhaseCurrent.load());
}
void rtCheckpoint(VkCommandBuffer, const char* tag) { RTXMarkPhase(tag); }
void vkDebugLabelBegin(VkCommandBuffer cmd, const char* name, float r, float g, float b) {
    if (!g_device || !cmd) return;
    auto fn = reinterpret_cast<PFN_vkCmdBeginDebugUtilsLabelEXT>(vkGetDeviceProcAddr(g_device, "vkCmdBeginDebugUtilsLabelEXT"));
    if (fn) {
        VkDebugUtilsLabelEXT label{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT, nullptr, name, {r,g,b,1.f}};
        fn(cmd, &label);
    }
}
void vkDebugLabelEnd(VkCommandBuffer cmd) {
    if (!g_device || !cmd) return;
    auto fn = reinterpret_cast<PFN_vkCmdEndDebugUtilsLabelEXT>(vkGetDeviceProcAddr(g_device,"vkCmdEndDebugUtilsLabelEXT"));
    if (fn) fn(cmd);
}
// Win32 diagnostics and priority hooks are intentionally inactive on Linux.
void rtHangHeartbeatTick() {}
void rtReleaseHangMarkers() {}
void rtStopHangWatchdog() {}
// Keep the release timeline in the same stream as RADV diagnostics so it
// survives VK_ERROR_DEVICE_LOST. An address may later be reused by the driver.
void rtGpuFreedRangeNote(uint64_t address, uint64_t size, const char* tag) {
    static const bool enabled = [] {
        const char* value = std::getenv("ORION_LOG_FREES");
        return value && std::strcmp(value, "1") == 0;
    }();
    if (!enabled || !address || !size) return;
    std::fprintf(stderr, "[ORION-FREE] frame=%llu address=0x%llx bytes=%llu tag=%s\n",
        static_cast<unsigned long long>(g_rtxLastFrameSerial.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(address), static_cast<unsigned long long>(size),
        tag ? tag : "unknown");
}
void leakProbeFrameBegin() {}
void leakProbeFrameEnd() {}
void logNativeMemoryReport() {}
void applyRenderThreadPriorityOnce() {}
uint32_t deviceInitStopStep() { return 0; }
std::atomic<bool> g_winHdrQueryValid{false}, g_winHdrSupported{false}, g_winHdrEnabled{false};
VkResult FGDeviceWaitIdle(VkDevice device) { return vkDeviceWaitIdle(device); }
void initStreamlineInternal() {
    g_fgSnapshotsReleased = true;
    g_denoiserMode.store(DENOISER_MODE_OFF);
    RTLog("Linux Vulkan backend, negotiated SDR/HDR10, Streamline disabled");
}
void createRRGuideRelaxResources() {}
void destroyRRGuideRelaxResources() {}


// Unsupported NVIDIA features report unavailable. Surface operations stay in LWJGL.
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_probeHDRSurface(JNIEnv*, jclass, jlong surfaceHandle) { return JNI_FALSE; }
extern "C" JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_setStreamlineQueuePlan(JNIEnv*, jclass, jint graphicsFamily, jint graphicsStartIndex, jint computeFamily, jint computeStartIndex, jint opticalFlowFamily, jint opticalFlowStartIndex, jboolean useNativeOpticalFlow) {  }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_prepareStreamlineVulkan(JNIEnv*, jclass, jlong instanceHandle, jlong physicalDeviceHandle, jlong deviceHandle) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_setReflexMode(JNIEnv*, jclass, jint mode) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_isReflexAvailable(JNIEnv*, jclass) { return JNI_FALSE; }
extern "C" JNIEXPORT jint JNICALL Java_com_example_vulkan_NativeVulkan_getReflexMode(JNIEnv*, jclass) { return 0; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_setFGFrameSync(JNIEnv*, jclass, jboolean enabled) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_setFGRefreshCapEnabled(JNIEnv*, jclass, jboolean enabled) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_getFGRefreshCapEnabled(JNIEnv*, jclass) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_setStreamlineDevPluginsEnabled(JNIEnv*, jclass, jboolean enabled) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_pclTriggerFlash(JNIEnv*, jclass) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_pclLatencyPing(JNIEnv*, jclass) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_setFGMultiplier(JNIEnv*, jclass, jint multiplier) { return JNI_FALSE; }
extern "C" JNIEXPORT jint JNICALL Java_com_example_vulkan_NativeVulkan_getFGMultiplierMax(JNIEnv*, jclass) { return 1; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_setFGBaseFrameLimit(JNIEnv*, jclass, jint hz) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_setFullscreenMenuOpen(JNIEnv*, jclass, jboolean open) { return JNI_FALSE; }
extern "C" JNIEXPORT jint JNICALL Java_com_example_vulkan_NativeVulkan_getFGBaseFrameLimit(JNIEnv*, jclass) { return 0; }
extern "C" JNIEXPORT jint JNICALL Java_com_example_vulkan_NativeVulkan_getDisplayRefreshRateHz(JNIEnv*, jclass) { return 0; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_beginStreamlineFrame(JNIEnv*, jclass) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_markSimulationStart(JNIEnv*, jclass) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_markSimulationEnd(JNIEnv*, jclass) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_markRenderSubmitStart(JNIEnv*, jclass) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_markRenderSubmitEnd(JNIEnv*, jclass) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_markPresentStart(JNIEnv*, jclass) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_markPresentEnd(JNIEnv*, jclass) { return JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_isFGRequirementsReady(JNIEnv*, jclass) { return JNI_FALSE; }
extern "C" JNIEXPORT jobjectArray JNICALL Java_com_example_vulkan_NativeVulkan_getFGInstanceExtensions(JNIEnv* env, jclass) { return env->NewObjectArray(0, env->FindClass("java/lang/String"), nullptr); }
extern "C" JNIEXPORT jobjectArray JNICALL Java_com_example_vulkan_NativeVulkan_getFGDeviceExtensions(JNIEnv* env, jclass) { return env->NewObjectArray(0, env->FindClass("java/lang/String"), nullptr); }
extern "C" JNIEXPORT jobjectArray JNICALL Java_com_example_vulkan_NativeVulkan_getFGVulkan12Features(JNIEnv* env, jclass) { return env->NewObjectArray(0, env->FindClass("java/lang/String"), nullptr); }
extern "C" JNIEXPORT jobjectArray JNICALL Java_com_example_vulkan_NativeVulkan_getFGVulkan13Features(JNIEnv* env, jclass) { return env->NewObjectArray(0, env->FindClass("java/lang/String"), nullptr); }
extern "C" JNIEXPORT jint JNICALL Java_com_example_vulkan_NativeVulkan_getFGGraphicsQueuesRequired(JNIEnv*, jclass) { return 0; }
extern "C" JNIEXPORT jint JNICALL Java_com_example_vulkan_NativeVulkan_getFGComputeQueuesRequired(JNIEnv*, jclass) { return 0; }
extern "C" JNIEXPORT jint JNICALL Java_com_example_vulkan_NativeVulkan_getFGOpticalFlowQueuesRequired(JNIEnv*, jclass) { return 0; }
extern "C" JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_initStreamlineEarly(JNIEnv*, jclass) {  }
extern "C" JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_setFGBackbufferFormat(JNIEnv*, jclass, jint vkFormat) {  }
extern "C" JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_captureFGFinalAndBuildUIAlpha(JNIEnv*, jclass, jlong commandBufferHandle, jlong finalColorImageHandle, jint width, jint height) {  }
