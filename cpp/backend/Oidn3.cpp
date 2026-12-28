// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// ============================================================================
// Orion backend — Intel OIDN v3 (vk_oidn v0.3.1 Filter::eViewportTemporal)
//
// 2026-12-28：通过 NVIDIA nvpro-samples/vk_oidn (Apache 2.0) 接入 Intel OIDN 3.0
// 实时光追时域降噪 + 1x~3x 超分器（KPNN 核预测网络，全卡通用 Vulkan Compute，
// 支持 VK_KHR_cooperative_matrix Tensor Core 加速）。
//
// 设计原则：
//   · 惰性初始化：仅当玩家切到 DENOISER_MODE_OIDN3 时才建 Context / Denoiser /
//     2.5D MV 适配资源；关闭或切回 DLSS-RR 时主动释放 Denoiser 与适配图像，零常驻显存。
//   · 零冷编：完全不碰 .rgen/.rchit，复用现有 DLSS-RR G-buffer，仅跑一层极轻的
//     oidn_motion_25d.comp 补出线性深度与 2.5D 运动矢量 dz，输出直写 g_dlssOutputImage。
//   · 失败兜底：设备不支持或 OOM 时记录 [OIDN3] 日志并返回 false，Frame.cpp 自动回退
//     未降噪 blit，绝不黑屏或退回原版光栅化。
// ============================================================================

#include "OrionInternal.h"
#include <vk_oidn/vk_oidn.h>
#include "TrackingHooks.h"

namespace {

struct OidnMotionPushConstants {
  float prevViewMatrix[16];
  float frameJitter[2];
  uint32_t hasPrevCamera;
  uint32_t mvEnabled;
};
static_assert(sizeof(OidnMotionPushConstants) == 80,
              "OidnMotionPushConstants size mismatch");

std::unique_ptr<vkoidn::Context> g_oidn3Context;
std::unique_ptr<vkoidn::Denoiser> g_oidn3Denoiser;
bool g_oidn3ContextFailed = false;
VkDevice g_oidn3ContextDevice = VK_NULL_HANDLE;
bool g_oidn3HasU8S8CoopMat = false;
bool g_oidn3UsingTemporal = false;

uint32_t g_oidn3DenoiserInW = 0u;
uint32_t g_oidn3DenoiserInH = 0u;
uint32_t g_oidn3DenoiserOutW = 0u;
uint32_t g_oidn3DenoiserOutH = 0u;

// 2.5D 运动矢量 + 线性深度适配管线与图像（渲染分辨率）
VkDescriptorSetLayout g_oidn3PrepSetLayout = VK_NULL_HANDLE;
VkPipelineLayout g_oidn3PrepPipelineLayout = VK_NULL_HANDLE;
VkPipeline g_oidn3PrepPipeline = VK_NULL_HANDLE;
VkDescriptorPool g_oidn3PrepDescPool = VK_NULL_HANDLE;
VkDescriptorSet g_oidn3PrepDescSet = VK_NULL_HANDLE;
bool g_oidn3PrepPipelineFailed = false;

VkImage g_oidn3LinearDepthImage = VK_NULL_HANDLE;
VkDeviceMemory g_oidn3LinearDepthMemory = VK_NULL_HANDLE;
VkImageView g_oidn3LinearDepthView = VK_NULL_HANDLE;
VkImageLayout g_oidn3LinearDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;

VkImage g_oidn3Motion3dImage = VK_NULL_HANDLE;
VkDeviceMemory g_oidn3Motion3dMemory = VK_NULL_HANDLE;
VkImageView g_oidn3Motion3dView = VK_NULL_HANDLE;
VkImageLayout g_oidn3Motion3dLayout = VK_IMAGE_LAYOUT_UNDEFINED;

// 当驱动未暴露 16x16x32 U8xS8->S32 coopMat（如 Ada 617.42）时，
// Filter::eRT (F16xF16 Tensor Core) 在渲染分辨率降噪到此中间图再线性放大至输出。
VkImage g_oidn3RtOutImage = VK_NULL_HANDLE;
VkDeviceMemory g_oidn3RtOutMemory = VK_NULL_HANDLE;
VkImageView g_oidn3RtOutView = VK_NULL_HANDLE;
VkImageLayout g_oidn3RtOutLayout = VK_IMAGE_LAYOUT_UNDEFINED;

uint32_t g_oidn3AdapterWidth = 0u;
uint32_t g_oidn3AdapterHeight = 0u;

VkImageView g_oidn3BoundDepthView = VK_NULL_HANDLE;
VkImageView g_oidn3BoundMotionView = VK_NULL_HANDLE;
VkBuffer g_oidn3BoundCameraUbo = VK_NULL_HANDLE;

bool g_oidn3HasPrevViewMatrix = false;
float g_oidn3PrevViewMatrix[16] = {
    1.f, 0.f, 0.f, 0.f,
    0.f, 1.f, 0.f, 0.f,
    0.f, 0.f, 1.f, 0.f,
    0.f, 0.f, 0.f, 1.f};

void destroyOidn3AdapterImages() {
  if (g_device == VK_NULL_HANDLE) {
    return;
  }
  if (g_oidn3LinearDepthView != VK_NULL_HANDLE) {
    vkDestroyImageView(g_device, g_oidn3LinearDepthView, nullptr);
    g_oidn3LinearDepthView = VK_NULL_HANDLE;
  }
  if (g_oidn3LinearDepthImage != VK_NULL_HANDLE) {
    vkDestroyImage(g_device, g_oidn3LinearDepthImage, nullptr);
    g_oidn3LinearDepthImage = VK_NULL_HANDLE;
  }
  if (g_oidn3LinearDepthMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_oidn3LinearDepthMemory, nullptr);
    g_oidn3LinearDepthMemory = VK_NULL_HANDLE;
  }
  g_oidn3LinearDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  if (g_oidn3Motion3dView != VK_NULL_HANDLE) {
    vkDestroyImageView(g_device, g_oidn3Motion3dView, nullptr);
    g_oidn3Motion3dView = VK_NULL_HANDLE;
  }
  if (g_oidn3Motion3dImage != VK_NULL_HANDLE) {
    vkDestroyImage(g_device, g_oidn3Motion3dImage, nullptr);
    g_oidn3Motion3dImage = VK_NULL_HANDLE;
  }
  if (g_oidn3Motion3dMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_oidn3Motion3dMemory, nullptr);
    g_oidn3Motion3dMemory = VK_NULL_HANDLE;
  }
  g_oidn3Motion3dLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  g_oidn3AdapterWidth = 0u;
  g_oidn3AdapterHeight = 0u;
  g_oidn3BoundDepthView = VK_NULL_HANDLE;
  g_oidn3BoundMotionView = VK_NULL_HANDLE;
  g_oidn3BoundCameraUbo = VK_NULL_HANDLE;
}

bool createOidn3StorageImage(uint32_t width, uint32_t height, VkFormat format,
                             VkImage &outImage, VkDeviceMemory &outMemory,
                             VkImageView &outView, const char *label) {
  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = format;
  ici.extent = {width, height, 1u};
  ici.mipLevels = 1u;
  ici.arrayLayers = 1u;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  if (vkCreateImage(g_device, &ici, nullptr, &outImage) != VK_SUCCESS) {
    RTLog(std::string("[OIDN3] vkCreateImage failed for ") + label);
    return false;
  }

  VkMemoryRequirements req{};
  vkGetImageMemoryRequirements(g_device, outImage, &req);

  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = req.size;
  mai.memoryTypeIndex = findMemoryType(g_physicalDevice, req.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

  if (vkAllocateMemory(g_device, &mai, nullptr, &outMemory) != VK_SUCCESS) {
    RTLog(std::string("[OIDN3] vkAllocateMemory failed for ") + label);
    vkDestroyImage(g_device, outImage, nullptr);
    outImage = VK_NULL_HANDLE;
    return false;
  }

  if (vkBindImageMemory(g_device, outImage, outMemory, 0) != VK_SUCCESS) {
    RTLog(std::string("[OIDN3] vkBindImageMemory failed for ") + label);
    vkFreeMemory(g_device, outMemory, nullptr);
    vkDestroyImage(g_device, outImage, nullptr);
    outMemory = VK_NULL_HANDLE;
    outImage = VK_NULL_HANDLE;
    return false;
  }

  VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  ivci.image = outImage;
  ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  ivci.format = format;
  ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};

  if (vkCreateImageView(g_device, &ivci, nullptr, &outView) != VK_SUCCESS) {
    RTLog(std::string("[OIDN3] vkCreateImageView failed for ") + label);
    vkFreeMemory(g_device, outMemory, nullptr);
    vkDestroyImage(g_device, outImage, nullptr);
    outMemory = VK_NULL_HANDLE;
    outImage = VK_NULL_HANDLE;
    return false;
  }

  return true;
}

bool ensureOidn3PrepPipeline() {
  if (g_oidn3PrepPipeline != VK_NULL_HANDLE &&
      g_oidn3PrepDescSet != VK_NULL_HANDLE) {
    return true;
  }
  if (g_oidn3PrepPipelineFailed) {
    return false;
  }
  if (g_device == VK_NULL_HANDLE) {
    return false;
  }

  try {
    std::vector<uint8_t> spv = loadSpv("shaders/oidn_motion_25d.comp.spv");
    VkShaderModule mod = createShaderModule(g_device, spv);

    VkDescriptorSetLayoutBinding bindings[5]{};
    // 0: depthImage (r32f)
    bindings[0].binding = 0u;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[0].descriptorCount = 1u;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    // 1: motionImage (rg16f)
    bindings[1].binding = 1u;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[1].descriptorCount = 1u;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    // 2: oidnLinearDepthOut (r32f)
    bindings[2].binding = 2u;
    bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[2].descriptorCount = 1u;
    bindings[2].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    // 3: oidnMotion3dOut (rgba32f)
    bindings[3].binding = 3u;
    bindings[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[3].descriptorCount = 1u;
    bindings[3].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    // 4: CameraProperties UBO
    bindings[4].binding = 4u;
    bindings[4].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    bindings[4].descriptorCount = 1u;
    bindings[4].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    VkDescriptorSetLayoutCreateInfo dslci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 5u;
    dslci.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(g_device, &dslci, nullptr,
                                    &g_oidn3PrepSetLayout) != VK_SUCCESS) {
      vkDestroyShaderModule(g_device, mod, nullptr);
      g_oidn3PrepPipelineFailed = true;
      RTLog("[OIDN3] failed to create prep descriptor set layout");
      return false;
    }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.offset = 0u;
    pcr.size = sizeof(OidnMotionPushConstants);

    VkPipelineLayoutCreateInfo plci{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1u;
    plci.pSetLayouts = &g_oidn3PrepSetLayout;
    plci.pushConstantRangeCount = 1u;
    plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(g_device, &plci, nullptr,
                               &g_oidn3PrepPipelineLayout) != VK_SUCCESS) {
      vkDestroyShaderModule(g_device, mod, nullptr);
      g_oidn3PrepPipelineFailed = true;
      RTLog("[OIDN3] failed to create prep pipeline layout");
      return false;
    }

    VkComputePipelineCreateInfo cpci{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = mod;
    cpci.stage.pName = "main";
    cpci.layout = g_oidn3PrepPipelineLayout;

    VkResult pipeRes = vkCreateComputePipelines(
        g_device, VK_NULL_HANDLE, 1u, &cpci, nullptr, &g_oidn3PrepPipeline);
    vkDestroyShaderModule(g_device, mod, nullptr);
    if (pipeRes != VK_SUCCESS) {
      g_oidn3PrepPipelineFailed = true;
      RTLog("[OIDN3] failed to create oidn_motion_25d compute pipeline");
      return false;
    }

    VkDescriptorPoolSize poolSizes[2]{};
    poolSizes[0].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    poolSizes[0].descriptorCount = 4u;
    poolSizes[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    poolSizes[1].descriptorCount = 1u;

    VkDescriptorPoolCreateInfo dpci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1u;
    dpci.poolSizeCount = 2u;
    dpci.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool(g_device, &dpci, nullptr,
                               &g_oidn3PrepDescPool) != VK_SUCCESS) {
      g_oidn3PrepPipelineFailed = true;
      RTLog("[OIDN3] failed to create prep descriptor pool");
      return false;
    }

    VkDescriptorSetAllocateInfo dsai{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = g_oidn3PrepDescPool;
    dsai.descriptorSetCount = 1u;
    dsai.pSetLayouts = &g_oidn3PrepSetLayout;
    if (vkAllocateDescriptorSets(g_device, &dsai, &g_oidn3PrepDescSet) !=
        VK_SUCCESS) {
      g_oidn3PrepPipelineFailed = true;
      RTLog("[OIDN3] failed to allocate prep descriptor set");
      return false;
    }

    return true;
  } catch (const std::exception &e) {
    g_oidn3PrepPipelineFailed = true;
    RTLog(std::string("[OIDN3] prep pipeline load error: ") + e.what());
    return false;
  }
}

bool ensureOidn3AdapterImages(uint32_t width, uint32_t height) {
  if (g_oidn3LinearDepthImage != VK_NULL_HANDLE &&
      g_oidn3Motion3dImage != VK_NULL_HANDLE && g_oidn3AdapterWidth == width &&
      g_oidn3AdapterHeight == height) {
    return true;
  }

  if (g_oidn3LinearDepthImage != VK_NULL_HANDLE ||
      g_oidn3Motion3dImage != VK_NULL_HANDLE) {
    FGDeviceWaitIdle(g_device);
    destroyOidn3AdapterImages();
  }

  if (!createOidn3StorageImage(width, height, VK_FORMAT_R32_SFLOAT,
                               g_oidn3LinearDepthImage,
                               g_oidn3LinearDepthMemory, g_oidn3LinearDepthView,
                               "oidn3LinearDepth")) {
    destroyOidn3AdapterImages();
    return false;
  }

  if (!createOidn3StorageImage(width, height, VK_FORMAT_R32G32B32A32_SFLOAT,
                               g_oidn3Motion3dImage, g_oidn3Motion3dMemory,
                               g_oidn3Motion3dView, "oidn3Motion3d")) {
    destroyOidn3AdapterImages();
    return false;
  }

  g_oidn3AdapterWidth = width;
  g_oidn3AdapterHeight = height;
  return true;
}

bool ensureOidn3Context() {
  if (g_oidn3Context && g_oidn3ContextDevice == g_device) {
    return true;
  }
  if (g_oidn3ContextFailed && g_oidn3ContextDevice == g_device) {
    return false;
  }
  if (g_instance == VK_NULL_HANDLE || g_physicalDevice == VK_NULL_HANDLE ||
      g_device == VK_NULL_HANDLE) {
    return false;
  }

  if (g_oidn3Denoiser || g_oidn3Context) {
    FGDeviceWaitIdle(g_device);
    g_oidn3Denoiser.reset();
    g_oidn3Context.reset();
  }
  g_oidn3ContextDevice = g_device;

  if (!g_oidn3CoreFeaturesOk.load(std::memory_order_relaxed)) {
    g_oidn3ContextFailed = true;
    RTLog("[OIDN3] Device lacks required Vulkan 1.2/1.3 features "
          "(shaderInt16/shaderInt8/vulkanMemoryModel/maintenance4/"
          "subgroupSizeControl/computeFullSubgroups); falling back.");
    return false;
  }

  std::vector<const char *> enabledExts;
  if (g_oidn3PushDescEnabled.load(std::memory_order_relaxed)) {
    enabledExts.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
  }
  if (g_oidn3CoopMatEnabled.load(std::memory_order_relaxed)) {
    enabledExts.push_back(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
  }

  vkoidn::ContextCreateInfo cci{};
  cci.instance = g_instance;
  cci.physicalDevice = g_physicalDevice;
  cci.device = g_device;
  cci.getInstanceProcAddr = vkGetInstanceProcAddr;
  cci.getDeviceProcAddr = vkGetDeviceProcAddr;
  cci.enabledExtensions = enabledExts.empty() ? nullptr : enabledExts.data();
  cci.enabledExtensionCount = static_cast<uint32_t>(enabledExts.size());
  cci.pipelineCache = VK_NULL_HANDLE;
  cci.allocator = nullptr;

  vkoidn::Result res = vkoidn::Context::create(cci, g_oidn3Context);
  if (res != vkoidn::Result::eSuccess || !g_oidn3Context) {
    g_oidn3ContextFailed = true;
    RTLog(std::string("[OIDN3] Context::create FAILED: ") +
          vkoidn::getResultString(res));
    return false;
  }

  if (!g_oidn3Context->areImageViewsSupported()) {
    g_oidn3ContextFailed = true;
    g_oidn3Context.reset();
    RTLog("[OIDN3] VK_KHR_push_descriptor unavailable (image views unsupported); "
          "falling back.");
    return false;
  }

  RTLog(std::string("[OIDN3] Context created: device=") +
        (g_oidn3Context->getDeviceName() ? g_oidn3Context->getDeviceName()
                                         : "unknown") +
        " coopMat=" +
        (g_oidn3Context->isCooperativeMatrixEnabled() ? "1" : "0") +
        " imageViews=1 (vk_oidn " +
        std::to_string(VK_OIDN_VERSION_MAJOR) + "." +
        std::to_string(VK_OIDN_VERSION_MINOR) + "." +
        std::to_string(VK_OIDN_VERSION_PATCH) + ")");

  if (!g_oidn3Context->isCooperativeMatrixEnabled()) {
    RTLog("[OIDN3] WARNING: VK_KHR_cooperative_matrix not active; using "
          "portable fallback kernels (slower at high resolution).");
  }
  return true;
}

bool ensureOidn3Denoiser(VkCommandBuffer cmd, uint32_t inputWidth,
                         uint32_t inputHeight, uint32_t outputWidth,
                         uint32_t outputHeight, bool &outRecreated) {
  outRecreated = false;
  if (g_oidn3Denoiser && g_oidn3DenoiserInW == inputWidth &&
      g_oidn3DenoiserInH == inputHeight && g_oidn3DenoiserOutW == outputWidth &&
      g_oidn3DenoiserOutH == outputHeight) {
    return true;
  }

  if (!ensureOidn3Context()) {
    return false;
  }

  if (g_oidn3Denoiser) {
    FGDeviceWaitIdle(g_device);
    g_oidn3Denoiser.reset();
  }

  vkoidn::DenoiserCreateInfo dci{};
  dci.filter = vkoidn::Filter::eViewportTemporal;
  dci.width = outputWidth;
  dci.height = outputHeight;
  dci.inputWidth = inputWidth;
  dci.inputHeight = inputHeight;
  dci.hdr = true;
  dci.srgb = false;
  dci.albedo = true;
  dci.normal = true;
  dci.cleanAux = false;
  dci.alpha = false;

  vkoidn::Result res =
      vkoidn::Denoiser::create(*g_oidn3Context, cmd, dci, g_oidn3Denoiser);
  if (res != vkoidn::Result::eSuccess || !g_oidn3Denoiser) {
    RTLog(std::string("[OIDN3] Denoiser::create FAILED: ") +
          vkoidn::getResultString(res) +
          " in=" + std::to_string(inputWidth) + "x" +
          std::to_string(inputHeight) + " out=" + std::to_string(outputWidth) +
          "x" + std::to_string(outputHeight));
    return false;
  }

  g_oidn3DenoiserInW = inputWidth;
  g_oidn3DenoiserInH = inputHeight;
  g_oidn3DenoiserOutW = outputWidth;
  g_oidn3DenoiserOutH = outputHeight;
  outRecreated = true;

  const double memMb =
      static_cast<double>(g_oidn3Denoiser->getMemoryUsage()) / 1048576.0;
  char logBuf[256] = {};
  std::snprintf(
      logBuf, sizeof(logBuf),
      "[OIDN3] Denoiser created (eViewportTemporal): weights=%s in=%ux%u "
      "out=%ux%u mem=%.1fMB coopMat=%d",
      g_oidn3Denoiser->getWeightsName() ? g_oidn3Denoiser->getWeightsName()
                                        : "unknown",
      inputWidth, inputHeight, outputWidth, outputHeight, memMb,
      g_oidn3Context->isCooperativeMatrixEnabled() ? 1 : 0);
  RTLog(logBuf);
  return true;
}

}  // namespace

void computeOidn3RenderSize(uint32_t outputWidth, uint32_t outputHeight,
                            int rrMode, int customUpscalePct,
                            uint32_t &outRenderW, uint32_t &outRenderH) {
  // OIDN v3 eViewportTemporal 支持每轴 1x~3x 超分（input >= ceil(output/3)）。
  // 默认跟随光线重构档位 / 自定义超分滑条。
  double pct = 66.7;
  if (customUpscalePct >= 33 && customUpscalePct <= 100) {
    pct = static_cast<double>(customUpscalePct);
  } else {
    switch (rrMode) {
      case 0:  // Performance (2.0x)
        pct = 50.0;
        break;
      case 1:  // Balanced (1.72x)
        pct = 58.0;
        break;
      case 2:  // Quality (1.5x)
        pct = 66.7;
        break;
      case 3:  // DLAA / Native (1.0x)
        pct = 100.0;
        break;
      case 4:  // Ultra Performance (~2.95x, 安全落在 3x 内)
        pct = 34.0;
        break;
      default:
        pct = 66.7;
        break;
    }
  }

  const uint32_t minW = std::min(outputWidth, std::max(64u, (outputWidth + 2u) / 3u));
  const uint32_t minH = std::min(outputHeight, std::max(64u, (outputHeight + 2u) / 3u));

  uint32_t rw = static_cast<uint32_t>(
      std::max<long>(1L, std::lround(static_cast<double>(outputWidth) * (pct / 100.0))));
  uint32_t rh = static_cast<uint32_t>(
      std::max<long>(1L, std::lround(static_cast<double>(outputHeight) * (pct / 100.0))));

  if (rw < outputWidth && rw > 2u) {
    rw &= ~1u;
  }
  if (rh < outputHeight && rh > 2u) {
    rh &= ~1u;
  }

  outRenderW = std::clamp(rw, minW, outputWidth);
  outRenderH = std::clamp(rh, minH, outputHeight);
}

void releaseOidn3RuntimeResources() {
  if (g_device == VK_NULL_HANDLE) {
    return;
  }
  const bool hadRuntime = (g_oidn3Denoiser != nullptr) ||
                          (g_oidn3LinearDepthImage != VK_NULL_HANDLE) ||
                          (g_oidn3Motion3dImage != VK_NULL_HANDLE);
  if (!hadRuntime) {
    return;
  }
  FGDeviceWaitIdle(g_device);
  g_oidn3Denoiser.reset();
  g_oidn3DenoiserInW = 0u;
  g_oidn3DenoiserInH = 0u;
  g_oidn3DenoiserOutW = 0u;
  g_oidn3DenoiserOutH = 0u;
  destroyOidn3AdapterImages();
  g_oidn3HasPrevViewMatrix = false;
  RTLog("[OIDN3] Released denoiser & adapter runtime resources (mode switched away)");
}

void destroyOidn3Resources() {
  if (g_device != VK_NULL_HANDLE) {
    g_oidn3Denoiser.reset();
    g_oidn3Context.reset();
    destroyOidn3AdapterImages();

    if (g_oidn3PrepDescPool != VK_NULL_HANDLE) {
      vkDestroyDescriptorPool(g_device, g_oidn3PrepDescPool, nullptr);
      g_oidn3PrepDescPool = VK_NULL_HANDLE;
      g_oidn3PrepDescSet = VK_NULL_HANDLE;
    }
    if (g_oidn3PrepPipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(g_device, g_oidn3PrepPipeline, nullptr);
      g_oidn3PrepPipeline = VK_NULL_HANDLE;
    }
    if (g_oidn3PrepPipelineLayout != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(g_device, g_oidn3PrepPipelineLayout, nullptr);
      g_oidn3PrepPipelineLayout = VK_NULL_HANDLE;
    }
    if (g_oidn3PrepSetLayout != VK_NULL_HANDLE) {
      vkDestroyDescriptorSetLayout(g_device, g_oidn3PrepSetLayout, nullptr);
      g_oidn3PrepSetLayout = VK_NULL_HANDLE;
    }
  } else {
    g_oidn3Denoiser.reset();
    g_oidn3Context.reset();
  }

  g_oidn3ContextFailed = false;
  g_oidn3ContextDevice = VK_NULL_HANDLE;
  g_oidn3PrepPipelineFailed = false;
  g_oidn3DenoiserInW = 0u;
  g_oidn3DenoiserInH = 0u;
  g_oidn3DenoiserOutW = 0u;
  g_oidn3DenoiserOutH = 0u;
  g_oidn3HasPrevViewMatrix = false;
}

bool recordOidn3Denoiser(VkCommandBuffer cmd, uint32_t renderWidth,
                         uint32_t renderHeight, uint32_t outputWidth,
                         uint32_t outputHeight, float dlssJitterX,
                         float dlssJitterY, bool resetHistory) {
  if (cmd == VK_NULL_HANDLE || g_device == VK_NULL_HANDLE) {
    return false;
  }
  if (g_rtOutputView == VK_NULL_HANDLE || g_dlssOutputView == VK_NULL_HANDLE ||
      g_rrDiffuseAlbedoView == VK_NULL_HANDLE ||
      g_rrSpecularAlbedoView == VK_NULL_HANDLE ||
      g_rrNormalRoughnessView == VK_NULL_HANDLE ||
      g_dlssDepthView == VK_NULL_HANDLE || g_motionView == VK_NULL_HANDLE ||
      g_cameraUboBuffer == VK_NULL_HANDLE || g_cameraUboMapped == nullptr) {
    return false;
  }

  if (!ensureOidn3PrepPipeline()) {
    return false;
  }
  if (!ensureOidn3AdapterImages(renderWidth, renderHeight)) {
    return false;
  }

  bool recreated = false;
  if (!ensureOidn3Denoiser(cmd, renderWidth, renderHeight, outputWidth,
                           outputHeight, recreated)) {
    return false;
  }

  const bool usePsrGuides = recordRRGuideRelax(cmd);
  const VkImage depthImg = usePsrGuides ? g_rrPsrDepthImage : g_dlssDepthImage;
  const VkImageView depthView =
      usePsrGuides ? g_rrPsrDepthView : g_dlssDepthView;
  const VkImage motionImg = usePsrGuides ? g_rrPsrMotionImage : g_motionImage;
  const VkImageView motionView =
      usePsrGuides ? g_rrPsrMotionView : g_motionView;

  // 仅当绑定的 View / UBO 变更时刷新描述符集。
  if (g_oidn3BoundDepthView != depthView ||
      g_oidn3BoundMotionView != motionView ||
      g_oidn3BoundCameraUbo != g_cameraUboBuffer) {
    VkDescriptorImageInfo imgInfos[4]{};
    imgInfos[0] = {VK_NULL_HANDLE, depthView, VK_IMAGE_LAYOUT_GENERAL};
    imgInfos[1] = {VK_NULL_HANDLE, motionView, VK_IMAGE_LAYOUT_GENERAL};
    imgInfos[2] = {VK_NULL_HANDLE, g_oidn3LinearDepthView,
                   VK_IMAGE_LAYOUT_GENERAL};
    imgInfos[3] = {VK_NULL_HANDLE, g_oidn3Motion3dView,
                   VK_IMAGE_LAYOUT_GENERAL};

    VkDescriptorBufferInfo uboInfo{};
    uboInfo.buffer = g_cameraUboBuffer;
    uboInfo.offset = 0u;
    uboInfo.range = sizeof(CameraUBO);

    VkWriteDescriptorSet writes[5]{};
    for (uint32_t i = 0u; i < 4u; ++i) {
      writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[i].dstSet = g_oidn3PrepDescSet;
      writes[i].dstBinding = i;
      writes[i].descriptorCount = 1u;
      writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      writes[i].pImageInfo = &imgInfos[i];
    }
    writes[4].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[4].dstSet = g_oidn3PrepDescSet;
    writes[4].dstBinding = 4u;
    writes[4].descriptorCount = 1u;
    writes[4].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[4].pBufferInfo = &uboInfo;

    vkUpdateDescriptorSets(g_device, 5u, writes, 0u, nullptr);
    g_oidn3BoundDepthView = depthView;
    g_oidn3BoundMotionView = motionView;
    g_oidn3BoundCameraUbo = g_cameraUboBuffer;
  }

  ScopedVkDebugLabel oidnLabel(cmd, "OIDN3-Temporal");

  // 1) 同步全部 G-buffer 与目标输出图像到 COMPUTE 可见，并转换适配图像布局。
  VkImageMemoryBarrier preBarriers[9]{};
  uint32_t preCount = 0u;
  auto pushImgBarrier = [&](VkImage img, VkImageLayout oldLayout,
                            VkImageLayout newLayout, VkAccessFlags srcAccess,
                            VkAccessFlags dstAccess) {
    VkImageMemoryBarrier &b = preBarriers[preCount++];
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = oldLayout;
    b.newLayout = newLayout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
  };

  pushImgBarrier(g_rtOutputImage, VK_IMAGE_LAYOUT_GENERAL,
                 VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT,
                 VK_ACCESS_SHADER_READ_BIT);
  pushImgBarrier(g_rrDiffuseAlbedoImage, VK_IMAGE_LAYOUT_GENERAL,
                 VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT,
                 VK_ACCESS_SHADER_READ_BIT);
  pushImgBarrier(g_rrSpecularAlbedoImage, VK_IMAGE_LAYOUT_GENERAL,
                 VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT,
                 VK_ACCESS_SHADER_READ_BIT);
  pushImgBarrier(g_rrNormalRoughnessImage, VK_IMAGE_LAYOUT_GENERAL,
                 VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT,
                 VK_ACCESS_SHADER_READ_BIT);
  pushImgBarrier(depthImg, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
  pushImgBarrier(motionImg, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
  // vk_oidn 在 alpha=false 时会读输出图像以保留 alpha，必须保证前序读写都可见。
  pushImgBarrier(g_dlssOutputImage, VK_IMAGE_LAYOUT_GENERAL,
                 VK_IMAGE_LAYOUT_GENERAL,
                 VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                     VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  pushImgBarrier(g_oidn3LinearDepthImage, g_oidn3LinearDepthLayout,
                 VK_IMAGE_LAYOUT_GENERAL,
                 (g_oidn3LinearDepthLayout == VK_IMAGE_LAYOUT_GENERAL)
                     ? VK_ACCESS_SHADER_READ_BIT
                     : 0u,
                 VK_ACCESS_SHADER_WRITE_BIT);
  pushImgBarrier(g_oidn3Motion3dImage, g_oidn3Motion3dLayout,
                 VK_IMAGE_LAYOUT_GENERAL,
                 (g_oidn3Motion3dLayout == VK_IMAGE_LAYOUT_GENERAL)
                     ? VK_ACCESS_SHADER_READ_BIT
                     : 0u,
                 VK_ACCESS_SHADER_WRITE_BIT);

  vkCmdPipelineBarrier(
      cmd,
      VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr, 0u, nullptr,
      preCount, preBarriers);
  g_oidn3LinearDepthLayout = VK_IMAGE_LAYOUT_GENERAL;
  g_oidn3Motion3dLayout = VK_IMAGE_LAYOUT_GENERAL;

  // 2) Dispatch oidn_motion_25d.comp：生成线性深度 + 2.5D 运动矢量（像素单位 + dz）。
  const bool effectiveReset = resetHistory || recreated || !g_oidn3HasPrevViewMatrix;
  OidnMotionPushConstants push{};
  std::memcpy(push.prevViewMatrix, g_oidn3PrevViewMatrix, sizeof(push.prevViewMatrix));
  push.frameJitter[0] = dlssJitterX;
  push.frameJitter[1] = dlssJitterY;
  push.hasPrevCamera = effectiveReset ? 0u : 1u;
  push.mvEnabled = (g_motionVectorsEnabled.load() != 0u) ? 1u : 0u;

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_oidn3PrepPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_oidn3PrepPipelineLayout, 0u, 1u,
                          &g_oidn3PrepDescSet, 0u, nullptr);
  vkCmdPushConstants(cmd, g_oidn3PrepPipelineLayout,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(push), &push);
  vkCmdDispatch(cmd, (renderWidth + 15u) / 16u, (renderHeight + 15u) / 16u, 1u);

  VkImageMemoryBarrier prepToOidn[2]{};
  for (uint32_t i = 0u; i < 2u; ++i) {
    prepToOidn[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    prepToOidn[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    prepToOidn[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    prepToOidn[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    prepToOidn[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    prepToOidn[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    prepToOidn[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    prepToOidn[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                      1u};
  }
  prepToOidn[0].image = g_oidn3LinearDepthImage;
  prepToOidn[1].image = g_oidn3Motion3dImage;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 2u, prepToOidn);

  // 3) 录入 vk_oidn OIDN 3.0 时域降噪 + 超分。
  vkoidn::DenoiseInputs inputs{};
  inputs.colorView = {g_rtOutputView, VK_FORMAT_R16G16B16A16_SFLOAT};
  inputs.albedoView = {g_rrDiffuseAlbedoView, VK_FORMAT_R16G16B16A16_SFLOAT};
  inputs.specularAlbedoView = {g_rrSpecularAlbedoView,
                               VK_FORMAT_R16G16B16A16_SFLOAT};
  // roughnessView 置空：vk_oidn 自动从 normalView.a 读取粗糙度（与 RR packed 口径一致）。
  inputs.normalView = {g_rrNormalRoughnessView, VK_FORMAT_R16G16B16A16_SFLOAT};
  inputs.depthView = {g_oidn3LinearDepthView, VK_FORMAT_R32_SFLOAT};
  inputs.motionView = {g_oidn3Motion3dView, VK_FORMAT_R32G32B32A32_SFLOAT};
  inputs.outputView = {g_dlssOutputView, VK_FORMAT_R16G16B16A16_SFLOAT};

  inputs.inputScale = std::numeric_limits<float>::quiet_NaN();
  inputs.jitterOffset[0] = -dlssJitterX;
  inputs.jitterOffset[1] = -dlssJitterY;
  inputs.motionScale[0] = 1.0f;
  inputs.motionScale[1] = 1.0f;
  inputs.hardwareDepth = false;
  inputs.invertedDepth = false;
  inputs.resetHistory = effectiveReset;

  vkoidn::Result denoiseRes = g_oidn3Denoiser->cmdDenoise(cmd, inputs);
  if (denoiseRes != vkoidn::Result::eSuccess) {
    RTLog(std::string("[OIDN3] cmdDenoise FAILED: ") +
          vkoidn::getResultString(denoiseRes));
    return false;
  }

  // 4) 输出可见性屏障：供后续远带云合成 / 自动曝光 / Bloom / rr_display_post 读取。
  VkImageMemoryBarrier postBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  postBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  postBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  postBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  postBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  postBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  postBarrier.dstAccessMask =
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
      VK_ACCESS_TRANSFER_READ_BIT;
  postBarrier.image = g_dlssOutputImage;
  postBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
  vkCmdPipelineBarrier(
      cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0u,
      0u, nullptr, 0u, nullptr, 1u, &postBarrier);

  g_dlssOutputLayout = VK_IMAGE_LAYOUT_GENERAL;

  // 保存本帧 viewMatrix 供下一帧解析计算 dz。
  const CameraUBO *cameraUbo = static_cast<const CameraUBO *>(g_cameraUboMapped);
  std::memcpy(g_oidn3PrevViewMatrix, cameraUbo->viewMatrix,
              sizeof(g_oidn3PrevViewMatrix));
  g_oidn3HasPrevViewMatrix = true;

  return true;
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_setOidnDeviceCapabilities(
    JNIEnv *, jclass, jboolean coopMat, jboolean pushDesc,
    jboolean coreFeatures) {
  g_oidn3CoopMatEnabled.store(coopMat == JNI_TRUE, std::memory_order_relaxed);
  g_oidn3PushDescEnabled.store(pushDesc == JNI_TRUE, std::memory_order_relaxed);
  g_oidn3CoreFeaturesOk.store(coreFeatures == JNI_TRUE,
                              std::memory_order_relaxed);
  RTLog(std::string("[OIDN3] Device capabilities synced: coopMat=") +
        (coopMat == JNI_TRUE ? "1" : "0") +
        " pushDesc=" + (pushDesc == JNI_TRUE ? "1" : "0") +
        " coreFeatures=" + (coreFeatures == JNI_TRUE ? "1" : "0"));
}
