// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Orion backend — Sharc 模块。
// 2026-11-01 规范化拆分：本文件由单文件 VulkanCore.cpp 机械拆出，
// 函数体保持逐字不变；共享声明见 OrionInternal.h。

#include "OrionInternal.h"
#include "TrackingHooks.h"

// =====================================================
// 2026-10-11 SHaRC（Spatially Hashed Radiance Cache，NVIDIA RTX SDK SHARC
// v1.8.3）
//
// 接的是 bindings 65..68（见 createRTDescriptorSetLayout
// 里的说明）。四块缓冲都是 device-local，按 v1.8.3 默认布局 40B/元素 + lock
// 4B/元素：
//   hashEntries 8B | accumulation 16B | resolved 16B | lock 4B  ⇒ 44B/元素
// 元素数默认 2^22 = 4M ⇒ 176MB，**一次性给足、之后不再改变**（元素数是哈希网格
// 分辨率的一部分，扩容等于丢掉整个缓存，没有收益）。
//
// ⚠ 初始清零**不在这里做**：世界初始化路径里插一次性 submit + vkQueueWaitIdle
// 会 阻塞渲染线程（历史上那次 53.3ms 的停顿就是这么来的）。改为在**第一个启用
// SHaRC 的帧**把 vkCmdFillBuffer 录进本帧 cmd；在那之前 g_sharcZeroed=false，
// 着色器模式被强制为 0（完全不碰缓存）。
//
// 运行时开关照 perfTimestampsEnabled 的写法：缓存 getenv，只读一次。
//   ORION_SHARC=1            启用 SHaRC（默认关；关时连那 176MB 都不分配）
//   ORION_SHARC_SCALE=12     体素尺度（HashGridParameters::sceneScale，默认
//   12） ORION_SHARC_ENTRIES=21   元素数的 2 的幂指数（默认 22 = 4M；21 =
//   2M/88MB）
// 这些开关后续会镜像到设置界面（RTXSettingsConfig → NativeVulkan → UBO）。
// 2026-10-28：从"只读一次的 getenv 缓存"改成三级解析，与 directLightMode 同构：
//   ORION_SHARC 显式 1 → 强制开；显式 0 → 强制关（保留实验/回退入口）；
//   未设 → 跟设置页的「间接光模式」（g_indirectModeOverride == 1）。
// 之所以必须能读到设置项：SHaRC 模式下要 update + query + 缓冲一起开。
// ⚠ 仍**不是热切换**：四块缓冲（176MB）与第二条 RT 管线在 native init 时创建。
//   运行时切到 1 只会让 shader 拿到 sharcMode()==0，查询不生效；不会崩，
//   因为所有缓存访问都与 sharcMode() 同源门控（见 rgen:25484 的教训）。
int sharcEnvState() {
  static const int cached = []() -> int {
    const char *raw = std::getenv("ORION_SHARC");

    if (raw == nullptr || raw[0] == '\0') {
      return 0;
    }
    return raw[0] != '0' ? 1 : 2;
  }();
  return cached;
}
bool sharcEnabled() {
  const int env = sharcEnvState();

  if (env == 1) {
    return true;
  }

  if (env == 2) {
    return false;
  }

  const int mode = g_indirectModeOverride.load(std::memory_order_relaxed);
  return mode != 0;
}
float sharcSceneScale() {
  static const float cached = []() {
    const char *raw = std::getenv("ORION_SHARC_SCALE");
    if (raw == nullptr || raw[0] == '\0') {
      return 24.0f;
    }

    const float parsed = static_cast<float>(std::atof(raw));
    return parsed > 0.0f ? parsed : 24.0f;
  }();

  return cached;
}
uint32_t sharcEntryCount() {
  static const uint32_t cached = []() {
    const char *raw = std::getenv("ORION_SHARC_ENTRIES");
    if (raw == nullptr || raw[0] == '\0') {
      return 20u;
    }
    const int parsed = std::atoi(raw);
    if (parsed < 18) {
      return 18u;
    }
    if (parsed > 24) {
      return 24u;
    }

    return static_cast<uint32_t>(parsed);
  }();

  return cached;
}
uint32_t sharcUpdateBlockForResolution(uint32_t width, uint32_t height) {
  // 2026-12-13 R11-3a: 将 SHaRC 更新目标像素数由 14000 收紧至 7500（707x400 下
  // block 由 4->6， 减少 55% SHaRC update 多跳 RT 光线，动态通过 UBO
  // 同步至所有着色器、零 RT 冷编）。回退：置 false。
  constexpr bool kSharcUpdateStrideR11Opt = true;
  constexpr double kSharcTargetSamples =
      kSharcUpdateStrideR11Opt ? 7500.0 : 14000.0;
  const double pixels = static_cast<double>(std::max(1u, width)) *
                        static_cast<double>(std::max(1u, height));
  const uint32_t block = static_cast<uint32_t>(
      std::lround(std::sqrt(pixels / kSharcTargetSamples)));
  return std::clamp(block, 2u, 8u);
}
// ---------------------------------------------------------------------------
// 2026-10-11 5b-1：Resolve pass 与 update 开关
//
// ORION_SHARC_UPDATE=0 可以单独关掉 update（保留 Resolve pass 与清零）—— 用来把
// "update 的成本"与"Resolve 的成本"分开量。默认跟随 ORION_SHARC。
// ---------------------------------------------------------------------------
bool sharcUpdateEnabled() {
  static const bool cached = []() {
    const char *raw = std::getenv("ORION_SHARC_UPDATE");

    if (raw == nullptr || raw[0] == '\0') {
      return sharcEnabled();
    }

    return raw[0] != '0';
  }();

  return cached;
}

// ORION_SHARC_QUERY=0 单独关掉 query（保留 update 与 Resolve）—— 用来把"query
// 本身带来的变化"与"缓存被写入"分开：3（全开）→ 4（只 update）的差就是 query
// 的贡献。
bool sharcQueryEnabled() {
  static const bool cached = []() {
    const char *raw = std::getenv("ORION_SHARC_QUERY");

    if (raw == nullptr || raw[0] == '\0') {
      return sharcEnabled();
    }

    return raw[0] != '0';
  }();

  return cached;
}

// ORION_SHARC_AB=1：在**同一局里交替** "query 开（模式 3）" 与 "query 关（模式
// 4）"， 每 120 帧一换，换臂时打一行 [SHARC AB] ——
// 目的是把"要跑两局才能对比"变成"跑一局 同时拿到两臂"，并且能直接与 [PERF L10
// GPU] 的窗口对上（靠日志时间戳）。 这是照本工程既有的 SER A/B（perfSerAb
// 每窗口翻转）的做法，不是新机制。
bool sharcAbEnabled() {
  static const bool cached = []() {
    const char *raw = std::getenv("ORION_SHARC_AB");
    return raw != nullptr && raw[0] != '\0' && raw[0] != '0';
  }();

  return cached;
}

// 模式 lane 的唯一生产者（CameraUBO.sharcCacheParams.w）。档位表见
// sharc_ubo.glsl：
//   0 = 一行缓存都不许碰（未启用 / 还没清零）
//   1 = 5a 寻址探针（一次性）
//   2 = 只 query
//   3 = update + query
//   4 = 只 update
// ⚠ 清零之前绝不能进 2/3/4：Resolve 会把未初始化数据当成已有样本并进 resolved。
// Both compact and direct dispatch must use the stride frozen in this frame's
// UBO.
static uint32_t sharcFrameBlock(uint32_t width, uint32_t height) {
  const uint32_t block = (g_cameraUboHost.sharcCacheParams[3] >> 8u) & 255u;
  return block >= 2u && block <= 8u
             ? block
             : sharcUpdateBlockForResolution(width, height);
}

uint32_t sharcModeLane() {
  if (g_sharcProbeStage == 1u) {
    return 1u;
  }

  if (!g_sharcZeroed || !g_sharcBuffersReady) {
    return 0u;
  }

  const bool sharcUpdate = sharcUpdateEnabled();
  const bool sharcQuery = sharcQueryEnabled();

  if (sharcAbEnabled() && sharcUpdate) {
    const uint32_t sharcArm = static_cast<uint32_t>(
        (g_perfL10FrameSerial / SHARC_AB_FRAMES_PER_ARM) % 2u);

    if (sharcArm != g_sharcAbLoggedArm) {
      g_sharcAbLoggedArm = sharcArm;

      char line[200];
      _snprintf_s(line, sizeof(line), _TRUNCATE,
                  "[SHARC AB] arm=%s mode=%u frame=%llu"
                  "（A = query 开 / B = query 关，update 两臂都在跑）",
                  sharcArm == 0u ? "A" : "B", sharcArm == 0u ? 3u : 4u,
                  static_cast<unsigned long long>(g_perfL10FrameSerial));
      RTLogFlushed(line);
    }

    return sharcArm == 0u ? 3u : 4u;
  }

  uint32_t resolvedMode = 0u;
  if (sharcUpdate && sharcQuery) {
    resolvedMode = 3u;
  } else if (sharcUpdate) {
    resolvedMode = 4u;
  } else if (sharcQuery) {
    resolvedMode = 2u;
  }

  if (resolvedMode == 0u) {
    return 0u;
  }

  const uint32_t block =
      sharcUpdateBlockForResolution(g_rtOutputWidth, g_rtOutputHeight);
  return resolvedMode | (block << 8u);
}

// =====================================================
// 2026-10-23：TransparencyHint 的描述符（binding 71）
//
// 用 handle 缓存：图在分辨率变化时销毁重建，句柄一变就重写；稳态每帧零成本。
// 放在 createRRGuideImage 之前，是因为 createRRGBufferImages 与本函数同属
// "建 RR 资源"这一层，就近更容易看出两者的生命周期是一致的。
// =====================================================
void updateRRTransparencyHintRayDescriptor() {
  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE ||
      g_rrTransparencyHintView == VK_NULL_HANDLE) {
    return;
  }

  VkDescriptorImageInfo info{};
  info.imageView = g_rrTransparencyHintView;
  info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = g_rayTracingDescriptorSet;
  write.dstBinding = 71;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  write.pImageInfo = &info;

  vkUpdateDescriptorSets(g_device, 1, &write, 0, nullptr);
}
void createRRGuideImage(uint32_t width, uint32_t height, VkFormat format,
                        VkImage &image, VkDeviceMemory &memory,
                        VkImageView &view, VkImageLayout &layout) {
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};

  ci.imageType = VK_IMAGE_TYPE_2D;

  ci.format = format;

  ci.extent = {width, height, 1};

  ci.mipLevels = 1;
  ci.arrayLayers = 1;

  ci.samples = VK_SAMPLE_COUNT_1_BIT;

  ci.tiling = VK_IMAGE_TILING_OPTIMAL;

  ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
             VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

  ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  check(vkCreateImage(g_device, &ci, nullptr, &image),
        "create RR guide image failed");

  VkMemoryRequirements mr{};

  vkGetImageMemoryRequirements(g_device, image, &mr);

  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};

  ai.allocationSize = mr.size;

  ai.memoryTypeIndex = findMemoryType(g_physicalDevice, mr.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

  check(vkAllocateMemory(g_device, &ai, nullptr, &memory),
        "allocate RR guide image memory failed");

  check(vkBindImageMemory(g_device, image, memory, 0),
        "bind RR guide image memory failed");

  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};

  vi.image = image;

  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;

  vi.format = format;

  vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

  vi.subresourceRange.baseMipLevel = 0;
  vi.subresourceRange.levelCount = 1;

  vi.subresourceRange.baseArrayLayer = 0;
  vi.subresourceRange.layerCount = 1;

  check(vkCreateImageView(g_device, &vi, nullptr, &view),
        "create RR guide image view failed");

  layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

void updateRRGBufferDescriptors() {
  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE ||

      g_rrDiffuseAlbedoView == VK_NULL_HANDLE ||

      g_rrSpecularAlbedoView == VK_NULL_HANDLE ||

      g_rrNormalRoughnessView == VK_NULL_HANDLE ||

      g_rrSpecularHitDistanceView == VK_NULL_HANDLE ||

      g_rrStableRadianceView == VK_NULL_HANDLE ||

      g_rrSpecularMotionView == VK_NULL_HANDLE) {
    return;
  }

  VkDescriptorImageInfo infos[5]{};

  infos[0].imageView = g_rrDiffuseAlbedoView;

  infos[1].imageView = g_rrSpecularAlbedoView;

  infos[2].imageView = g_rrNormalRoughnessView;

  infos[3].imageView = g_rrSpecularHitDistanceView;

  infos[4].imageView = g_rrSpecularMotionView;

  for (uint32_t i = 0; i < 5; ++i) {
    infos[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  }

  const uint32_t bindings[5] = {13, 14, 15, 16, 54};

  VkWriteDescriptorSet writes[5]{};

  for (uint32_t i = 0; i < 5; ++i) {
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;

    writes[i].dstSet = g_rayTracingDescriptorSet;

    writes[i].dstBinding = bindings[i];

    writes[i].dstArrayElement = 0;

    writes[i].descriptorCount = 1;

    writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;

    writes[i].pImageInfo = &infos[i];
  }

  vkUpdateDescriptorSets(g_device, 5, writes, 0, nullptr);

  std::cerr << "[RR GBUFFER DESCRIPTOR]"
            << " bindings=13,14,15,16,54" << std::endl;
}

// The display transform's half of the analytic-pane handshake.  Written both
// next to each set's own update and from createRRGBufferImages, because the
// sets are built before the pane image and its sampler exist.  Safe to call at
// any time: it returns without touching Vulkan until all three handles are
// live, and re-writing the same binding is idempotent.
void writeStableRadianceDisplayBinding(VkDescriptorSet set, const char *label) {
  (void)label;

  if (set == VK_NULL_HANDLE || g_rrStableRadianceView == VK_NULL_HANDLE ||
      g_rrStableRadianceSampler == VK_NULL_HANDLE) {
    return;
  }

  VkDescriptorImageInfo info{};
  info.sampler = g_rrStableRadianceSampler;
  info.imageView = g_rrStableRadianceView;
  info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};

  write.dstSet = set;
  write.dstBinding = 2;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  write.pImageInfo = &info;

  vkUpdateDescriptorSets(g_device, 1, &write, 0, nullptr);
}
void createRRGBufferImages(uint32_t width, uint32_t height) {
  const bool alreadyValid = g_rrDiffuseAlbedoImage != VK_NULL_HANDLE &&

                            g_rrSpecularAlbedoImage != VK_NULL_HANDLE &&

                            g_rrNormalRoughnessImage != VK_NULL_HANDLE &&

                            g_rrSpecularHitDistanceImage != VK_NULL_HANDLE &&

                            g_rrSpecularMotionImage != VK_NULL_HANDLE &&
                            g_rrPsrDepthImage != VK_NULL_HANDLE &&
                            g_rrPsrMotionImage != VK_NULL_HANDLE &&

                            g_rrStableRadianceImage != VK_NULL_HANDLE &&

                            g_rrTransparencyHintImage != VK_NULL_HANDLE &&

                            g_rrGBufferWidth == width &&

                            g_rrGBufferHeight == height;

  if (alreadyValid) {
    return;
  }

  const bool hasOldResources = g_rrDiffuseAlbedoImage != VK_NULL_HANDLE ||

                               g_rrSpecularAlbedoImage != VK_NULL_HANDLE ||

                               g_rrNormalRoughnessImage != VK_NULL_HANDLE ||

                               g_rrSpecularHitDistanceImage != VK_NULL_HANDLE ||

                               g_rrSpecularMotionImage != VK_NULL_HANDLE ||
                               g_rrPsrDepthImage != VK_NULL_HANDLE ||
                               g_rrPsrMotionImage != VK_NULL_HANDLE ||

                               g_rrStableRadianceImage != VK_NULL_HANDLE ||

                               g_rrTransparencyHintImage != VK_NULL_HANDLE;

  if (hasOldResources) {
    check(FGDeviceWaitIdle(g_device),
          "wait device before RR GBuffer recreate failed");
  }

  destroyHistoryImage(g_rrDiffuseAlbedoImage, g_rrDiffuseAlbedoMemory,
                      g_rrDiffuseAlbedoView, g_rrDiffuseAlbedoLayout);

  destroyHistoryImage(g_rrSpecularAlbedoImage, g_rrSpecularAlbedoMemory,
                      g_rrSpecularAlbedoView, g_rrSpecularAlbedoLayout);

  destroyHistoryImage(g_rrNormalRoughnessImage, g_rrNormalRoughnessMemory,
                      g_rrNormalRoughnessView, g_rrNormalRoughnessLayout);

  destroyHistoryImage(
      g_rrSpecularHitDistanceImage, g_rrSpecularHitDistanceMemory,
      g_rrSpecularHitDistanceView, g_rrSpecularHitDistanceLayout);

  destroyHistoryImage(g_rrSpecularMotionImage, g_rrSpecularMotionMemory,
                      g_rrSpecularMotionView, g_rrSpecularMotionLayout);
  destroyHistoryImage(g_rrPsrDepthImage, g_rrPsrDepthMemory, g_rrPsrDepthView,
                      g_rrPsrDepthLayout);
  destroyHistoryImage(g_rrPsrMotionImage, g_rrPsrMotionMemory,
                      g_rrPsrMotionView, g_rrPsrMotionLayout);

  destroyHistoryImage(g_rrStableRadianceImage, g_rrStableRadianceMemory,
                      g_rrStableRadianceView, g_rrStableRadianceLayout);

  destroyHistoryImage(g_rrTransparencyHintImage, g_rrTransparencyHintMemory,
                      g_rrTransparencyHintView, g_rrTransparencyHintLayout);

  createRRGuideImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT,
                     g_rrDiffuseAlbedoImage, g_rrDiffuseAlbedoMemory,
                     g_rrDiffuseAlbedoView, g_rrDiffuseAlbedoLayout);

  createRRGuideImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT,
                     g_rrSpecularAlbedoImage, g_rrSpecularAlbedoMemory,
                     g_rrSpecularAlbedoView, g_rrSpecularAlbedoLayout);

  createRRGuideImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT,
                     g_rrNormalRoughnessImage, g_rrNormalRoughnessMemory,
                     g_rrNormalRoughnessView, g_rrNormalRoughnessLayout);

  createRRGuideImage(width, height, VK_FORMAT_R32_SFLOAT,
                     g_rrSpecularHitDistanceImage,
                     g_rrSpecularHitDistanceMemory, g_rrSpecularHitDistanceView,
                     g_rrSpecularHitDistanceLayout);

  createRRGuideImage(width, height, VK_FORMAT_R16G16_SFLOAT,
                     g_rrSpecularMotionImage, g_rrSpecularMotionMemory,
                     g_rrSpecularMotionView, g_rrSpecularMotionLayout);
  createRRGuideImage(width, height, VK_FORMAT_R32_SFLOAT, g_rrPsrDepthImage,
                     g_rrPsrDepthMemory, g_rrPsrDepthView, g_rrPsrDepthLayout);
  createRRGuideImage(width, height, VK_FORMAT_R16G16_SFLOAT, g_rrPsrMotionImage,
                     g_rrPsrMotionMemory, g_rrPsrMotionView,
                     g_rrPsrMotionLayout);

  createRRGuideImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT,
                     g_rrStableRadianceImage, g_rrStableRadianceMemory,
                     g_rrStableRadianceView, g_rrStableRadianceLayout);

  createRRGuideImage(width, height, VK_FORMAT_R8_UNORM,
                     g_rrTransparencyHintImage, g_rrTransparencyHintMemory,
                     g_rrTransparencyHintView, g_rrTransparencyHintLayout);

  if (g_rrStableRadianceSampler != VK_NULL_HANDLE) {
    vkDestroySampler(g_device, g_rrStableRadianceSampler, nullptr);

    g_rrStableRadianceSampler = VK_NULL_HANDLE;
  }

  VkSamplerCreateInfo stableSamplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};

  stableSamplerInfo.magFilter = VK_FILTER_LINEAR;
  stableSamplerInfo.minFilter = VK_FILTER_LINEAR;
  stableSamplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  stableSamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  stableSamplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  stableSamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  stableSamplerInfo.minLod = 0.0f;
  stableSamplerInfo.maxLod = 0.0f;

  check(vkCreateSampler(g_device, &stableSamplerInfo, nullptr,
                        &g_rrStableRadianceSampler),
        "create RR stable radiance sampler failed");

  g_rrGBufferWidth = width;

  g_rrGBufferHeight = height;

  updateRRGBufferDescriptors();

  writeStableRadianceDisplayBinding(g_displayPostDescriptorSet, "displaypost");

  std::cerr << "[RR GBUFFER] created " << width << "x" << height << std::endl;

  ++g_rrGuideViewGeneration;
}

// =====================================================
// 2026-10-24 半分辨率 GI（HANDOFF-2026-10-24-GI-HALFRES.md）
//
// 图的内容与口径（两处必须逐字一致）：
//   rt_test.rgen 的 GI 变体写  vec4(indirectLight / max(brdfWeight,1e-3),
//                                   主命中视深度/米)
//   rt_test.rgen 的主变体读  3×3、w = 1/(1e-3 + |z0 - z1|)、再乘回 brdfWeight
//
// 生命周期照 createRRGuideImage：分辨率变化（DLSS 动态分辨率 / 窗口缩放）时整张
// 重建；重建后 g_giHalfNeedsClear 置位，由 recordGiHalfPass
// 在本帧命令里清一次。 图很小（707×400 内部渲染 ⇒ 354×200 RGBA16F ≈
// 0.57MB），重建代价可忽略。
// =====================================================
void updateGiHalfRayDescriptor() {
  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE ||
      g_giHalfView == VK_NULL_HANDLE) {
    return;
  }

  VkDescriptorImageInfo info{};
  info.imageView = g_giHalfView;
  info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = g_rayTracingDescriptorSet;
  write.dstBinding = 72;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  write.pImageInfo = &info;

  vkUpdateDescriptorSets(g_device, 1, &write, 0, nullptr);
}

void createGiHalfImage(uint32_t width, uint32_t height) {
  if (!giHalfEnabled()) {
    return;
  }

  const uint32_t halfWidth = std::max(1u, (width + 1u) / 2u);
  const uint32_t halfHeight = std::max(1u, (height + 1u) / 2u);

  if (g_giHalfImage != VK_NULL_HANDLE && g_giHalfWidth == halfWidth &&
      g_giHalfHeight == halfHeight) {
    return;
  }

  if (g_giHalfImage != VK_NULL_HANDLE) {
    check(FGDeviceWaitIdle(g_device),
          "wait device before GI half image recreate failed");
    destroyHistoryImage(g_giHalfImage, g_giHalfMemory, g_giHalfView,
                        g_giHalfLayout);
    g_giHalfBoundView = VK_NULL_HANDLE;
  }

  createRRGuideImage(halfWidth, halfHeight, VK_FORMAT_R16G16B16A16_SFLOAT,
                     g_giHalfImage, g_giHalfMemory, g_giHalfView,
                     g_giHalfLayout);

  g_giHalfWidth = halfWidth;
  g_giHalfHeight = halfHeight;
  g_giHalfNeedsClear = true;

  updateGiHalfRayDescriptor();
  g_giHalfBoundView = g_giHalfView;

  std::cerr << "[GI HALF] giHalfImage created " << halfWidth << "x"
            << halfHeight << " (render " << width << "x" << height << ")"
            << std::endl;
}

// ============================================================================
// 2026-11-04 A1：GI 第一反弹时域重投影历史（binding 86/87）。
// 渲染分辨率两张 rgba16f ping-pong；rgb = raw GI（乘 diffuseGILodWeight 之前的
// 域），a = 主命中视深度（a=0 = 无效，clear 天然给出）。
// 生命周期照 createGiHalfImage：分辨率变化整组重建并置 needsClear，
// 由 prepareGiTemporalHistoryImages 在本帧命令里清一次。1440p 下两张 ≈ 59MB。
// ============================================================================
void createGiTemporalImages(uint32_t width, uint32_t height) {
  if (width == 0u || height == 0u) {
    return;
  }

  if (g_giTemporalHistoryImages[0] != VK_NULL_HANDLE &&
      g_giTemporalHistoryWidth == width &&
      g_giTemporalHistoryHeight == height) {
    return;
  }

  if (g_giTemporalHistoryImages[0] != VK_NULL_HANDLE) {
    check(FGDeviceWaitIdle(g_device),
          "wait device before GI temporal history recreate failed");
    for (uint32_t i = 0u; i < 2u; ++i) {
      destroyHistoryImage(
          g_giTemporalHistoryImages[i], g_giTemporalHistoryMemories[i],
          g_giTemporalHistoryViews[i], g_giTemporalHistoryLayouts[i]);
    }
  }

  for (uint32_t i = 0u; i < 2u; ++i) {
    createRRGuideImage(
        width, height, VK_FORMAT_R16G16B16A16_SFLOAT,
        g_giTemporalHistoryImages[i], g_giTemporalHistoryMemories[i],
        g_giTemporalHistoryViews[i], g_giTemporalHistoryLayouts[i]);
    // createRRGuideImage 不重置宿主侧布局影子；重建后实际布局是 UNDEFINED，
    // 残留的 GENERAL 会让 prepare 跳过 UNDEFINED→GENERAL 转换（验证层报错）。
    g_giTemporalHistoryLayouts[i] = VK_IMAGE_LAYOUT_UNDEFINED;

    VkDescriptorImageInfo info{};
    info.imageView = g_giTemporalHistoryViews[i];
    info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = g_rayTracingDescriptorSet;
    write.dstBinding = 86u + i;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    write.pImageInfo = &info;

    vkUpdateDescriptorSets(g_device, 1, &write, 0, nullptr);
  }

  g_giTemporalHistoryWidth = width;
  g_giTemporalHistoryHeight = height;
  g_giTemporalHistoryNeedsClear = true;

  std::cerr << "[GI TEMPORAL] history created " << width << "x" << height
            << " (ping-pong, ~"
            << (static_cast<uint64_t>(width) * height * 8ull * 2ull) /
                   (1024ull * 1024ull)
            << "MB)" << std::endl;
}

// 与 prepareVPTDirectHistoryBuffers 同型：needsClear 时先 transfer 清再放屏障。
// 之后跨帧的读写依赖帧间信号量的内存依赖（vptDirectHistory 同此约定）。
void prepareGiTemporalHistoryImages(VkCommandBuffer cmd) {
  if (cmd == VK_NULL_HANDLE || g_giTemporalHistoryImages[0] == VK_NULL_HANDLE ||
      g_giTemporalHistoryImages[1] == VK_NULL_HANDLE) {
    return;
  }

  if (g_giTemporalHistoryNeedsClear) {
    VkClearColorValue clearColor{};
    VkImageSubresourceRange range{};
    range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    range.levelCount = 1u;
    range.layerCount = 1u;

    for (uint32_t i = 0u; i < 2u; ++i) {
      if (g_giTemporalHistoryLayouts[i] != VK_IMAGE_LAYOUT_GENERAL) {
        VkImageMemoryBarrier toGeneral{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toGeneral.srcAccessMask = 0u;
        toGeneral.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toGeneral.oldLayout = g_giTemporalHistoryLayouts[i];
        toGeneral.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toGeneral.image = g_giTemporalHistoryImages[i];
        toGeneral.subresourceRange = range;

        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &toGeneral);
        g_giTemporalHistoryLayouts[i] = VK_IMAGE_LAYOUT_GENERAL;
      }

      vkCmdClearColorImage(cmd, g_giTemporalHistoryImages[i],
                           VK_IMAGE_LAYOUT_GENERAL, &clearColor, 1u, &range);
    }
  }

  VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.srcAccessMask = g_giTemporalHistoryNeedsClear
                              ? VK_ACCESS_TRANSFER_WRITE_BIT
                              : VK_ACCESS_SHADER_WRITE_BIT;
  barrier.dstAccessMask =
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  barrier.subresourceRange.levelCount = 1u;
  barrier.subresourceRange.layerCount = 1u;

  for (uint32_t i = 0u; i < 2u; ++i) {
    barrier.image = g_giTemporalHistoryImages[i];
    vkCmdPipelineBarrier(cmd,
                         g_giTemporalHistoryNeedsClear
                             ? VK_PIPELINE_STAGE_TRANSFER_BIT
                             : VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &barrier);
  }

  g_giTemporalHistoryNeedsClear = false;
}

// ============================================================================
void destroySharcBuffers() {
  if (g_sharcHashEntriesBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, g_sharcHashEntriesBuffer, nullptr);
    g_sharcHashEntriesBuffer = VK_NULL_HANDLE;
  }
  if (g_sharcHashEntriesMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_sharcHashEntriesMemory, nullptr);
    g_sharcHashEntriesMemory = VK_NULL_HANDLE;
  }

  if (g_sharcAccumulationBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, g_sharcAccumulationBuffer, nullptr);
    g_sharcAccumulationBuffer = VK_NULL_HANDLE;
  }
  if (g_sharcAccumulationMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_sharcAccumulationMemory, nullptr);
    g_sharcAccumulationMemory = VK_NULL_HANDLE;
  }

  if (g_sharcResolvedBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, g_sharcResolvedBuffer, nullptr);
    g_sharcResolvedBuffer = VK_NULL_HANDLE;
  }
  if (g_sharcResolvedMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_sharcResolvedMemory, nullptr);
    g_sharcResolvedMemory = VK_NULL_HANDLE;
  }

  if (g_sharcLockBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, g_sharcLockBuffer, nullptr);
    g_sharcLockBuffer = VK_NULL_HANDLE;
  }
  if (g_sharcLockMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_sharcLockMemory, nullptr);
    g_sharcLockMemory = VK_NULL_HANDLE;
  }

  g_sharcEntryCountResolved = 0u;
  g_sharcBuffersReady = false;
  g_sharcZeroed = false;

  g_sharcHashEntriesAddress = 0u;
  g_sharcAccumulationAddress = 0u;
  g_sharcResolvedAddress = 0u;
  g_sharcLockAddress = 0u;

  if (g_sharcProbeStagingBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, g_sharcProbeStagingBuffer, nullptr);
    g_sharcProbeStagingBuffer = VK_NULL_HANDLE;
  }
  if (g_sharcProbeStagingMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_sharcProbeStagingMemory, nullptr);
    g_sharcProbeStagingMemory = VK_NULL_HANDLE;
  }

  g_sharcProbeStage = 0u;
  g_sharcProbeTickCount = 0u;
  g_sharcProbeArmTick = 0u;
}

// 创建四块缓存缓冲（幂等）。失败时置 g_sharcCreateFailed 并让
// g_sharcBuffersReady 保持 false ⇒
// 此后不再重试，着色器的模式也永远进不到"用缓存"那一档，因而不会去
// 访问未写描述符的 65..68（未写描述符被访问是 UB）。
//
// 这里**不清零**：清零放在第一个启用帧（vkCmdFillBuffer 录进本帧
// cmd），避免世界 初始化时插一次性 submit + wait。见文件上方 SHaRC 块里的说明。
void ensureSharcBuffers() {
  if (g_sharcBuffersReady || g_sharcCreateFailed) {
    return;
  }

  if (g_device == VK_NULL_HANDLE || g_physicalDevice == VK_NULL_HANDLE ||
      !sharcEnabled()) {
    return;
  }

  const uint32_t entries = static_cast<uint32_t>(1u) << sharcEntryCount();

  const VkBufferUsageFlags sharcUsage =
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
      VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

  const VkMemoryPropertyFlags sharcProps = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

  const VkDeviceSize hashBytes = static_cast<VkDeviceSize>(entries) * 8u;
  const VkDeviceSize accumulationBytes =
      static_cast<VkDeviceSize>(entries) * 16u;
  const VkDeviceSize resolvedBytes = static_cast<VkDeviceSize>(entries) * 16u;
  const VkDeviceSize lockBytes = static_cast<VkDeviceSize>(entries) * 4u;

  try {
    createBuffer(g_device, g_physicalDevice, hashBytes, sharcUsage, sharcProps,
                 g_sharcHashEntriesBuffer, g_sharcHashEntriesMemory);

    createBuffer(g_device, g_physicalDevice, accumulationBytes, sharcUsage,
                 sharcProps, g_sharcAccumulationBuffer,
                 g_sharcAccumulationMemory);

    createBuffer(g_device, g_physicalDevice, resolvedBytes, sharcUsage,
                 sharcProps, g_sharcResolvedBuffer, g_sharcResolvedMemory);

    createBuffer(g_device, g_physicalDevice, lockBytes, sharcUsage, sharcProps,
                 g_sharcLockBuffer, g_sharcLockMemory);

    g_sharcHashEntriesAddress =
        getBufferDeviceAddress(g_device, g_sharcHashEntriesBuffer);
    g_sharcAccumulationAddress =
        getBufferDeviceAddress(g_device, g_sharcAccumulationBuffer);
    g_sharcResolvedAddress =
        getBufferDeviceAddress(g_device, g_sharcResolvedBuffer);
    g_sharcLockAddress = getBufferDeviceAddress(g_device, g_sharcLockBuffer);
  } catch (...) {
    destroySharcBuffers();
    g_sharcCreateFailed = true;

    RTLog("[SHARC] 资源创建失败（显存不足？）⇒ 本次会话停用 SHaRC");
    return;
  }

  g_sharcEntryCountResolved = entries;
  g_sharcBuffersReady = true;

  {
    std::ostringstream log;
    log << "[SHARC] 缓存资源已创建"
        << " entries=" << entries
        << " hashMB=" << (static_cast<double>(hashBytes) / 1048576.0)
        << " accumMB=" << (static_cast<double>(accumulationBytes) / 1048576.0)
        << " resolvedMB=" << (static_cast<double>(resolvedBytes) / 1048576.0)
        << " lockMB=" << (static_cast<double>(lockBytes) / 1048576.0)
        << " totalMB="
        << (static_cast<double>(hashBytes + accumulationBytes + resolvedBytes +
                                lockBytes) /
            1048576.0)
        << " scale=" << sharcSceneScale() << " 待首个启用帧清零";
    RTLog(log.str());
  }
}

// 把四块缓存写进 bindings 65..68。必须在 ensureSharcBuffers() 之后、且
// g_rayTracingDescriptorSet 有效时调用。
void updateSharcDescriptors() {
  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE || !g_sharcBuffersReady) {
    return;
  }

  const VkBuffer buffers[4] = {g_sharcHashEntriesBuffer,
                               g_sharcAccumulationBuffer, g_sharcResolvedBuffer,
                               g_sharcLockBuffer};

  const uint32_t bindings[4] = {65u, 66u, 67u, 68u};

  VkDescriptorBufferInfo infos[4]{};
  VkWriteDescriptorSet writes[4]{};

  for (uint32_t index = 0u; index < 4u; ++index) {
    infos[index].buffer = buffers[index];
    infos[index].offset = 0u;
    infos[index].range = VK_WHOLE_SIZE;

    writes[index].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[index].dstSet = g_rayTracingDescriptorSet;
    writes[index].dstBinding = bindings[index];
    writes[index].descriptorCount = 1u;
    writes[index].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[index].pBufferInfo = &infos[index];
  }

  vkUpdateDescriptorSets(g_device, 4u, writes, 0u, nullptr);
}

// 默认跟随 ORION_SHARC（开了 SHaRC 就顺手做一次探针）。要跳过设
// ORION_SHARC_PROBE=0。
bool sharcProbeEnabled() {
  static const bool cached = []() {
    const char *raw = std::getenv("ORION_SHARC_PROBE");

    if (raw == nullptr || raw[0] == '\0') {
      return sharcEnabled();
    }

    return raw[0] != '0';
  }();

  return cached;
}

// 一次性提交的公共部分：分配 → begin → record() → end → submit → 等队列空闲 →
// 释放。 用函数指针而不是两个重复函数，是为了保证两处（写魔数 /
// 回读）的提交结构逐字一致。
void sharcProbeOneShotSubmit(void (*record)(VkCommandBuffer),
                             const char *label) {
  VkCommandBufferAllocateInfo allocation{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  allocation.commandPool = g_rtCommandPool;
  allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  allocation.commandBufferCount = 1u;

  VkCommandBuffer commandBuffer = VK_NULL_HANDLE;

  check(vkAllocateCommandBuffers(g_device, &allocation, &commandBuffer), label);

  VkCommandBufferBeginInfo beginInfo{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

  check(vkBeginCommandBuffer(commandBuffer, &beginInfo), label);

  record(commandBuffer);

  check(vkEndCommandBuffer(commandBuffer), label);

  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount = 1u;
  submit.pCommandBuffers = &commandBuffer;

  check(vkQueueSubmit(g_queue, 1u, &submit, VK_NULL_HANDLE), label);
  check(vkQueueWaitIdle(g_queue), label);

  vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &commandBuffer);
}
void sharcProbeRecordMagic(VkCommandBuffer commandBuffer) {
  const uint32_t hashWords[2] = {SHARC_PROBE_HASH_LO, SHARC_PROBE_HASH_HI};
  const uint32_t accumulationWords[4] = {SHARC_PROBE_ACCUM_X, 0x34343434u,
                                         0x35353535u, 0x36363636u};
  const uint32_t resolvedWords[4] = {
      SHARC_PROBE_RESOLVED_W0, SHARC_PROBE_RESOLVED_W1,
      SHARC_PROBE_RESOLVED_SAMPLE, SHARC_PROBE_RESOLVED_SAMPLE_EXT};

  vkCmdUpdateBuffer(commandBuffer, g_sharcHashEntriesBuffer, 0u, 8u, hashWords);
  vkCmdUpdateBuffer(commandBuffer, g_sharcAccumulationBuffer, 0u, 16u,
                    accumulationWords);
  vkCmdUpdateBuffer(commandBuffer, g_sharcResolvedBuffer, 0u, 16u,
                    resolvedWords);
  vkCmdUpdateBuffer(commandBuffer, g_sharcLockBuffer, 0u, 4u,
                    &SHARC_PROBE_LOCK_MAGIC);

  const VkBuffer probeBuffers[4] = {g_sharcHashEntriesBuffer,
                                    g_sharcAccumulationBuffer,
                                    g_sharcResolvedBuffer, g_sharcLockBuffer};

  VkBufferMemoryBarrier barriers[4]{};

  for (uint32_t index = 0u; index < 4u; ++index) {
    barriers[index].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    barriers[index].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[index].dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    barriers[index].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[index].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[index].buffer = probeBuffers[index];
    barriers[index].offset = 0u;
    barriers[index].size = VK_WHOLE_SIZE;
  }

  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       0u, 0u, nullptr, 4u, barriers, 0u, nullptr);
}
void sharcProbeRecordReadBack(VkCommandBuffer commandBuffer) {
  VkBufferMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.buffer = g_sharcLockBuffer;
  barrier.offset = 0u;
  barrier.size = 28u;
  vkCmdPipelineBarrier(commandBuffer,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 1u,
                       &barrier, 0u, nullptr);

  VkBufferCopy copy{};
  copy.srcOffset = 0u;
  copy.dstOffset = 0u;
  copy.size = 28u;

  vkCmdCopyBuffer(commandBuffer, g_sharcLockBuffer, g_sharcProbeStagingBuffer,
                  1u, &copy);
}

// 回读 + 逐项比对 + 打一行结论。锁缓冲在 HASH_GRID_ENABLE_64_BIT_ATOMICS=1（SDK
// 默认，
// 本工程就用这个）时完全不被缓存逻辑使用，所以拿它当回读槽不会影响任何东西。
void sharcProbeReadBackAndReport() {
  sharcProbeOneShotSubmit(sharcProbeRecordReadBack,
                          "SHaRC probe read-back submit failed");

  uint32_t words[7] = {0u, 0u, 0u, 0u, 0u, 0u, 0u};

  void *mapped = nullptr;
  check(vkMapMemory(g_device, g_sharcProbeStagingMemory, 0u, 28u, 0u, &mapped),
        "map SHaRC probe staging failed");

  std::memcpy(words, mapped, 28u);
  vkUnmapMemory(g_device, g_sharcProbeStagingMemory);

  const uint32_t expected[7] = {
      SHARC_PROBE_LOCK_MAGIC,      SHARC_PROBE_HASH_LO,
      SHARC_PROBE_HASH_HI,         SHARC_PROBE_ACCUM_X,
      SHARC_PROBE_RESOLVED_SAMPLE, SHARC_PROBE_RESOLVED_SAMPLE_EXT,
      g_sharcEntryCountResolved};
  uint32_t mismatches = 0u;

  for (uint32_t index = 0u; index < 7u; ++index) {
    if (words[index] != expected[index]) {
      ++mismatches;
    }
  }

  char line[460];
  _snprintf_s(line, sizeof(line), _TRUNCATE,
              "[SHARC PROBE] lock0=%08X hashLo=%08X hashHi=%08X accumX=%08X "
              "resolvedSample=%08X resolvedSampleExt=%08X capacity=%u "
              "| expected %08X %08X %08X %08X %08X %08X %u "
              "| verdict=%s mismatch=%u",
              words[0], words[1], words[2], words[3], words[4], words[5],
              words[6], expected[0], expected[1], expected[2], expected[3],
              expected[4], expected[5], expected[6],
              mismatches == 0u ? "PASS" : "FAIL", mismatches);

  RTLogFlushed(line);

  if (mismatches != 0u) {
    RTLogFlushed(
        "[SHARC PROBE] FAIL "
        "的含义：上面逐项与期望不符的那个字段就是错的寻址环节 "
        "—— lock0 不符 = lock 地址错；hashLo/hashHi 不符 = hashEntries 地址或 "
        "uint64 的 lo/hi 顺序错；accumX 不符 = accumulation 地址错；"
        "resolvedSample 不符 = resolved 地址或 SharcPackedData 的字节偏移错；"
        "capacity 不符 = UBO 标量 lane 与着色器读法不一致。");
  }
}

// 回读用的 host-visible staging（5a 探针与 5b 统计共用一份）。
// 2026-10-11：64 → 128 字节。5b-3 的逐环节诊断需要 lock[12..19] 八个槽，
// 64 字节只够到 lock[15]；128 字节给到 lock[31]，后面调参还有余量。
void ensureSharcStaging() {
  if (g_sharcProbeStagingBuffer != VK_NULL_HANDLE) {
    return;
  }

  createBuffer(g_device, g_physicalDevice, 128u,
               VK_BUFFER_USAGE_TRANSFER_DST_BIT,
               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
               g_sharcProbeStagingBuffer, g_sharcProbeStagingMemory, true);
}
void sharcProbeTick() {
  if (!sharcProbeEnabled() || g_sharcProbeStage >= 2u) {
    return;
  }

  if (!g_sharcBuffersReady) {
    return;
  }

  ++g_sharcProbeTickCount;

  if (g_sharcProbeStage == 0u) {
    ensureSharcStaging();

    sharcProbeOneShotSubmit(sharcProbeRecordMagic,
                            "SHaRC probe magic submit failed");

    g_sharcProbeStage = 1u;
    g_sharcProbeArmTick = g_sharcProbeTickCount;

    RTLogFlushed("[SHARC PROBE] armed: magic written into element 0 of "
                 "hashEntries / accumulation / resolved / lock; mode lane = 1 "
                 "for the next 3 frames");

    return;
  }

  if (g_sharcProbeTickCount - g_sharcProbeArmTick < 3u) {
    return;
  }

  sharcProbeReadBackAndReport();

  g_sharcProbeStage = 2u;
}

// 四块缓存缓冲的「全缓冲」屏障，供上面三条依赖复用。
void sharcCacheBarrier(VkCommandBuffer cmd, VkPipelineStageFlags srcStage,
                       VkPipelineStageFlags dstStage) {
  const VkBuffer sharcBuffers[4] = {g_sharcHashEntriesBuffer,
                                    g_sharcAccumulationBuffer,
                                    g_sharcResolvedBuffer, g_sharcLockBuffer};

  VkBufferMemoryBarrier barriers[4]{};

  for (uint32_t index = 0u; index < 4u; ++index) {
    barriers[index].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    barriers[index].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barriers[index].dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    barriers[index].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[index].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[index].buffer = sharcBuffers[index];
    barriers[index].offset = 0u;
    barriers[index].size = VK_WHOLE_SIZE;
  }

  vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0u, 0u, nullptr, 4u, barriers,
                       0u, nullptr);
}

// 首次清零。录进**本帧命令缓冲**而不是单独 submit + vkQueueWaitIdle：世界初始化
// 路径里插一次性 submit + wait 会阻塞渲染线程（本工程历史上那次 53.3ms 停顿就是
// 这么来的）。代价是那**一帧**多填充 176MB，之后就恒为 true。
//
// 必须在 RT pass 之前调用：本帧的 update 一进来就要往清零过的缓存里写。
void recordSharcZeroFillIfNeeded(VkCommandBuffer cmd) {
  if (g_sharcZeroed || !g_sharcBuffersReady) {
    return;
  }

  if (sharcProbeEnabled() && g_sharcProbeStage < 2u) {
    return;
  }

  vkCmdFillBuffer(cmd, g_sharcHashEntriesBuffer, 0u, VK_WHOLE_SIZE, 0u);
  vkCmdFillBuffer(cmd, g_sharcAccumulationBuffer, 0u, VK_WHOLE_SIZE, 0u);
  vkCmdFillBuffer(cmd, g_sharcResolvedBuffer, 0u, VK_WHOLE_SIZE, 0u);
  vkCmdFillBuffer(cmd, g_sharcLockBuffer, 0u, VK_WHOLE_SIZE, 0u);

  const VkBuffer sharcBuffers[4] = {g_sharcHashEntriesBuffer,
                                    g_sharcAccumulationBuffer,
                                    g_sharcResolvedBuffer, g_sharcLockBuffer};

  VkBufferMemoryBarrier barriers[4]{};

  for (uint32_t index = 0u; index < 4u; ++index) {
    barriers[index].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    barriers[index].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[index].dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    barriers[index].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[index].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[index].buffer = sharcBuffers[index];
    barriers[index].offset = 0u;
    barriers[index].size = VK_WHOLE_SIZE;
  }

  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       0u, 0u, nullptr, 4u, barriers, 0u, nullptr);

  g_sharcZeroed = true;

  RTLogFlushed(
      "[SHARC] 缓存首次清零已录进本帧命令缓冲（hash 32MB + accum 64MB + "
      "resolved 64MB + lock 16MB 一次性 vkCmdFillBuffer）；"
      "模式 lane 从本帧起 = 3（update+query）或 2（只 query）");
}

// Resolve 管线。复用 set 0
// 的**现有**描述符集布局（g_rayTracingDescriptorSetLayout）： 这个 pass
// 只读相机 UBO（binding 2），三块缓存是经 UBO 的设备地址以 buffer_reference
// 进来的 —— 所以不需要新的描述符集布局 / 池。
void ensureSharcResolvePipeline() {
  if (g_sharcResolvePipeline != VK_NULL_HANDLE ||
      g_sharcResolvePipelineFailed) {
    return;
  }

  if (g_device == VK_NULL_HANDLE ||
      g_rayTracingDescriptorSetLayout == VK_NULL_HANDLE || !sharcEnabled()) {
    return;
  }

  VkPushConstantRange resolvePushRange{};
  resolvePushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  resolvePushRange.offset = 0u;
  resolvePushRange.size = 8u;

  VkPipelineLayoutCreateInfo pipelineLayoutInfo{
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pipelineLayoutInfo.setLayoutCount = 1u;
  pipelineLayoutInfo.pSetLayouts = &g_rayTracingDescriptorSetLayout;
  pipelineLayoutInfo.pushConstantRangeCount = 1u;
  pipelineLayoutInfo.pPushConstantRanges = &resolvePushRange;

  try {
    check(vkCreatePipelineLayout(g_device, &pipelineLayoutInfo, nullptr,
                                 &g_sharcResolvePipelineLayout),
          "SHaRC resolve pipeline layout failed");

    const std::vector<uint8_t> code =
        loadSpv("shaders/rt_sharc_resolve.comp.spv");
    VkShaderModule shader = createShaderModule(g_device, code);

    VkPipelineShaderStageCreateInfo stage{
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stage.module = shader;
    stage.pName = "main";

    VkComputePipelineCreateInfo pipelineInfo{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipelineInfo.stage = stage;
    pipelineInfo.layout = g_sharcResolvePipelineLayout;

    const VkResult result = vkCreateComputePipelines(
        g_device, getSharedPipelineCache(), 1u, &pipelineInfo, nullptr,
        &g_sharcResolvePipeline);

    vkDestroyShaderModule(g_device, shader, nullptr);

    check(result, "SHaRC resolve pipeline failed");

    RTLogFlushed("[SHARC] Resolve 管线已创建（rt_sharc_resolve.comp.spv，"
                 "复用 set 0 布局，local_size=64）");
  } catch (...) {
    g_sharcResolvePipelineFailed = true;
    g_sharcResolvePipeline = VK_NULL_HANDLE;
    RTLogFlushed("[SHARC] Resolve 管线创建失败 ⇒ 本次会话不跑 Resolve pass");
  }
}
void destroySharcUpdatePipeline() {
  if (g_sharcUpdateSbtBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, g_sharcUpdateSbtBuffer, nullptr);
    g_sharcUpdateSbtBuffer = VK_NULL_HANDLE;
  }
  if (g_sharcUpdateSbtMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_sharcUpdateSbtMemory, nullptr);
    g_sharcUpdateSbtMemory = VK_NULL_HANDLE;
  }
  if (g_sharcUpdatePipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_sharcUpdatePipeline, nullptr);
    g_sharcUpdatePipeline = VK_NULL_HANDLE;
  }
}
void ensureSharcUpdatePipeline() {
  if (g_sharcUpdatePipeline != VK_NULL_HANDLE || g_sharcUpdatePipelineFailed) {
    return;
  }

  if (!sharcEnabled()) {
    return;
  }
  if (g_rayTracingPipelineLayout == VK_NULL_HANDLE ||
      g_handleSizeAligned == 0u) {
    return;
  }

  RTLog("[SHARC] update pass：开始创建第二 RT "
        "管线（驱动编译着色器，可能阻塞数秒）");

  try {
    const bool k1k2NoSer = []() {
      const char *raw = std::getenv("ORION_K1K2_NO_SER");
      return raw != nullptr && raw[0] != '\0' && raw[0] != '0';
    }();
    const bool serShaderRequested = !k1k2NoSer && serShaderVariantWanted();
    std::vector<uint8_t> updateRgen;
    if (serShaderRequested) {
      try {
        updateRgen = loadSpv("shaders/rt_test_sharc_update_ser.rgen.spv");
      } catch (const std::exception &) {
        RTLog("[SHARC] ser spv 加载失败，回退 plain: "
              "shaders/rt_test_sharc_update_ser.rgen.spv");
      }
    }
    if (updateRgen.empty()) {
      updateRgen = loadSpv("shaders/rt_test_sharc_update.rgen.spv");
    }
    auto chit = loadSpv("shaders/rt_secondary_gi.rchit.spv");
    auto miss = loadSpv("shaders/rt_test_nocloud.rmiss.spv");
    auto ahit = loadSpv("shaders/rt_secondary.rahit.spv");
    auto translucentAhit =
        loadSpv("shaders/rt_secondary_translucent.rahit.spv");

    VkShaderModule mods[5]{};
    const char *entry = "main";
    VkShaderModuleCreateInfo mci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    auto makeModule = [&](const std::vector<uint8_t> &code,
                          VkShaderModule &out) {
      mci.codeSize = code.size();
      mci.pCode = reinterpret_cast<const uint32_t *>(code.data());
      check(vkCreateShaderModule(g_device, &mci, nullptr, &out),
            "Failed to create SHaRC update shader module");
    };
    makeModule(updateRgen, mods[0]);
    makeModule(chit, mods[1]);
    makeModule(miss, mods[2]);
    makeModule(ahit, mods[3]);
    makeModule(translucentAhit, mods[4]);

    VkPipelineShaderStageCreateInfo stages[6]{};
    const VkShaderStageFlagBits stageKinds[6] = {
        VK_SHADER_STAGE_RAYGEN_BIT_KHR,
        VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR,
        VK_SHADER_STAGE_MISS_BIT_KHR,
        VK_SHADER_STAGE_ANY_HIT_BIT_KHR,
        VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR,
        VK_SHADER_STAGE_ANY_HIT_BIT_KHR};
    const uint32_t stageModules[6] = {0u, 1u, 2u, 3u, 1u, 4u};
    for (uint32_t i = 0u; i < 6u; ++i) {
      stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[i].stage = stageKinds[i];
      stages[i].module = mods[stageModules[i]];
      stages[i].pName = entry;
    }

    VkRayTracingShaderGroupCreateInfoKHR groups[5]{};
    groups[0].sType =
        VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
    groups[0].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
    groups[0].generalShader = 0u;
    groups[0].closestHitShader = VK_SHADER_UNUSED_KHR;
    groups[0].anyHitShader = VK_SHADER_UNUSED_KHR;
    groups[0].intersectionShader = VK_SHADER_UNUSED_KHR;
    groups[1] = groups[0];
    groups[1].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
    groups[1].generalShader = VK_SHADER_UNUSED_KHR;
    groups[1].closestHitShader = 1u;
    groups[1].anyHitShader = 3u;
    groups[2] = groups[0];
    groups[2].generalShader = 2u;
    groups[3] = groups[1];
    groups[3].closestHitShader = 4u;
    groups[3].anyHitShader = 5u;
    groups[4] = groups[1];

    VkRayTracingPipelineCreateInfoKHR pci{
        VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR};
    pci.stageCount = 6u;
    pci.pStages = stages;
    pci.groupCount = 5u;
    pci.pGroups = groups;
    pci.maxPipelineRayRecursionDepth = 1u;
    pci.layout = g_rayTracingPipelineLayout;
    if (g_ommNativeEnabled) {
      pci.flags |= VK_PIPELINE_CREATE_RAY_TRACING_OPACITY_MICROMAP_BIT_EXT;
    }

    // 2026-11-02 P0（冷编分解）：走计时包装，cache / deferredOperation / 1 条
    // createInfo 与原调用逐位一致，只多一条 [PERF PIPE] kind=rt 日志。
    check(OrionCreateRayTracingPipelineTimed("sharc-update", 1u, &pci,
                                             getSharedPipelineCache(),
                                             &g_sharcUpdatePipeline),
          "Failed to create SHaRC update RT pipeline");

    for (uint32_t i = 0u; i < 5u; ++i) {
      vkDestroyShaderModule(g_device, mods[i], nullptr);
    }

    auto getHandles =
        reinterpret_cast<PFN_vkGetRayTracingShaderGroupHandlesKHR>(
            vkGetDeviceProcAddr(g_device,
                                "vkGetRayTracingShaderGroupHandlesKHR"));
    if (!getHandles) {
      throw std::runtime_error(
          "vkGetRayTracingShaderGroupHandlesKHR unavailable");
    }

    VkPhysicalDeviceRayTracingPipelinePropertiesKHR rtProps{};
    rtProps.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR;
    VkPhysicalDeviceProperties2 props2{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    props2.pNext = &rtProps;
    vkGetPhysicalDeviceProperties2(g_physicalDevice, &props2);

    const uint32_t hs = rtProps.shaderGroupHandleSize;
    const uint32_t ha = rtProps.shaderGroupHandleAlignment;
    const uint32_t ba = rtProps.shaderGroupBaseAlignment;
    const uint32_t handleAligned = ((hs + ha - 1u) / ha) * ha;
    const uint32_t raygenOffset = 0u;
    const uint32_t missOffset =
        ((raygenOffset + handleAligned + ba - 1u) / ba) * ba;
    const uint32_t hitOffset =
        ((missOffset + handleAligned + ba - 1u) / ba) * ba;
    const uint32_t sbtSize =
        ((hitOffset + SBT_HIT_RECORD_COUNT * handleAligned + ba - 1u) / ba) *
        ba;

    const uint32_t sharcRaygenGroup = 0u;
    const uint32_t sharcMissGroup = 2u;
    const uint32_t sharcOpaqueGroup = 1u;
    const uint32_t sharcAlphaGroup = 3u;
    const uint32_t sharcWaterGroup = 4u;
    const uint32_t sharcGroupCount = 5u;

    std::vector<uint8_t> handles((size_t)sharcGroupCount * hs, 0);
    check(getHandles(g_device, g_sharcUpdatePipeline, 0u, sharcGroupCount,
                     handles.size(), handles.data()),
          "Failed to get SHaRC update RT shader handles");

    std::vector<uint8_t> data((size_t)sbtSize, 0);
    std::memcpy(data.data() + raygenOffset,
                handles.data() + sharcRaygenGroup * hs, hs);
    std::memcpy(data.data() + missOffset, handles.data() + sharcMissGroup * hs,
                hs);
    const uint32_t recordGroups[SBT_HIT_RECORD_COUNT] = {
        sharcOpaqueGroup, sharcOpaqueGroup, sharcAlphaGroup, sharcWaterGroup,
        sharcOpaqueGroup};
    for (uint32_t record = 0u; record < SBT_HIT_RECORD_COUNT; ++record) {
      std::memcpy(data.data() + hitOffset + record * handleAligned,
                  handles.data() + recordGroups[record] * hs, hs);
    }

    uploadDeviceLocalBufferOnce(data.data(), sbtSize,
                                VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR |
                                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                g_sharcUpdateSbtBuffer, g_sharcUpdateSbtMemory);

    const uint64_t sbtAddress =
        getBufferDeviceAddress(g_device, g_sharcUpdateSbtBuffer);
    g_sharcUpdateRaygenRegion.deviceAddress = sbtAddress + raygenOffset;
    g_sharcUpdateRaygenRegion.stride = handleAligned;
    g_sharcUpdateRaygenRegion.size = handleAligned;
    g_sharcUpdateMissRegion.deviceAddress = sbtAddress + missOffset;
    g_sharcUpdateMissRegion.stride = handleAligned;
    g_sharcUpdateMissRegion.size = handleAligned;
    g_sharcUpdateHitRegion.deviceAddress = sbtAddress + hitOffset;
    g_sharcUpdateHitRegion.stride = handleAligned;
    g_sharcUpdateHitRegion.size = SBT_HIT_RECORD_COUNT * handleAligned;
    g_sharcUpdateCallableRegion.deviceAddress = 0u;
    g_sharcUpdateCallableRegion.stride = 0u;
    g_sharcUpdateCallableRegion.size = 0u;

    RTLog("[SHARC] update pass 管线已创建（rt_test_sharc_update.rgen.spv，"
          "K2-I 轻量化变体 + 自适应块级选点）");
  } catch (const std::exception &error) {
    RTLog(std::string("[SHARC] update pass 管线创建失败（本会话不再重试，"
                      "查询将查不到缓存 ⇒ 渲染退回实追）：") +
          error.what());
    destroySharcUpdatePipeline();
    g_sharcUpdatePipelineFailed = true;
    g_sharcUpdatePipeline = VK_NULL_HANDLE;
  }
}
namespace {
uint32_t sharcResolveParityValue() {
  static const uint32_t sSharcResolveParity = []() {
    const char *raw = std::getenv("ORION_SHARC_RESOLVE_PARITY");
    if (raw == nullptr || raw[0] == '\0') {
      // 2026-12-13 R11-3b: 默认 Resolve 间隔由 2 帧放宽至 3 帧（126 FPS 下约
      // 24ms 刷新一次， 降低 33% 哈希表 Resolve 带宽）。回退：置
      // kSharcResolveParityR11Opt = false。
      constexpr bool kSharcResolveParityR11Opt = true;
      return kSharcResolveParityR11Opt ? 3u : 2u;
    }
    const int parsed = std::atoi(raw);
    if (parsed < 1) {
      return 1u;
    }
    return static_cast<uint32_t>(parsed > 4 ? 4 : parsed);
  }();
  return sSharcResolveParity;
}

uint32_t s_sharcResolveTick = 0u;

bool sharcResolveDueThisFrame() {
  if (!g_sharcZeroed || !g_sharcBuffersReady) {
    return false;
  }
  if (g_sharcUrgentResolveFrames.load(std::memory_order_relaxed) > 0u) {
    return true;
  }
  const uint32_t parity = sharcResolveParityValue();
  return parity <= 1u || (s_sharcResolveTick % parity) == 0u;
}

VkPipelineLayout s_k2iCompactPipelineLayout = VK_NULL_HANDLE;
// 2026-12-21 Phase 2 Batch 3: Voxel-SHaRC pure Compute mid/far-field GI (zero
// RT cold compile).
static constexpr bool kVOXEL_SHARC_GI_OPT = true;
VkPipeline s_k2iVoxelSharcPipeline = VK_NULL_HANDLE;
bool s_k2iVoxelSharcPipelineFailed = false;
VkBuffer s_voxelSharcCompactBuffer = VK_NULL_HANDLE;
VkDeviceMemory s_voxelSharcCompactMemory = VK_NULL_HANDLE;
VkDeviceAddress s_voxelSharcCompactAddress = 0ull;
uint32_t s_voxelSharcCompactCapacity = 0u;
// 2026-12-21 §118 实机录屏证伪回退：在 30% 稀疏基础上二次抽稀至 15%/7.5% 导致
// 快速转视角去遮挡区 54% 空洞被 DLSS-RR 糊成暗斑，且全屏 8-tap
// 重采样抵消耗时收益。
static constexpr bool kSTGI_RESAMPLE_OPT = false;
VkPipeline s_k2iStgiResolvePipeline = VK_NULL_HANDLE;
bool s_k2iStgiResolvePipelineFailed = false;
VkBuffer s_stgiMetaBuffers[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
VkDeviceMemory s_stgiMetaMemories[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
VkDeviceAddress s_stgiMetaAddresses[2] = {0ull, 0ull};
uint32_t s_stgiMetaCapacity = 0u;
bool s_stgiMetaNeedsClear = true;

// ============================================================================
// 2026-12-29 ReSTIR PT Enhanced (I3D 2026) — Optional UI Near/Mid GI Pipeline
// Lazy-allocated ONLY when g_restirPtGiMode != 0 (OFF = 0 VRAM, 0 GPU cost).
// Exact 64-byte GiPathReservoir Ping-Pong (2 x 64B/px) + 4B/px DupMap buffer.
// ============================================================================
VkPipelineLayout s_restirPtPipelineLayout = VK_NULL_HANDLE;
VkPipeline s_restirPtDupMapPipeline = VK_NULL_HANDLE;
bool s_restirPtDupMapPipelineFailed = false;
VkPipeline s_restirPtTemporalPipeline = VK_NULL_HANDLE;
bool s_restirPtTemporalPipelineFailed = false;
VkPipeline s_restirPtSpatialPipeline = VK_NULL_HANDLE;
bool s_restirPtSpatialPipelineFailed = false;
VkBuffer s_restirPtResBuffers[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
VkDeviceMemory s_restirPtResMemories[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
VkDeviceAddress s_restirPtResAddresses[2] = {0ull, 0ull};
VkBuffer s_restirPtDupBuffer = VK_NULL_HANDLE;
VkDeviceMemory s_restirPtDupMemory = VK_NULL_HANDLE;
VkDeviceAddress s_restirPtDupAddress = 0ull;
uint32_t s_restirPtCapacity = 0u;
uint32_t s_restirPtAllocWidth = 0u;
uint32_t s_restirPtAllocHeight = 0u;
bool s_restirPtNeedsClear = true;
uint32_t s_restirPtConsecutiveFrames = 0u;

struct RestirPtPushHost {
  uint32_t resPrevBda[2];   // offset 0
  uint32_t resCurrBda[2];   // offset 8
  uint32_t dupBufBda[2];    // offset 16
  uint32_t padBda[2];       // offset 24 (matches GLSL std430 16-byte align of uvec4)
  uint32_t dimsAndFlags[4]; // offset 32
  float deltaCamAndFov[4];  // offset 48
  int32_t pairParams[4];    // offset 64
  float extraParams[4];     // offset 80
};
static_assert(offsetof(RestirPtPushHost, dimsAndFlags) == 32u,
              "RestirPtPushHost::dimsAndFlags must start at offset 32");
static_assert(sizeof(RestirPtPushHost) == 96u,
              "RestirPtPushHost must match 96-byte GLSL push_constant");

void destroyRestirPtResourcesImpl() {
  if (g_device == VK_NULL_HANDLE) {
    return;
  }
  if (s_restirPtDupMapPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, s_restirPtDupMapPipeline, nullptr);
    s_restirPtDupMapPipeline = VK_NULL_HANDLE;
  }
  if (s_restirPtTemporalPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, s_restirPtTemporalPipeline, nullptr);
    s_restirPtTemporalPipeline = VK_NULL_HANDLE;
  }
  if (s_restirPtSpatialPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, s_restirPtSpatialPipeline, nullptr);
    s_restirPtSpatialPipeline = VK_NULL_HANDLE;
  }
  if (s_restirPtPipelineLayout != VK_NULL_HANDLE) {
    vkDestroyPipelineLayout(g_device, s_restirPtPipelineLayout, nullptr);
    s_restirPtPipelineLayout = VK_NULL_HANDLE;
  }
  s_restirPtDupMapPipelineFailed = false;
  s_restirPtTemporalPipelineFailed = false;
  s_restirPtSpatialPipelineFailed = false;
  for (uint32_t i = 0u; i < 2u; ++i) {
    if (s_restirPtResBuffers[i] != VK_NULL_HANDLE) {
      vkDestroyBuffer(g_device, s_restirPtResBuffers[i], nullptr);
      s_restirPtResBuffers[i] = VK_NULL_HANDLE;
    }
    if (s_restirPtResMemories[i] != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, s_restirPtResMemories[i], nullptr);
      s_restirPtResMemories[i] = VK_NULL_HANDLE;
    }
    s_restirPtResAddresses[i] = 0ull;
  }
  if (s_restirPtDupBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, s_restirPtDupBuffer, nullptr);
    s_restirPtDupBuffer = VK_NULL_HANDLE;
  }
  if (s_restirPtDupMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, s_restirPtDupMemory, nullptr);
    s_restirPtDupMemory = VK_NULL_HANDLE;
  }
  s_restirPtDupAddress = 0ull;
  s_restirPtCapacity = 0u;
  s_restirPtAllocWidth = 0u;
  s_restirPtAllocHeight = 0u;
  s_restirPtNeedsClear = true;
  s_restirPtConsecutiveFrames = 0u;
}

static void ensureRestirPtResources(uint32_t width, uint32_t height,
                                    bool alreadyWaitedIdle = false) {
  if (g_device == VK_NULL_HANDLE || g_physicalDevice == VK_NULL_HANDLE ||
      g_rayTracingDescriptorSetLayout == VK_NULL_HANDLE || width == 0u ||
      height == 0u) {
    return;
  }
  const uint32_t pixels = width * height;
  const bool needRealloc =
      (s_restirPtResBuffers[0] == VK_NULL_HANDLE || s_restirPtCapacity < pixels);
  if (needRealloc) {
    if (s_restirPtResBuffers[0] != VK_NULL_HANDLE && !alreadyWaitedIdle) {
      FGDeviceWaitIdle(g_device);
    }
    for (uint32_t i = 0u; i < 2u; ++i) {
      if (s_restirPtResBuffers[i] != VK_NULL_HANDLE) {
        vkDestroyBuffer(g_device, s_restirPtResBuffers[i], nullptr);
        s_restirPtResBuffers[i] = VK_NULL_HANDLE;
      }
      if (s_restirPtResMemories[i] != VK_NULL_HANDLE) {
        vkFreeMemory(g_device, s_restirPtResMemories[i], nullptr);
        s_restirPtResMemories[i] = VK_NULL_HANDLE;
      }
      s_restirPtResAddresses[i] = 0ull;
    }
    if (s_restirPtDupBuffer != VK_NULL_HANDLE) {
      vkDestroyBuffer(g_device, s_restirPtDupBuffer, nullptr);
      s_restirPtDupBuffer = VK_NULL_HANDLE;
    }
    if (s_restirPtDupMemory != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, s_restirPtDupMemory, nullptr);
      s_restirPtDupMemory = VK_NULL_HANDLE;
    }
    s_restirPtDupAddress = 0ull;
    s_restirPtCapacity = 0u;

    const VkDeviceSize resBytes = static_cast<VkDeviceSize>(pixels) * 64ull;
    const VkDeviceSize dupBytes = static_cast<VkDeviceSize>(pixels) * 4ull;
    bool allOk = true;
    for (uint32_t i = 0u; i < 2u; ++i) {
      createBuffer(g_device, g_physicalDevice, resBytes,
                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                       VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                       VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, s_restirPtResBuffers[i],
                   s_restirPtResMemories[i], false);
      if (s_restirPtResBuffers[i] != VK_NULL_HANDLE) {
        s_restirPtResAddresses[i] =
            getBufferDeviceAddress(g_device, s_restirPtResBuffers[i]);
      } else {
        allOk = false;
      }
    }
    createBuffer(g_device, g_physicalDevice, dupBytes,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, s_restirPtDupBuffer,
                 s_restirPtDupMemory, false);
    if (s_restirPtDupBuffer != VK_NULL_HANDLE) {
      s_restirPtDupAddress =
          getBufferDeviceAddress(g_device, s_restirPtDupBuffer);
    } else {
      allOk = false;
    }
    if (allOk) {
      s_restirPtCapacity = pixels;
      s_restirPtAllocWidth = width;
      s_restirPtAllocHeight = height;
      s_restirPtNeedsClear = true;
      s_restirPtConsecutiveFrames = 0u;
      RTLog("[RESTIR-PT GI] lazy buffers allocated: " + std::to_string(width) +
            "x" + std::to_string(height) + " (" +
            std::to_string((resBytes * 2ull + dupBytes) / (1024ull * 1024ull)) +
            " MB)");
    }
  } else if (s_restirPtAllocWidth != width || s_restirPtAllocHeight != height) {
    // Shrunk or aspect-changed within existing capacity: reuse buffers with 0 WaitIdle!
    s_restirPtAllocWidth = width;
    s_restirPtAllocHeight = height;
    s_restirPtNeedsClear = true;
    s_restirPtConsecutiveFrames = 0u;
  }

  if (s_restirPtPipelineLayout == VK_NULL_HANDLE) {
    try {
      VkPushConstantRange pushRange{};
      pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
      pushRange.offset = 0u;
      pushRange.size = sizeof(RestirPtPushHost);
      VkPipelineLayoutCreateInfo plci{
          VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      plci.setLayoutCount = 1u;
      plci.pSetLayouts = &g_rayTracingDescriptorSetLayout;
      plci.pushConstantRangeCount = 1u;
      plci.pPushConstantRanges = &pushRange;
      check(vkCreatePipelineLayout(g_device, &plci, nullptr,
                                   &s_restirPtPipelineLayout),
            "ReSTIR PT pipeline layout failed");
    } catch (const std::exception &err) {
      s_restirPtPipelineLayout = VK_NULL_HANDLE;
      s_restirPtDupMapPipelineFailed = true;
      s_restirPtTemporalPipelineFailed = true;
      s_restirPtSpatialPipelineFailed = true;
      RTLog(std::string("[RESTIR-PT GI] layout 创建失败: ") + err.what());
      return;
    }
  }

  auto ensureRestirPipe = [](const char *spvPath, const char *tag,
                             VkPipeline &pipe, bool &failed) {
    if (pipe != VK_NULL_HANDLE || failed ||
        s_restirPtPipelineLayout == VK_NULL_HANDLE) {
      return;
    }
    try {
      const std::vector<uint8_t> code = loadSpv(spvPath);
      VkShaderModule mod = createShaderModule(g_device, code);
      VkPipelineShaderStageCreateInfo st{
          VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
      st.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      st.module = mod;
      st.pName = "main";
      VkComputePipelineCreateInfo ci{
          VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.stage = st;
      ci.layout = s_restirPtPipelineLayout;
      const VkResult res = vkCreateComputePipelines(
          g_device, getSharedPipelineCache(), 1u, &ci, nullptr, &pipe);
      vkDestroyShaderModule(g_device, mod, nullptr);
      check(res, "ReSTIR PT compute pipeline creation failed");
      RTLog(std::string(tag) + " 就绪 (" + spvPath + ")");
    } catch (const std::exception &err) {
      pipe = VK_NULL_HANDLE;
      failed = true;
      RTLog(std::string(tag) + " 不可用，自动回退: " + err.what());
    }
  };

  ensureRestirPipe("shaders/k2i_restir_pt_dupmap.comp.spv",
                   "[RESTIR-PT DUPMAP]", s_restirPtDupMapPipeline,
                   s_restirPtDupMapPipelineFailed);
  ensureRestirPipe("shaders/k2i_restir_pt_temporal.comp.spv",
                   "[RESTIR-PT TEMPORAL]", s_restirPtTemporalPipeline,
                   s_restirPtTemporalPipelineFailed);
  ensureRestirPipe("shaders/k2i_restir_pt_spatial.comp.spv",
                   "[RESTIR-PT SPATIAL]", s_restirPtSpatialPipeline,
                   s_restirPtSpatialPipelineFailed);
}
// 2026-12-21 Option 1 Batch 1/2B 实机实证回退：341-377 KB 大体积 Compute 变体 +
// 波次内 COMPUTE->RT 屏障在 Wave 2 导致 k2loc +0.37 ms 退化且触发 JIT
// watchdog，不如既有精简 plain .rgen（已内联 rayQueryEXT 95%+
// 无波次内屏障）。保留 Wave 1 Batch 2A 水域掩码精确裁剪。
static constexpr bool kK2_SUNB_INLINE_COMPUTE_OPT = false;
VkPipeline s_k2sunBInlinePipeline = VK_NULL_HANDLE;
bool s_k2sunBInlinePipelineFailed = false;
VkBuffer s_sunBInputBuffer = VK_NULL_HANDLE;
VkDeviceMemory s_sunBInputMemory = VK_NULL_HANDLE;
VkDeviceAddress s_sunBInputAddress = 0ull;
uint32_t s_sunBInputCapacity = 0u;
static constexpr bool kK2_LOC_NEE_INLINE_COMPUTE_OPT = false;
VkPipeline s_k2locNeeInlinePipeline = VK_NULL_HANDLE;
bool s_k2locNeeInlinePipelineFailed = false;
VkBuffer s_neeInputBuffer = VK_NULL_HANDLE;
VkDeviceMemory s_neeInputMemory = VK_NULL_HANDLE;
VkDeviceAddress s_neeInputAddress = 0ull;
uint32_t s_neeInputCapacity = 0u;
// 2026-12-21 Option 1 Batch 4: 512x512 terrainHeightMap Set 1 for
// K2-Mega-Compact (0 RT descriptor layout changes, 0 RT cold compile).
static constexpr bool kMEGA_COMPACT_TERRAIN_HEIGHT_CULL = true;
VkDescriptorSetLayout s_megaTerrainHeightSetLayout = VK_NULL_HANDLE;
VkDescriptorPool s_megaTerrainHeightPool = VK_NULL_HANDLE;
VkDescriptorSet s_megaTerrainHeightSet = VK_NULL_HANDLE;
VkPipelineLayout s_k2MegaCompactPipelineLayout = VK_NULL_HANDLE;
VkImageView s_megaTerrainHeightBoundView = VK_NULL_HANDLE;
VkSampler s_megaTerrainHeightBoundSampler = VK_NULL_HANDLE;

struct CompactSlotHeaderHost {
  uint32_t width;
  uint32_t height;
  uint32_t depth;
  uint32_t mode;
  uint32_t activeCount;
  uint32_t baseElemOffset;
  uint32_t pad0;
  uint32_t pad1;
};
static_assert(sizeof(CompactSlotHeaderHost) == 32u,
              "CompactSlotHeaderHost must match 32-byte shader header");

void recordCompactIndirectTrace(
    VkCommandBuffer cmd, uint32_t width, uint32_t height,
    VkPipeline compactPipeline, VkPipeline rtPipeline,
    const VkStridedDeviceAddressRegionKHR *raygenRegion,
    const VkStridedDeviceAddressRegionKHR *missRegion,
    const VkStridedDeviceAddressRegionKHR *hitRegion,
    const VkStridedDeviceAddressRegionKHR *callableRegion,
    PFN_vkCmdTraceRaysIndirectKHR traceIndirect, uint32_t compactMode = 1u,
    uint32_t dispatchX = 0u, uint32_t dispatchY = 0u, uint32_t slotIndex = 0u);
void recordCompactBufferDisabledFallback(VkCommandBuffer cmd, uint32_t height,
                                         uint32_t slotIndex = 0u);
} // namespace

void destroyRestirPtResources() { destroyRestirPtResourcesImpl(); }

void recordSharcUpdateImpl(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                           bool skipTrailingBarrier) {
  if (!g_sharcZeroed || !g_sharcBuffersReady ||
      g_matReuseBuffer == VK_NULL_HANDLE) {
    return;
  }
  if (g_rayTracingPipelineLayout == VK_NULL_HANDLE ||
      g_rayTracingDescriptorSet == VK_NULL_HANDLE) {
    return;
  }

  if (!sharcUpdateEnabled()) {
    return;
  }

  ensureSharcUpdatePipeline();
  if (g_sharcUpdatePipeline == VK_NULL_HANDLE) {
    return;
  }

  auto trace = getCmdTraceRays();
  if (!trace) {
    return;
  }

  createK2DirectImage(width, height);
  ensureK2iCompactResources(width, height);

  const uint32_t sharcUpdateBlock = sharcFrameBlock(width, height);
  const uint32_t sharcUpdateWidth =
      std::max(1u, (width + sharcUpdateBlock - 1u) / sharcUpdateBlock);
  const uint32_t sharcUpdateHeight =
      std::max(1u, (height + sharcUpdateBlock - 1u) / sharcUpdateBlock);

  auto traceIndirect = getCmdTraceRaysIndirect();
  const bool useCompact =
      traceRaysIndirectSupported() && traceIndirect != nullptr &&
      g_sharcCompactPipeline != VK_NULL_HANDLE &&
      s_k2iCompactPipelineLayout != VK_NULL_HANDLE &&
      g_k2iCompactBuffer != VK_NULL_HANDLE && g_k2iCompactBufferAddress != 0u &&
      g_k2DirectView != VK_NULL_HANDLE;

  {
    ScopedVkDebugLabel sharcUpLabel(cmd, "SHaRC-Update");
    if (useCompact) {
      recordCompactIndirectTrace(
          cmd, width, height, g_sharcCompactPipeline, g_sharcUpdatePipeline,
          &g_sharcUpdateRaygenRegion, &g_sharcUpdateMissRegion,
          &g_sharcUpdateHitRegion, &g_sharcUpdateCallableRegion, traceIndirect,
          1u, (sharcUpdateWidth + 15u) / 16u, (sharcUpdateHeight + 15u) / 16u,
          5u);
    } else {
      recordCompactBufferDisabledFallback(cmd, height, 5u);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                        g_sharcUpdatePipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                              g_rayTracingPipelineLayout, 0u, 1u,
                              &g_rayTracingDescriptorSet, 0u, nullptr);
      trace(cmd, &g_sharcUpdateRaygenRegion, &g_sharcUpdateMissRegion,
            &g_sharcUpdateHitRegion, &g_sharcUpdateCallableRegion,
            sharcUpdateWidth, sharcUpdateHeight, 1u);
    }
  }

  if (!skipTrailingBarrier) {
    sharcCacheBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                      VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR);
  }
}
void recordSharcUpdate(VkCommandBuffer cmd, uint32_t width, uint32_t height) {
  recordSharcUpdateImpl(cmd, width, height, false);
}
static void recordSharcResolveImpl(VkCommandBuffer cmd, bool skipLeadingBarrier,
                                   bool skipTrailingBarrier = false) {
  if (!g_sharcZeroed || !g_sharcBuffersReady) {
    return;
  }

  ensureSharcResolvePipeline();

  if (g_sharcResolvePipeline == VK_NULL_HANDLE) {
    return;
  }

  // 2026-11-06：Resolve 是"消耗性读取"——SharcResolveEntry 把 accumulation
  // 归一化 写进 resolved 并推进 sampleData / staleFrameNum 计数 （shader 侧
  // sharc/SharcCommon.h:826-950），被跳过的帧不会丢样本，只是把累积 留到下一次
  // Resolve 一起合并。 成本：hash 32MB + accumulation 64MB + resolved 64MB +
  // lock 16MB = 176MB， 全量扫描（1<<22 entry ⇒ 65536 个
  // workgroup）的显存流量地板约 0.20~0.25 ms/帧。 ORION_SHARC_RESOLVE_PARITY=1
  // 回到每帧（默认 1 = 拆灯/熄灯即时响应）。
  const uint32_t parity = sharcResolveParityValue();
  const uint32_t urgentLeft =
      g_sharcUrgentResolveFrames.load(std::memory_order_relaxed);
  if (urgentLeft > 0u) {
    g_sharcUrgentResolveFrames.store(urgentLeft - 1u,
                                     std::memory_order_relaxed);
    ++s_sharcResolveTick;
  } else if (parity > 1u && (s_sharcResolveTick++ % parity) != 0u) {
    return;
  }

  if (!skipLeadingBarrier) {
    sharcCacheBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  }

  {
    ScopedVkDebugLabel sharcResLabel(cmd, "SHaRC-Resolve");
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                      g_sharcResolvePipeline);

    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            g_sharcResolvePipelineLayout, 0u, 1u,
                            &g_rayTracingDescriptorSet, 0u, nullptr);

    // 2026-12-11 Perf Round 3 #5: 176MB 哈希表拆 4 切片（44MB/帧，4 帧=32ms
    // 一轮， 配合 staleFrameNumMax=128u 无冷态退化），将 SHaRC-Resolve
    // 带宽开销再减半。
    const uint32_t sliceCount = (parity <= 1u) ? 4u : 1u;
    const uint32_t sliceIdx =
        (sliceCount > 1u) ? static_cast<uint32_t>(g_perfL10FrameSerial & 3u)
                          : 0u;
    const uint32_t entriesPerSlice =
        (g_sharcEntryCountResolved + sliceCount - 1u) / sliceCount;
    const uint32_t sliceBase = sliceIdx * entriesPerSlice;
    const uint32_t sliceEntries =
        (sliceBase < g_sharcEntryCountResolved)
            ? std::min(entriesPerSlice, g_sharcEntryCountResolved - sliceBase)
            : 0u;
    if (sliceEntries > 0u) {
      const uint32_t sharcPush[2] = {sliceBase, sliceEntries};
      vkCmdPushConstants(cmd, g_sharcResolvePipelineLayout,
                         VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(sharcPush),
                         sharcPush);

      const uint32_t sharcResolveGroups = (sliceEntries + 255u) / 256u;

      vkCmdDispatch(cmd, sharcResolveGroups, 1u, 1u);
    }
  }

  if (!skipTrailingBarrier) {
    sharcCacheBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                      VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  }
}
void recordSharcResolve(VkCommandBuffer cmd) {
  recordSharcResolveImpl(cmd, false, false);
}
void destroyGiHalfPipeline() {
  if (g_giHalfSbtBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, g_giHalfSbtBuffer, nullptr);
    g_giHalfSbtBuffer = VK_NULL_HANDLE;
  }
  if (g_giHalfSbtMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_giHalfSbtMemory, nullptr);
    g_giHalfSbtMemory = VK_NULL_HANDLE;
  }
  if (g_giHalfPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_giHalfPipeline, nullptr);
    g_giHalfPipeline = VK_NULL_HANDLE;
  }
}
void ensureGiHalfPipeline() {
  if (g_giHalfPipeline != VK_NULL_HANDLE || g_giHalfPipelineFailed) {
    return;
  }

  if (!giHalfEnabled()) {
    return;
  }

  if (g_rayTracingPipelineLayout == VK_NULL_HANDLE ||
      g_handleSizeAligned == 0u) {
    return;
  }

  std::cerr
      << "[GI HALF] 开始创建半分辨率 GI 管线（驱动编译着色器，可能阻塞数秒）"
      << std::endl;

  try {
    auto giHalfRgen = loadSpv("shaders/rt_test_gi_half.rgen.spv");
    auto chit = loadSpv("shaders/rt_test.rchit.spv");
    auto miss = loadSpv("shaders/rt_test.rmiss.spv");
    auto ahit = loadSpv("shaders/rt_test.rahit.spv");
    auto translucentChit = loadSpv("shaders/rt_test_translucent.rchit.spv");
    auto translucentAhit = loadSpv("shaders/rt_test_translucent.rahit.spv");

    VkShaderModule mods[6]{};
    const char *entry = "main";
    VkShaderModuleCreateInfo mci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    auto makeModule = [&](const std::vector<uint8_t> &code,
                          VkShaderModule &out) {
      mci.codeSize = code.size();
      mci.pCode = reinterpret_cast<const uint32_t *>(code.data());
      check(vkCreateShaderModule(g_device, &mci, nullptr, &out),
            "Failed to create GI half shader module");
    };
    makeModule(giHalfRgen, mods[0]);
    makeModule(chit, mods[1]);
    makeModule(miss, mods[2]);
    makeModule(ahit, mods[3]);
    makeModule(translucentChit, mods[4]);
    makeModule(translucentAhit, mods[5]);

    VkPipelineShaderStageCreateInfo stages[6]{};
    const VkShaderStageFlagBits stageKinds[6] = {
        VK_SHADER_STAGE_RAYGEN_BIT_KHR,
        VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR,
        VK_SHADER_STAGE_MISS_BIT_KHR,
        VK_SHADER_STAGE_ANY_HIT_BIT_KHR,
        VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR,
        VK_SHADER_STAGE_ANY_HIT_BIT_KHR};
    for (uint32_t i = 0u; i < 6u; ++i) {
      stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[i].stage = stageKinds[i];
      stages[i].module = mods[i];
      stages[i].pName = entry;
    }

    VkRayTracingShaderGroupCreateInfoKHR groups[5]{};
    groups[0].sType =
        VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
    groups[0].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
    groups[0].generalShader = 0u;
    groups[0].closestHitShader = VK_SHADER_UNUSED_KHR;
    groups[0].anyHitShader = VK_SHADER_UNUSED_KHR;
    groups[0].intersectionShader = VK_SHADER_UNUSED_KHR;
    groups[1] = groups[0];
    groups[1].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
    groups[1].generalShader = VK_SHADER_UNUSED_KHR;
    groups[1].closestHitShader = 1u;
    groups[1].anyHitShader = 3u;
    groups[2] = groups[0];
    groups[2].generalShader = 2u;
    groups[3] = groups[1];
    groups[3].closestHitShader = 4u;
    groups[3].anyHitShader = 5u;
    groups[4] = groups[1];

    VkRayTracingPipelineCreateInfoKHR pci{
        VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR};
    pci.stageCount = 6u;
    pci.pStages = stages;
    pci.groupCount = 5u;
    pci.pGroups = groups;
    pci.maxPipelineRayRecursionDepth = 1u;
    pci.layout = g_rayTracingPipelineLayout;
    if (g_ommNativeEnabled) {
      pci.flags |= VK_PIPELINE_CREATE_RAY_TRACING_OPACITY_MICROMAP_BIT_EXT;
    }

    // 2026-11-02 P0（冷编分解）：同 sharc-update，只加计时不改参数。
    check(OrionCreateRayTracingPipelineTimed(
              "gi-half", 1u, &pci, getSharedPipelineCache(), &g_giHalfPipeline),
          "Failed to create GI half RT pipeline");

    for (uint32_t i = 0u; i < 6u; ++i) {
      vkDestroyShaderModule(g_device, mods[i], nullptr);
    }

    auto getHandles =
        reinterpret_cast<PFN_vkGetRayTracingShaderGroupHandlesKHR>(
            vkGetDeviceProcAddr(g_device,
                                "vkGetRayTracingShaderGroupHandlesKHR"));
    if (!getHandles) {
      throw std::runtime_error(
          "vkGetRayTracingShaderGroupHandlesKHR unavailable");
    }

    VkPhysicalDeviceRayTracingPipelinePropertiesKHR rtProps{};
    rtProps.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR;
    VkPhysicalDeviceProperties2 props2{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    props2.pNext = &rtProps;
    vkGetPhysicalDeviceProperties2(g_physicalDevice, &props2);

    const uint32_t hs = rtProps.shaderGroupHandleSize;
    const uint32_t ha = rtProps.shaderGroupHandleAlignment;
    const uint32_t ba = rtProps.shaderGroupBaseAlignment;
    const uint32_t handleAligned = ((hs + ha - 1u) / ha) * ha;
    const uint32_t raygenOffset = 0u;
    const uint32_t missOffset =
        ((raygenOffset + handleAligned + ba - 1u) / ba) * ba;
    const uint32_t hitOffset =
        ((missOffset + handleAligned + ba - 1u) / ba) * ba;
    const uint32_t sbtSize =
        ((hitOffset + SBT_HIT_RECORD_COUNT * handleAligned + ba - 1u) / ba) *
        ba;

    const uint32_t giRaygenGroup = 0u;
    const uint32_t giMissGroup = 2u;
    const uint32_t giOpaqueGroup = 1u;
    const uint32_t giAlphaGroup = 3u;
    const uint32_t giWaterGroup = 4u;
    const uint32_t giGroupCount = 5u;

    std::vector<uint8_t> handles((size_t)giGroupCount * hs, 0);
    check(getHandles(g_device, g_giHalfPipeline, 0u, giGroupCount,
                     handles.size(), handles.data()),
          "Failed to get GI half RT shader handles");

    std::vector<uint8_t> data((size_t)sbtSize, 0);
    std::memcpy(data.data() + raygenOffset, handles.data() + giRaygenGroup * hs,
                hs);
    std::memcpy(data.data() + missOffset, handles.data() + giMissGroup * hs,
                hs);
    const uint32_t recordGroups[SBT_HIT_RECORD_COUNT] = {
        giOpaqueGroup, giOpaqueGroup, giAlphaGroup, giWaterGroup,
        giOpaqueGroup};
    for (uint32_t record = 0u; record < SBT_HIT_RECORD_COUNT; ++record) {
      std::memcpy(data.data() + hitOffset + record * handleAligned,
                  handles.data() + recordGroups[record] * hs, hs);
    }

    createBuffer(g_device, g_physicalDevice, sbtSize,
                 VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                 g_giHalfSbtBuffer, g_giHalfSbtMemory, true);

    void *sbtMapped = nullptr;
    check(vkMapMemory(g_device, g_giHalfSbtMemory, 0u, sbtSize, 0u, &sbtMapped),
          "map GI half SBT failed");
    std::memcpy(sbtMapped, data.data(), sbtSize);
    vkUnmapMemory(g_device, g_giHalfSbtMemory);

    const uint64_t sbtAddress =
        getBufferDeviceAddress(g_device, g_giHalfSbtBuffer);
    g_giHalfRaygenRegion.deviceAddress = sbtAddress + raygenOffset;
    g_giHalfRaygenRegion.stride = handleAligned;
    g_giHalfRaygenRegion.size = handleAligned;
    g_giHalfMissRegion.deviceAddress = sbtAddress + missOffset;
    g_giHalfMissRegion.stride = handleAligned;
    g_giHalfMissRegion.size = handleAligned;
    g_giHalfHitRegion.deviceAddress = sbtAddress + hitOffset;
    g_giHalfHitRegion.stride = handleAligned;
    g_giHalfHitRegion.size = SBT_HIT_RECORD_COUNT * handleAligned;
    g_giHalfCallableRegion.deviceAddress = 0u;
    g_giHalfCallableRegion.stride = 0u;
    g_giHalfCallableRegion.size = 0u;

    std::cerr << "[GI HALF] 管线已创建（rt_test_gi_half.rgen.spv，"
                 "半分辨率 dispatch = (w+1)/2 × (h+1)/2）"
              << std::endl;

    // 2026-11-06：不在这帧同步 fwrite 64~256MB blob
    // （PIPELINE_CACHE_SEED_BUDGET_BYTES）。交给
    // maybePersistSharedPipelineCache 的 60 帧去抖 +
    // 大小去重（PipelineCache.cpp:726-758），把冷编结束那一帧 30~400ms
    // 的写盘尖峰摊掉。
    g_pipelineCachePersistCountdown = 60u;
  } catch (const std::exception &error) {
    std::cerr << "[GI HALF] 管线创建失败（本会话不再重试，GI 回到全分辨率）："
              << error.what() << std::endl;
    destroyGiHalfPipeline();
    g_giHalfPipelineFailed = true;
    g_giHalfPipeline = VK_NULL_HANDLE;
  }
}
void recordGiHalfPass(VkCommandBuffer cmd, uint32_t width, uint32_t height) {
  if (!giHalfEnabled()) {
    return;
  }
  if (g_giHalfImage == VK_NULL_HANDLE ||
      g_rayTracingPipelineLayout == VK_NULL_HANDLE ||
      g_rayTracingDescriptorSet == VK_NULL_HANDLE) {
    return;
  }

  ensureGiHalfPipeline();
  if (g_giHalfPipeline == VK_NULL_HANDLE) {
    return;
  }

  if (g_giHalfBoundView != g_giHalfView) {
    updateGiHalfRayDescriptor();
    g_giHalfBoundView = g_giHalfView;
  }

  clearGiHalfImageIfNeeded(cmd);

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                    g_giHalfPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                          g_rayTracingPipelineLayout, 0u, 1u,
                          &g_rayTracingDescriptorSet, 0u, nullptr);

  auto trace = getCmdTraceRays();
  if (!trace) {
    return;
  }

  const uint32_t halfWidth = std::max(1u, (width + 1u) / 2u);
  const uint32_t halfHeight = std::max(1u, (height + 1u) / 2u);
  trace(cmd, &g_giHalfRaygenRegion, &g_giHalfMissRegion, &g_giHalfHitRegion,
        &g_giHalfCallableRegion, halfWidth, halfHeight, 1u);

  VkImageMemoryBarrier giBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  giBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  giBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  giBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  giBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  giBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  giBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  giBarrier.image = g_giHalfImage;
  giBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  giBarrier.subresourceRange.baseMipLevel = 0u;
  giBarrier.subresourceRange.levelCount = 1u;
  giBarrier.subresourceRange.baseArrayLayer = 0u;
  giBarrier.subresourceRange.layerCount = 1u;

  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, 0u, 0u,
                       nullptr, 0u, nullptr, 1u, &giBarrier);
}

// =====================================================
// 2026-11-05 B：K1(主视线)/K2(传输) 两发拆分。
// K1 只做主光线求交，opaque 像素在切割点把 payload 落进 landing SSBO
// (binding 88, 5×vec4=80B) 后提前收束（输出尾按 !anyLandingStored 跳过）；
// K2 读回 landing 继续 GPU 传输段（输出尾按 ptLandingActive 执行）。
// 非 opaque 像素 K1 落 invalid 并照旧完整出图，K2 的 ptLandingLoad 失败跳过
// —— 两侧像素集互斥且由各自代码路径自行判定，不依赖 C++ 记账。
// 管线/SBT/SER 选择全部照抄 ensureGiHalfPipeline 前例。
// =====================================================
namespace {
VkDescriptorSet s_k1LandingBoundSet = VK_NULL_HANDLE;
void writeK1LandingDescriptor() {
  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE ||
      g_k1LandingBuffer == VK_NULL_HANDLE) {
    return;
  }

  VkDescriptorBufferInfo info{};
  info.buffer = g_k1LandingBuffer;
  info.offset = 0u;
  info.range = VK_WHOLE_SIZE;

  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = g_rayTracingDescriptorSet;
  write.dstBinding = 88;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  write.pBufferInfo = &info;

  vkUpdateDescriptorSets(g_device, 1u, &write, 0u, nullptr);
  s_k1LandingBoundSet = g_rayTracingDescriptorSet;
}
} // namespace
void destroyK1LandingBuffer() {
  if (g_k1LandingBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, g_k1LandingBuffer, nullptr);
    g_k1LandingBuffer = VK_NULL_HANDLE;
  }
  if (g_k1LandingMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_k1LandingMemory, nullptr);
    g_k1LandingMemory = VK_NULL_HANDLE;
  }
  g_k1LandingWidth = 0u;
  g_k1LandingHeight = 0u;
  g_k1LandingSlots = 0u;
  s_k1LandingBoundSet = VK_NULL_HANDLE;
}
void ensureK1LandingBuffer(uint32_t width, uint32_t height, uint32_t slots) {
  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE || width == 0u ||
      height == 0u || slots == 0u) {
    return;
  }
  if (g_k1LandingBuffer != VK_NULL_HANDLE && g_k1LandingWidth == width &&
      g_k1LandingHeight == height && g_k1LandingSlots == slots) {
    return;
  }

  // 老缓冲可能还有在飞引用
  FGDeviceWaitIdle(g_device);
  destroyK1LandingBuffer();

  const VkDeviceSize bytes = (VkDeviceSize)width * height * slots * 64ull;
  createBuffer(g_device, g_physicalDevice, bytes,
               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_k1LandingBuffer,
               g_k1LandingMemory, false);
  if (g_k1LandingBuffer == VK_NULL_HANDLE) {
    std::cerr << "[K1/K2] landing 缓冲创建失败（" << bytes << " 字节）"
              << std::endl;
    return;
  }
  g_k1LandingWidth = width;
  g_k1LandingHeight = height;
  g_k1LandingSlots = slots;

  writeK1LandingDescriptor();
  std::cerr << "[K1/K2] landing 缓冲就绪 " << width << "x" << height << " x"
            << slots << "spp (" << bytes << " 字节, binding 88)" << std::endl;
}

namespace {
VkDescriptorSet s_glassHandoffBoundSet = VK_NULL_HANDLE;
void writeGlassHandoffDescriptor() {
  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE ||
      g_glassHandoffBuffer == VK_NULL_HANDLE) {
    return;
  }

  VkDescriptorBufferInfo info{};
  info.buffer = g_glassHandoffBuffer;
  info.offset = 0u;
  info.range = VK_WHOLE_SIZE;

  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = g_rayTracingDescriptorSet;
  write.dstBinding = 110;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  write.pBufferInfo = &info;

  vkUpdateDescriptorSets(g_device, 1u, &write, 0u, nullptr);
  s_glassHandoffBoundSet = g_rayTracingDescriptorSet;
}
} // namespace
void destroyGlassHandoffBuffer() {
  if (g_glassHandoffBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, g_glassHandoffBuffer, nullptr);
    g_glassHandoffBuffer = VK_NULL_HANDLE;
  }
  if (g_glassHandoffMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_glassHandoffMemory, nullptr);
    g_glassHandoffMemory = VK_NULL_HANDLE;
  }
  g_glassHandoffWidth = 0u;
  g_glassHandoffHeight = 0u;
  g_glassHandoffSlots = 0u;
  s_glassHandoffBoundSet = VK_NULL_HANDLE;
}
void ensureGlassHandoffBuffer(uint32_t width, uint32_t height, uint32_t slots) {
  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE || width == 0u ||
      height == 0u || slots == 0u) {
    return;
  }
  if (g_glassHandoffBuffer != VK_NULL_HANDLE && g_glassHandoffWidth == width &&
      g_glassHandoffHeight == height && g_glassHandoffSlots == slots) {
    return;
  }

  FGDeviceWaitIdle(g_device);
  destroyGlassHandoffBuffer();

  const VkDeviceSize bytes = (VkDeviceSize)width * height * slots * 64ull;
  createBuffer(g_device, g_physicalDevice, bytes,
               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_glassHandoffBuffer,
               g_glassHandoffMemory, false);
  if (g_glassHandoffBuffer == VK_NULL_HANDLE) {
    std::cerr << "[K1/K2] glassHandoff 缓冲创建失败（" << bytes << " 字节）"
              << std::endl;
    return;
  }
  g_glassHandoffWidth = width;
  g_glassHandoffHeight = height;
  g_glassHandoffSlots = slots;

  writeGlassHandoffDescriptor();
  std::cerr << "[K1/K2] glassHandoff 缓冲就绪 " << width << "x" << height
            << " x" << slots << "spp (" << bytes << " 字节, binding 110)"
            << std::endl;
}

// ============================================================================
// P2（2026-11-17）：K2 三腿材质结果中转 buffer（binding 94）。
//
// 仅 ORION_MAT_REUSE_LEGS=1 时分配；关闭时 g_matReuseBuffer 保持空，着色器走原
// resolveHitMaterial 路径、不访问本槽位（与 binding 88/89 同一套"共享 layout
// 声明、未绑定时不被引用"的约定）。记录 64 B（4×uvec4，整条 resolve 后 payload
// 材质快照，浮点按位序存），下标与 landing 记录同式：pixelLinear * slots + s。
// 生命周期照 landing 缓冲：分辨率 / spp 变化整张重建；描述符集被环形机制重建后
// 随动重写。
// ============================================================================
namespace {
VkDescriptorSet s_matReuseBoundSet = VK_NULL_HANDLE;
void writeMatReuseDescriptor() {
  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE ||
      g_matReuseBuffer == VK_NULL_HANDLE) {
    return;
  }

  VkDescriptorBufferInfo info{};
  info.buffer = g_matReuseBuffer;
  info.offset = 0u;
  info.range = VK_WHOLE_SIZE;

  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = g_rayTracingDescriptorSet;
  write.dstBinding = 94;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  write.pBufferInfo = &info;

  vkUpdateDescriptorSets(g_device, 1u, &write, 0u, nullptr);
  s_matReuseBoundSet = g_rayTracingDescriptorSet;
}
} // namespace
void destroyMatReuseBuffer() {
  if (g_matReuseBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, g_matReuseBuffer, nullptr);
    g_matReuseBuffer = VK_NULL_HANDLE;
  }
  if (g_matReuseMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_matReuseMemory, nullptr);
    g_matReuseMemory = VK_NULL_HANDLE;
  }
  g_matReuseWidth = 0u;
  g_matReuseHeight = 0u;
  g_matReuseSlots = 0u;
  s_matReuseBoundSet = VK_NULL_HANDLE;
}
void ensureMatReuseBuffer(uint32_t width, uint32_t height, uint32_t slots) {
  // 仅"复用开关打开"且"④ 三腿 / ⑤ 四腿模式"才分配。③ 两腿模式没有 SUN(A)
  // 生产者腿，中转记录无人写；此模式下不分配、着色器走原路径（与 UBO lane0
  // 的有效闸门同口径）。⑤ 四腿模式生产者 = SUNA。
  if (!matReuseLegsEnabled() ||
      !(k2FourSplitEnabled() || k2ThreeSplitEnabled())) {
    if (g_matReuseBuffer != VK_NULL_HANDLE) {
      FGDeviceWaitIdle(g_device);
      destroyMatReuseBuffer();
    }
    return;
  }

  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE || width == 0u ||
      height == 0u || slots == 0u) {
    return;
  }
  if (g_matReuseBuffer != VK_NULL_HANDLE && g_matReuseWidth == width &&
      g_matReuseHeight == height && g_matReuseSlots == slots) {
    // 描述符集可能被环形机制重建过，binding 94 需要随动。
    if (s_matReuseBoundSet != g_rayTracingDescriptorSet) {
      writeMatReuseDescriptor();
    }
    return;
  }

  // 老缓冲可能还有在飞引用
  FGDeviceWaitIdle(g_device);
  destroyMatReuseBuffer();

  const VkDeviceSize bytes = (VkDeviceSize)width * height * slots * 32ull;
  createBuffer(g_device, g_physicalDevice, bytes,
               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_matReuseBuffer,
               g_matReuseMemory, false);
  if (g_matReuseBuffer == VK_NULL_HANDLE) {
    std::cerr << "[P2 复用] 中转缓冲创建失败（" << bytes << " 字节）"
              << std::endl;
    return;
  }
  g_matReuseWidth = width;
  g_matReuseHeight = height;
  g_matReuseSlots = slots;

  writeMatReuseDescriptor();
  std::cerr << "[P2 复用] 中转缓冲就绪 " << width << "x" << height << " x"
            << slots << "spp (" << bytes << " 字节, binding 94)" << std::endl;
}
// ============================================================================
// 本地光 NEE 可见性跨腿缓存（binding 95）
//
// 目的：同一帧里 K1 / K2LOC / K2I 三条腿会对**同一个接收点、同一个选中光样本**
// 各打一条同样的硬件可见性射线（局 F 实测这条链合计 1.57 ms）。这里把射线的返回
// 透射率按 (pixel, 本 invocation 内第几次 NEE 调用) 存下来，后续腿命中即复用。
//
// 安全边界：记录里带 64 位键（receiverOrigin / selectedSample /
// targetVoxelEntryDistance / cullMask
// 的位哈希）和本帧标记，**只有两者都逐位相同
// 才复用**；不同就自己打射线并把结果写回。所以键不匹配只损失收益，不会算错；
// 键相同时是同一条线段、同一帧静态 TLAS，遍历结果必然相同。
//
// 记录 32 B（8×uint32）：[0]keyLo [1]keyHi [2..4]transmittance.xyz 位
// [5]frameTag [6]callIndex(诊断) [7]保留。下标 = pixelLinear * 4 + callIndex。
// 仅 ORION_LOCAL_NEE_CACHE=1 时分配；关闭时保持空，着色器闸门关着不访问本槽位。
// ============================================================================
namespace {
VkDescriptorSet s_neeVisCacheBoundSet = VK_NULL_HANDLE;
void writeNeeVisCacheDescriptor() {
  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE ||
      g_neeVisCacheBuffer == VK_NULL_HANDLE) {
    return;
  }

  VkDescriptorBufferInfo info{};
  info.buffer = g_neeVisCacheBuffer;
  info.offset = 0u;
  info.range = VK_WHOLE_SIZE;

  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = g_rayTracingDescriptorSet;
  write.dstBinding = 95;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  write.pBufferInfo = &info;

  vkUpdateDescriptorSets(g_device, 1u, &write, 0u, nullptr);
  s_neeVisCacheBoundSet = g_rayTracingDescriptorSet;
}
} // namespace

void destroyNeeVisCacheBuffer() {
  if (g_neeVisCacheBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, g_neeVisCacheBuffer, nullptr);
    g_neeVisCacheBuffer = VK_NULL_HANDLE;
  }
  if (g_neeVisCacheMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_neeVisCacheMemory, nullptr);
    g_neeVisCacheMemory = VK_NULL_HANDLE;
  }
  g_neeVisCacheWidth = 0u;
  g_neeVisCacheHeight = 0u;
  s_neeVisCacheBoundSet = VK_NULL_HANDLE;
}

void ensureNeeVisCacheBuffer(uint32_t width, uint32_t height) {
  if (!localNeeVisCacheEnabled()) {
    if (g_neeVisCacheBuffer != VK_NULL_HANDLE) {
      FGDeviceWaitIdle(g_device);
      destroyNeeVisCacheBuffer();
    }
    return;
  }

  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE || width == 0u ||
      height == 0u) {
    return;
  }
  if (g_neeVisCacheBuffer != VK_NULL_HANDLE && g_neeVisCacheWidth == width &&
      g_neeVisCacheHeight == height) {
    if (s_neeVisCacheBoundSet != g_rayTracingDescriptorSet) {
      writeNeeVisCacheDescriptor();
    }
    return;
  }

  FGDeviceWaitIdle(g_device);
  destroyNeeVisCacheBuffer();

  // 每像素 4 个槽位（最多覆盖"主命中 + 2
  // 次弹射"这条链；超出即退回自己打射线）。
  const VkDeviceSize bytes = (VkDeviceSize)width * height * 4ull * 32ull;
  createBuffer(g_device, g_physicalDevice, bytes,
               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_neeVisCacheBuffer,
               g_neeVisCacheMemory, false);
  if (g_neeVisCacheBuffer == VK_NULL_HANDLE) {
    RTLog("[本地NEE缓存] 缓冲创建失败（" + std::to_string(bytes) + " 字节）");
    return;
  }
  g_neeVisCacheWidth = width;
  g_neeVisCacheHeight = height;

  writeNeeVisCacheDescriptor();
  RTLog("[本地NEE缓存] 就绪 " + std::to_string(width) + "x" +
        std::to_string(height) + " x4 槽 (" + std::to_string(bytes) +
        " 字节, binding 95)");
}

// ============================================================================
// 2026-11-24: K2-I 稀疏活跃像素紧凑间接调度资源（binding 92 / 100）
// ============================================================================
namespace {
VkDescriptorSet s_k2iCompactBoundSet = VK_NULL_HANDLE;
// Two banks after the six compact coordinate lists. Each cell contains
// a key, count, energy, directional moments and peak energy. See
// rgen_path_guiding.
constexpr VkDeviceSize kGuideBankBytes = 16384ull * 8ull * sizeof(uint32_t);
bool s_guideValid = false;
bool s_guidePerformance = false;
uint32_t s_guideFrame = 0;

void preparePathGuide(VkCommandBuffer cmd) {
  const auto frame = g_cameraUboHost.frameCount;
  if (g_cameraUboHost.rtSampleParams[2] < 1.0f || !g_k2iCompactBuffer) {
    s_guideValid = false;
    return;
  }
  const VkDeviceSize base =
      6ull * sizeof(CompactSlotHeaderHost) +
      6ull * g_k2iCompactCapacityPixels * sizeof(uint32_t);
  // V4 stores the second moment in word 7 and uses a lower count cap.
  // Never interpret a V3 history as a low-variance V4 estimate.
  const bool performance = g_cameraUboHost.rtSampleParams[2] == 3.0f;
  const bool reset = !s_guideValid || frame != s_guideFrame + 1u ||
                     g_cameraUboHost.historyValid == 0u ||
                     performance != s_guidePerformance;
  s_guidePerformance = performance;
  s_guideFrame = frame;
  s_guideValid = true;

  VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
  barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex =
      VK_QUEUE_FAMILY_IGNORED;
  barrier.buffer = g_k2iCompactBuffer;
  barrier.offset = base;
  barrier.size = 2 * kGuideBankBytes;
  barrier.srcAccessMask =
      VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask =
      VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
  constexpr auto rt = VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
  vkCmdPipelineBarrier(cmd, rt | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       rt | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1,
                       &barrier, 0, nullptr);
  vkCmdFillBuffer(cmd, barrier.buffer,
                  base + (reset ? 0 : (frame & 1u) * kGuideBankBytes),
                  reset ? 2 * kGuideBankBytes : kGuideBankBytes, 0u);
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask =
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, rt, 0, 0, nullptr,
                       1, &barrier, 0, nullptr);
}

bool s_k2iComposePipelineFailed = false;
VkPipeline s_lodDirectCapture = VK_NULL_HANDLE;
bool s_lodDirectCaptureFailed = false;
VkPipeline s_glassOpticsPipeline = VK_NULL_HANDLE;
bool s_glassOpticsFailed = false;
constexpr bool kGlassOpticsIndirectOpt = true;
VkBuffer s_glassOpticsIndirectBuffer = VK_NULL_HANDLE;
VkDeviceMemory s_glassOpticsIndirectMemory = VK_NULL_HANDLE;
bool s_glassOpticsIndirectInited = false;

// 2026-12-16 Batch 6: Zero-stall async sky/glassWater/sunlit visibility
// readback ring (4 slots x 192B CompactSlotHeaderHost[6], HOST_VISIBLE |
// HOST_COHERENT, permanently mapped).
constexpr bool kAUTO_INVISIBLE_SKY_LOD_CLOUD_CULL = true;
constexpr uint32_t VIS_READBACK_SLOTS = 4u;
constexpr VkDeviceSize VIS_READBACK_HDR_BYTES =
    6ull * 32ull; // 6 x CompactSlotHeaderHost (192B)
constexpr VkDeviceSize VIS_READBACK_SLOT_BYTES =
    VIS_READBACK_HDR_BYTES +
    112ull; // +16B sunBIn +16B voxGi +32B sunBFb +16B neeIn +32B neeFb
VkBuffer s_visReadbackBuffer = VK_NULL_HANDLE;
VkDeviceMemory s_visReadbackMemory = VK_NULL_HANDLE;
void *s_visReadbackMapped = nullptr;
uint64_t s_visReadbackSlotFrame[VIS_READBACK_SLOTS] = {0u, 0u, 0u, 0u};
uint32_t s_visNoSkyStreak = 0u;
uint32_t s_visNoSkyNoSunStreak = 0u;
uint32_t s_visNoWaterStreak = 0u;
bool s_visCamPrevValid = false;
float s_visPrevCamPos[3] = {0.0f, 0.0f, 0.0f};
float s_visPrevCamFwd[3] = {0.0f, 0.0f, -1.0f};
float s_visPrevDimension = -1.0f;
bool s_visPrevCloudEnabled = true;
} // namespace

void updateSceneVisibilityCullBeforeFrame() {
  g_sceneSkipLodThisFrame = false;
  g_sceneSkipCloudScreenThisFrame = false;
  g_sceneSkipCloudPrepassThisFrame = false;
  g_sceneSkipWaterThisFrame = false;

  if (!kAUTO_INVISIBLE_SKY_LOD_CLOUD_CULL || s_visReadbackMapped == nullptr ||
      !k2DirectIndirectSplitEnabled()) {
    s_visNoSkyStreak = 0u;
    s_visNoSkyNoSunStreak = 0u;
    s_visNoWaterStreak = 0u;
    s_visCamPrevValid = false;
    return;
  }

  const float cx = g_cameraUboHost.viewInverse[12];
  const float cy = g_cameraUboHost.viewInverse[13];
  const float cz = g_cameraUboHost.viewInverse[14];
  float fx = -g_cameraUboHost.viewInverse[8];
  float fy = -g_cameraUboHost.viewInverse[9];
  float fz = -g_cameraUboHost.viewInverse[10];
  const float flen = std::sqrt(fx * fx + fy * fy + fz * fz);
  if (flen > 1.0e-5f) {
    fx /= flen;
    fy /= flen;
    fz /= flen;
  }
  const float curDim = g_cameraUboHost.weatherParams[2];
  const bool curCloudEnabled = g_cloudEnabled.load(std::memory_order_relaxed);

  bool wakeup = false;
  if (!s_visCamPrevValid || std::fabs(curDim - s_visPrevDimension) > 0.25f ||
      curCloudEnabled != s_visPrevCloudEnabled || g_perfL10FrameSerial < 16u) {
    wakeup = true;
  } else {
    const float dx = cx - s_visPrevCamPos[0];
    const float dy = cy - s_visPrevCamPos[1];
    const float dz = cz - s_visPrevCamPos[2];
    const float moveSq = dx * dx + dy * dy + dz * dz;
    const float fwdDot = fx * s_visPrevCamFwd[0] + fy * s_visPrevCamFwd[1] +
                         fz * s_visPrevCamFwd[2];
    // Instant wake-up on fast movement (>0.35m) or rotation (>~2.5 deg) so
    // turning toward a window/door never flashes 1 frame without LOD or clouds.
    if (moveSq > (0.35f * 0.35f) || fwdDot < 0.9990f) {
      wakeup = true;
    }
  }

  s_visPrevCamPos[0] = cx;
  s_visPrevCamPos[1] = cy;
  s_visPrevCamPos[2] = cz;
  s_visPrevCamFwd[0] = fx;
  s_visPrevCamFwd[1] = fy;
  s_visPrevCamFwd[2] = fz;
  s_visPrevDimension = curDim;
  s_visPrevCloudEnabled = curCloudEnabled;
  s_visCamPrevValid = true;

  // Zero-cost async compact slot telemetry (reads already-completed 3-frame-old
  // slot).
  if (g_perfL10FrameSerial >= 16u && (g_perfL10FrameSerial % 180u) == 0u) {
    const uint64_t diagFrame = g_perfL10FrameSerial - 3u;
    const uint32_t diagSlot =
        static_cast<uint32_t>(diagFrame & (VIS_READBACK_SLOTS - 1u));
    if (s_visReadbackSlotFrame[diagSlot] == diagFrame) {
      const uint8_t *basePtr =
          static_cast<const uint8_t *>(s_visReadbackMapped) +
          static_cast<size_t>(diagSlot) *
              static_cast<size_t>(VIS_READBACK_SLOT_BYTES);
      const auto *dHdrs =
          reinterpret_cast<const CompactSlotHeaderHost *>(basePtr);
      const auto *sunBInHdr =
          reinterpret_cast<const uint32_t *>(basePtr + VIS_READBACK_HDR_BYTES);
      const auto *voxGiHdr = reinterpret_cast<const uint32_t *>(
          basePtr + VIS_READBACK_HDR_BYTES + 16u);
      const auto *sunBFbHdr = reinterpret_cast<const CompactSlotHeaderHost *>(
          basePtr + VIS_READBACK_HDR_BYTES + 32u);
      const auto *neeInHdr = reinterpret_cast<const uint32_t *>(
          basePtr + VIS_READBACK_HDR_BYTES + 64u);
      const auto *neeFbHdr = reinterpret_cast<const CompactSlotHeaderHost *>(
          basePtr + VIS_READBACK_HDR_BYTES + 80u);
      const uint32_t sunBInCnt =
          kK2_SUNB_INLINE_COMPUTE_OPT ? sunBInHdr[3] : dHdrs[1].activeCount;
      const uint32_t sunBFbCnt =
          kK2_SUNB_INLINE_COMPUTE_OPT ? sunBFbHdr->activeCount : 0u;
      const uint32_t neeInCnt =
          kK2_LOC_NEE_INLINE_COMPUTE_OPT ? neeInHdr[3] : dHdrs[2].activeCount;
      const uint32_t neeFbCnt =
          kK2_LOC_NEE_INLINE_COMPUTE_OPT ? neeFbHdr->activeCount : 0u;
      std::ostringstream sl;
      sl << "[PERF SLOTS] frame=" << diagFrame
         << " water=" << dHdrs[0].activeCount << " sunB=" << sunBInCnt
         << " sunBFb=" << sunBFbCnt << " nee=" << neeInCnt
         << " neeFb=" << neeFbCnt << " glossy=" << dHdrs[3].activeCount
         << " glWSun=" << dHdrs[5].pad1 << " glLvl0=" << dHdrs[2].pad0
         << " k2i=" << dHdrs[4].activeCount << " voxGi=" << voxGiHdr[3]
         << " sharc=" << dHdrs[5].activeCount << " sky=" << dHdrs[3].pad0
         << " gw=" << dHdrs[3].pad1;
      RTLog(sl.str());
    }
  }

  if (wakeup) {
    s_visNoSkyStreak = 0u;
    s_visNoSkyNoSunStreak = 0u;
    s_visNoWaterStreak = 0u;
    return;
  }

  // Read 3-frames-old async slot (guaranteed completed on GPU, zero CPU stall).
  const uint64_t targetFrame = g_perfL10FrameSerial - 3u;
  const uint32_t slot =
      static_cast<uint32_t>(targetFrame & (VIS_READBACK_SLOTS - 1u));
  if (s_visReadbackSlotFrame[slot] != targetFrame) {
    s_visNoSkyStreak = 0u;
    s_visNoSkyNoSunStreak = 0u;
    s_visNoWaterStreak = 0u;
    return;
  }

  const auto *hdrs = reinterpret_cast<const CompactSlotHeaderHost *>(
      static_cast<const uint8_t *>(s_visReadbackMapped) +
      static_cast<size_t>(slot) * static_cast<size_t>(VIS_READBACK_SLOT_BYTES));
  // 2026-12-16 Batch 7: Collision-free slots (headers[1].pad0 &
  // headers[4].pad0/1 belong to aperture_scan.glsl).
  const uint32_t skyMissCount = hdrs[3].pad0;
  const uint32_t glassWaterCount = hdrs[3].pad1;
  const uint32_t sunlitCount = hdrs[5].pad0;

  // 2026-12-16 Batch 6:
  // - LOD raster / neural LOD are only sampled on primary sky misses (including
  //   glass-to-sky refraction, which leaves ptLandingRecords.a.x <= 0.5 and
  //   increments skyMissCount). Thus skyMissCount == 0u alone safely gates LOD
  //   and screen-space clouds (below cloud altitude), even inside enclosed
  //   stained-glass halls!
  // - Cloud prepass (shadow map + reflection dome) stays strictly conservative:
  //   requires skyMissCount == 0 && glassWaterCount == 0 && sunlitCount == 0.
  if (skyMissCount == 0u) {
    if (s_visNoSkyStreak < 64u)
      ++s_visNoSkyStreak;
    if (glassWaterCount == 0u && sunlitCount == 0u) {
      if (s_visNoSkyNoSunStreak < 64u)
        ++s_visNoSkyNoSunStreak;
    } else {
      s_visNoSkyNoSunStreak = 0u;
    }
  } else {
    s_visNoSkyStreak = 0u;
    s_visNoSkyNoSunStreak = 0u;
  }

  if (glassWaterCount == 0u && g_cameraUboHost.cameraInWater == 0u &&
      g_cameraUboHost.playerInWater <= 0.5f) {
    if (s_visNoWaterStreak < 64u)
      ++s_visNoWaterStreak;
  } else {
    s_visNoWaterStreak = 0u;
  }

  if (s_visNoSkyStreak >= 2u) {
    g_sceneSkipLodThisFrame = true;
    if (glassWaterCount == 0u || cy < 160.0f) {
      g_sceneSkipCloudScreenThisFrame = true;
    }
  }
  if (s_visNoSkyNoSunStreak >= 2u) {
    g_sceneSkipCloudPrepassThisFrame = true;
  }
  if (s_visNoWaterStreak >= 2u) {
    g_sceneSkipWaterThisFrame = true;
  }
}

namespace {
void writeK2iCompactDescriptors() {
  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE ||
      g_k2GiTraceView == VK_NULL_HANDLE ||
      g_k2iCompactBuffer == VK_NULL_HANDLE) {
    return;
  }

  VkDescriptorImageInfo imgInfo{};
  imgInfo.imageView = g_k2GiTraceView;
  imgInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

  VkDescriptorBufferInfo bufInfo{};
  bufInfo.buffer = g_k2iCompactBuffer;
  bufInfo.offset = 0u;
  bufInfo.range = VK_WHOLE_SIZE;

  VkWriteDescriptorSet writes[2]{};
  writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  writes[0].dstSet = g_rayTracingDescriptorSet;
  writes[0].dstBinding = 92u;
  writes[0].descriptorCount = 1u;
  writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  writes[0].pImageInfo = &imgInfo;

  writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  writes[1].dstSet = g_rayTracingDescriptorSet;
  writes[1].dstBinding = 100u;
  writes[1].descriptorCount = 1u;
  writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  writes[1].pBufferInfo = &bufInfo;

  vkUpdateDescriptorSets(g_device, 2u, writes, 0u, nullptr);
  s_k2iCompactBoundSet = g_rayTracingDescriptorSet;
}
} // namespace

void destroyK2iCompactResources() {
  if (g_k2iCompactPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2iCompactPipeline, nullptr);
    g_k2iCompactPipeline = VK_NULL_HANDLE;
  }
  if (g_k2locCompactPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2locCompactPipeline, nullptr);
    g_k2locCompactPipeline = VK_NULL_HANDLE;
  }
  if (g_k1GlassCompactPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k1GlassCompactPipeline, nullptr);
    g_k1GlassCompactPipeline = VK_NULL_HANDLE;
  }
  if (g_sharcCompactPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_sharcCompactPipeline, nullptr);
    g_sharcCompactPipeline = VK_NULL_HANDLE;
  }
  if (g_k2MegaCompactPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2MegaCompactPipeline, nullptr);
    g_k2MegaCompactPipeline = VK_NULL_HANDLE;
  }
  if (s_k2iVoxelSharcPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, s_k2iVoxelSharcPipeline, nullptr);
    s_k2iVoxelSharcPipeline = VK_NULL_HANDLE;
  }
  s_k2iVoxelSharcPipelineFailed = false;
  if (s_voxelSharcCompactBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, s_voxelSharcCompactBuffer, nullptr);
    s_voxelSharcCompactBuffer = VK_NULL_HANDLE;
  }
  if (s_voxelSharcCompactMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, s_voxelSharcCompactMemory, nullptr);
    s_voxelSharcCompactMemory = VK_NULL_HANDLE;
  }
  s_voxelSharcCompactAddress = 0ull;
  s_voxelSharcCompactCapacity = 0u;
  if (s_k2iStgiResolvePipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, s_k2iStgiResolvePipeline, nullptr);
    s_k2iStgiResolvePipeline = VK_NULL_HANDLE;
  }
  s_k2iStgiResolvePipelineFailed = false;
  for (uint32_t i = 0u; i < 2u; ++i) {
    if (s_stgiMetaBuffers[i] != VK_NULL_HANDLE) {
      vkDestroyBuffer(g_device, s_stgiMetaBuffers[i], nullptr);
      s_stgiMetaBuffers[i] = VK_NULL_HANDLE;
    }
    if (s_stgiMetaMemories[i] != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, s_stgiMetaMemories[i], nullptr);
      s_stgiMetaMemories[i] = VK_NULL_HANDLE;
    }
    s_stgiMetaAddresses[i] = 0ull;
  }
  s_stgiMetaCapacity = 0u;
  s_stgiMetaNeedsClear = true;
  destroyRestirPtResourcesImpl();
  if (s_k2sunBInlinePipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, s_k2sunBInlinePipeline, nullptr);
    s_k2sunBInlinePipeline = VK_NULL_HANDLE;
  }
  s_k2sunBInlinePipelineFailed = false;
  if (s_sunBInputBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, s_sunBInputBuffer, nullptr);
    s_sunBInputBuffer = VK_NULL_HANDLE;
  }
  if (s_sunBInputMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, s_sunBInputMemory, nullptr);
    s_sunBInputMemory = VK_NULL_HANDLE;
  }
  s_sunBInputAddress = 0ull;
  s_sunBInputCapacity = 0u;
  if (s_k2locNeeInlinePipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, s_k2locNeeInlinePipeline, nullptr);
    s_k2locNeeInlinePipeline = VK_NULL_HANDLE;
  }
  s_k2locNeeInlinePipelineFailed = false;
  if (s_neeInputBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, s_neeInputBuffer, nullptr);
    s_neeInputBuffer = VK_NULL_HANDLE;
  }
  if (s_neeInputMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, s_neeInputMemory, nullptr);
    s_neeInputMemory = VK_NULL_HANDLE;
  }
  s_neeInputAddress = 0ull;
  s_neeInputCapacity = 0u;
  if (g_k2MatResolvePipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2MatResolvePipeline, nullptr);
    g_k2MatResolvePipeline = VK_NULL_HANDLE;
  }
  if (s_k2iCompactPipelineLayout != VK_NULL_HANDLE) {
    vkDestroyPipelineLayout(g_device, s_k2iCompactPipelineLayout, nullptr);
    s_k2iCompactPipelineLayout = VK_NULL_HANDLE;
  }
  if (s_k2MegaCompactPipelineLayout != VK_NULL_HANDLE) {
    vkDestroyPipelineLayout(g_device, s_k2MegaCompactPipelineLayout, nullptr);
    s_k2MegaCompactPipelineLayout = VK_NULL_HANDLE;
  }
  if (s_megaTerrainHeightPool != VK_NULL_HANDLE) {
    vkDestroyDescriptorPool(g_device, s_megaTerrainHeightPool, nullptr);
    s_megaTerrainHeightPool = VK_NULL_HANDLE;
    s_megaTerrainHeightSet = VK_NULL_HANDLE;
  }
  if (s_megaTerrainHeightSetLayout != VK_NULL_HANDLE) {
    vkDestroyDescriptorSetLayout(g_device, s_megaTerrainHeightSetLayout,
                                 nullptr);
    s_megaTerrainHeightSetLayout = VK_NULL_HANDLE;
  }
  s_megaTerrainHeightBoundView = VK_NULL_HANDLE;
  s_megaTerrainHeightBoundSampler = VK_NULL_HANDLE;
  if (s_visReadbackMapped != nullptr && s_visReadbackMemory != VK_NULL_HANDLE) {
    vkUnmapMemory(g_device, s_visReadbackMemory);
    s_visReadbackMapped = nullptr;
  }
  if (s_visReadbackBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, s_visReadbackBuffer, nullptr);
    s_visReadbackBuffer = VK_NULL_HANDLE;
  }
  if (s_visReadbackMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, s_visReadbackMemory, nullptr);
    s_visReadbackMemory = VK_NULL_HANDLE;
  }
  for (uint32_t i = 0u; i < VIS_READBACK_SLOTS; ++i)
    s_visReadbackSlotFrame[i] = 0u;
  s_visNoSkyStreak = 0u;
  s_visNoSkyNoSunStreak = 0u;
  s_visCamPrevValid = false;
  if (s_glassOpticsIndirectBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, s_glassOpticsIndirectBuffer, nullptr);
    s_glassOpticsIndirectBuffer = VK_NULL_HANDLE;
  }
  if (s_glassOpticsIndirectMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, s_glassOpticsIndirectMemory, nullptr);
    s_glassOpticsIndirectMemory = VK_NULL_HANDLE;
  }
  s_glassOpticsIndirectInited = false;
  if (g_k2iCompactBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, g_k2iCompactBuffer, nullptr);
    g_k2iCompactBuffer = VK_NULL_HANDLE;
  }
  if (g_k2iCompactMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_k2iCompactMemory, nullptr);
    g_k2iCompactMemory = VK_NULL_HANDLE;
  }
  g_k2iCompactBufferAddress = 0u;
  g_k2iCompactCapacityPixels = 0u;
  if (g_k2GiTraceImage != VK_NULL_HANDLE) {
    destroyHistoryImage(g_k2GiTraceImage, g_k2GiTraceMemory, g_k2GiTraceView,
                        g_k2GiTraceLayout);
  }
  g_k2GiTraceWidth = 0u;
  g_k2GiTraceHeight = 0u;
  s_k2iCompactBoundSet = VK_NULL_HANDLE;
  g_k2iCompactPipelineFailed = false;
  g_k2locCompactPipelineFailed = false;
  g_k1GlassCompactPipelineFailed = false;
  g_sharcCompactPipelineFailed = false;
  g_k2MegaCompactPipelineFailed = false;
  g_k2MatResolvePipelineFailed = false;
}

void ensureK2iCompactResources(uint32_t width, uint32_t height) {
  if (!k2DirectIndirectSplitEnabled() || g_device == VK_NULL_HANDLE ||
      g_rayTracingDescriptorSet == VK_NULL_HANDLE ||
      g_rayTracingDescriptorSetLayout == VK_NULL_HANDLE || width == 0u ||
      height == 0u) {
    return;
  }

  const uint32_t pixels = width * height;
  const bool imageMatches = g_k2GiTraceImage != VK_NULL_HANDLE &&
                            g_k2GiTraceWidth == width &&
                            g_k2GiTraceHeight == height;
  const bool bufferMatches = g_k2iCompactBuffer != VK_NULL_HANDLE &&
                             g_k2iCompactCapacityPixels >= pixels &&
                             g_k2iCompactBufferAddress != 0u;

  bool compactWaitedIdle = false;
  if (!imageMatches || !bufferMatches) {
    FGDeviceWaitIdle(g_device);
    compactWaitedIdle = true;
    if (!imageMatches) {
      if (g_k2GiTraceImage != VK_NULL_HANDLE) {
        destroyHistoryImage(g_k2GiTraceImage, g_k2GiTraceMemory,
                            g_k2GiTraceView, g_k2GiTraceLayout);
      }
      createRRGuideImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT,
                         g_k2GiTraceImage, g_k2GiTraceMemory, g_k2GiTraceView,
                         g_k2GiTraceLayout);
      g_k2GiTraceWidth = width;
      g_k2GiTraceHeight = height;
      s_k2iCompactBoundSet = VK_NULL_HANDLE;
    }
    if (!bufferMatches) {
      if (g_k2iCompactBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(g_device, g_k2iCompactBuffer, nullptr);
        g_k2iCompactBuffer = VK_NULL_HANDLE;
      }
      if (g_k2iCompactMemory != VK_NULL_HANDLE) {
        vkFreeMemory(g_device, g_k2iCompactMemory, nullptr);
        g_k2iCompactMemory = VK_NULL_HANDLE;
      }
      g_k2iCompactBufferAddress = 0u;
      g_k2iCompactCapacityPixels = 0u;
      const VkDeviceSize bytes =
          6ull * sizeof(CompactSlotHeaderHost) +
          6ull * static_cast<VkDeviceSize>(pixels) * 4ull + 2 * kGuideBankBytes;
      s_guideValid = false;
      createBuffer(g_device, g_physicalDevice, bytes,
                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                       VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                       VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                       VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_k2iCompactBuffer,
                   g_k2iCompactMemory, false);
      if (g_k2iCompactBuffer != VK_NULL_HANDLE) {
        g_k2iCompactBufferAddress =
            getBufferDeviceAddress(g_device, g_k2iCompactBuffer);
        g_k2iCompactCapacityPixels = pixels;
        s_k2iCompactBoundSet = VK_NULL_HANDLE;
      }
    }
  }

  if (kVOXEL_SHARC_GI_OPT && (s_voxelSharcCompactBuffer == VK_NULL_HANDLE ||
                              s_voxelSharcCompactCapacity < pixels)) {
    if (s_voxelSharcCompactBuffer != VK_NULL_HANDLE) {
      vkDestroyBuffer(g_device, s_voxelSharcCompactBuffer, nullptr);
      s_voxelSharcCompactBuffer = VK_NULL_HANDLE;
    }
    if (s_voxelSharcCompactMemory != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, s_voxelSharcCompactMemory, nullptr);
      s_voxelSharcCompactMemory = VK_NULL_HANDLE;
    }
    s_voxelSharcCompactAddress = 0ull;
    s_voxelSharcCompactCapacity = 0u;
    const VkDeviceSize vBytes =
        16ull + static_cast<VkDeviceSize>(pixels) * 4ull;
    createBuffer(g_device, g_physicalDevice, vBytes,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, s_voxelSharcCompactBuffer,
                 s_voxelSharcCompactMemory, false);
    if (s_voxelSharcCompactBuffer != VK_NULL_HANDLE) {
      s_voxelSharcCompactAddress =
          getBufferDeviceAddress(g_device, s_voxelSharcCompactBuffer);
      s_voxelSharcCompactCapacity = pixels;
    }
  }

  if (kK2_SUNB_INLINE_COMPUTE_OPT &&
      (s_sunBInputBuffer == VK_NULL_HANDLE || s_sunBInputCapacity < pixels)) {
    if (s_sunBInputBuffer != VK_NULL_HANDLE) {
      vkDestroyBuffer(g_device, s_sunBInputBuffer, nullptr);
      s_sunBInputBuffer = VK_NULL_HANDLE;
    }
    if (s_sunBInputMemory != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, s_sunBInputMemory, nullptr);
      s_sunBInputMemory = VK_NULL_HANDLE;
    }
    s_sunBInputAddress = 0ull;
    s_sunBInputCapacity = 0u;
    const VkDeviceSize sBytes =
        16ull + static_cast<VkDeviceSize>(pixels) * 4ull;
    createBuffer(g_device, g_physicalDevice, sBytes,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, s_sunBInputBuffer,
                 s_sunBInputMemory, false);
    if (s_sunBInputBuffer != VK_NULL_HANDLE) {
      s_sunBInputAddress = getBufferDeviceAddress(g_device, s_sunBInputBuffer);
      s_sunBInputCapacity = pixels;
    }
  }

  if (kK2_LOC_NEE_INLINE_COMPUTE_OPT &&
      (s_neeInputBuffer == VK_NULL_HANDLE || s_neeInputCapacity < pixels)) {
    if (s_neeInputBuffer != VK_NULL_HANDLE) {
      vkDestroyBuffer(g_device, s_neeInputBuffer, nullptr);
      s_neeInputBuffer = VK_NULL_HANDLE;
    }
    if (s_neeInputMemory != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, s_neeInputMemory, nullptr);
      s_neeInputMemory = VK_NULL_HANDLE;
    }
    s_neeInputAddress = 0ull;
    s_neeInputCapacity = 0u;
    const VkDeviceSize nBytes =
        16ull + static_cast<VkDeviceSize>(pixels) * 4ull;
    createBuffer(g_device, g_physicalDevice, nBytes,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, s_neeInputBuffer,
                 s_neeInputMemory, false);
    if (s_neeInputBuffer != VK_NULL_HANDLE) {
      s_neeInputAddress = getBufferDeviceAddress(g_device, s_neeInputBuffer);
      s_neeInputCapacity = pixels;
    }
  }

  if (kSTGI_RESAMPLE_OPT &&
      (s_stgiMetaBuffers[0] == VK_NULL_HANDLE || s_stgiMetaCapacity < pixels)) {
    for (uint32_t i = 0u; i < 2u; ++i) {
      if (s_stgiMetaBuffers[i] != VK_NULL_HANDLE) {
        vkDestroyBuffer(g_device, s_stgiMetaBuffers[i], nullptr);
        s_stgiMetaBuffers[i] = VK_NULL_HANDLE;
      }
      if (s_stgiMetaMemories[i] != VK_NULL_HANDLE) {
        vkFreeMemory(g_device, s_stgiMetaMemories[i], nullptr);
        s_stgiMetaMemories[i] = VK_NULL_HANDLE;
      }
      s_stgiMetaAddresses[i] = 0ull;
    }
    s_stgiMetaCapacity = 0u;
    const VkDeviceSize mBytes = static_cast<VkDeviceSize>(pixels) * 4ull;
    bool allOk = true;
    for (uint32_t i = 0u; i < 2u; ++i) {
      createBuffer(g_device, g_physicalDevice, mBytes,
                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                       VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                       VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, s_stgiMetaBuffers[i],
                   s_stgiMetaMemories[i], false);
      if (s_stgiMetaBuffers[i] != VK_NULL_HANDLE) {
        s_stgiMetaAddresses[i] =
            getBufferDeviceAddress(g_device, s_stgiMetaBuffers[i]);
      } else {
        allOk = false;
      }
    }
    if (allOk) {
      s_stgiMetaCapacity = pixels;
      s_stgiMetaNeedsClear = true;
    }
  }

  if (g_restirPtGiMode.load() != RESTIR_PT_GI_OFF) {
    ensureRestirPtResources(width, height, compactWaitedIdle);
  } else if (s_restirPtResBuffers[0] != VK_NULL_HANDLE ||
             s_restirPtResBuffers[1] != VK_NULL_HANDLE ||
             s_restirPtDupBuffer != VK_NULL_HANDLE) {
    // Release on the render thread only, before recording any PT buffer addresses.
    if (!compactWaitedIdle) {
      FGDeviceWaitIdle(g_device);
    }
    destroyRestirPtResourcesImpl();
  }

  if (kGlassOpticsIndirectOpt &&
      s_glassOpticsIndirectBuffer == VK_NULL_HANDLE) {
    createBuffer(
        g_device, g_physicalDevice, 16ull,
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, s_glassOpticsIndirectBuffer,
        s_glassOpticsIndirectMemory, false);
    s_glassOpticsIndirectInited = false;
  }
  if (kAUTO_INVISIBLE_SKY_LOD_CLOUD_CULL &&
      s_visReadbackBuffer == VK_NULL_HANDLE) {
    createBuffer(g_device, g_physicalDevice,
                 VIS_READBACK_SLOT_BYTES * VIS_READBACK_SLOTS,
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                 s_visReadbackBuffer, s_visReadbackMemory, false);
    if (s_visReadbackMemory != VK_NULL_HANDLE) {
      if (vkMapMemory(g_device, s_visReadbackMemory, 0u,
                      VIS_READBACK_SLOT_BYTES * VIS_READBACK_SLOTS, 0u,
                      &s_visReadbackMapped) != VK_SUCCESS) {
        s_visReadbackMapped = nullptr;
      } else if (s_visReadbackMapped != nullptr) {
        std::memset(
            s_visReadbackMapped, 0,
            static_cast<size_t>(VIS_READBACK_SLOT_BYTES * VIS_READBACK_SLOTS));
      }
    }
  }

  if (s_k2iCompactBoundSet != g_rayTracingDescriptorSet) {
    writeK2iCompactDescriptors();
  }

  if (s_k2iCompactPipelineLayout == VK_NULL_HANDLE &&
      (!g_k2iCompactPipelineFailed || !g_k2locCompactPipelineFailed ||
       !g_k1GlassCompactPipelineFailed || !g_sharcCompactPipelineFailed ||
       !g_k2MegaCompactPipelineFailed || !g_k2MatResolvePipelineFailed ||
       !s_k2iComposePipelineFailed)) {
    try {
      VkPushConstantRange compactPushRange{};
      compactPushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
      compactPushRange.offset = 0u;
      compactPushRange.size = 48u;
      VkPipelineLayoutCreateInfo layoutInfo{
          VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      layoutInfo.setLayoutCount = 1u;
      layoutInfo.pSetLayouts = &g_rayTracingDescriptorSetLayout;
      layoutInfo.pushConstantRangeCount = 1u;
      layoutInfo.pPushConstantRanges = &compactPushRange;
      check(vkCreatePipelineLayout(g_device, &layoutInfo, nullptr,
                                   &s_k2iCompactPipelineLayout),
            "K2 compact/compose compute pipeline layout failed");
    } catch (const std::exception &error) {
      s_k2iCompactPipelineLayout = VK_NULL_HANDLE;
      g_k2iCompactPipelineFailed = true;
      g_k2locCompactPipelineFailed = true;
      g_k1GlassCompactPipelineFailed = true;
      g_sharcCompactPipelineFailed = true;
      g_k2MegaCompactPipelineFailed = true;
      g_k2MatResolvePipelineFailed = true;
      s_k2iComposePipelineFailed = true;
      RTLog(std::string("[K2-I COMPACT] compute layout 创建失败: ") +
            error.what());
    }
  }

  if (kMEGA_COMPACT_TERRAIN_HEIGHT_CULL &&
      s_k2MegaCompactPipelineLayout == VK_NULL_HANDLE &&
      !g_k2MegaCompactPipelineFailed) {
    try {
      VkDescriptorSetLayoutBinding thBind{};
      thBind.binding = 0u;
      thBind.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      thBind.descriptorCount = 1u;
      thBind.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
      VkDescriptorSetLayoutCreateInfo dsLayoutCi{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      dsLayoutCi.bindingCount = 1u;
      dsLayoutCi.pBindings = &thBind;
      check(vkCreateDescriptorSetLayout(g_device, &dsLayoutCi, nullptr,
                                        &s_megaTerrainHeightSetLayout),
            "K2-Mega terrainHeight set layout failed");

      VkDescriptorPoolSize poolSz{};
      poolSz.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      poolSz.descriptorCount = 1u;
      VkDescriptorPoolCreateInfo poolCi{
          VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      poolCi.maxSets = 1u;
      poolCi.poolSizeCount = 1u;
      poolCi.pPoolSizes = &poolSz;
      check(vkCreateDescriptorPool(g_device, &poolCi, nullptr,
                                   &s_megaTerrainHeightPool),
            "K2-Mega terrainHeight pool failed");

      VkDescriptorSetAllocateInfo allocCi{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      allocCi.descriptorPool = s_megaTerrainHeightPool;
      allocCi.descriptorSetCount = 1u;
      allocCi.pSetLayouts = &s_megaTerrainHeightSetLayout;
      check(
          vkAllocateDescriptorSets(g_device, &allocCi, &s_megaTerrainHeightSet),
          "K2-Mega terrainHeight set alloc failed");

      VkDescriptorSetLayout setLayouts[2] = {g_rayTracingDescriptorSetLayout,
                                             s_megaTerrainHeightSetLayout};
      VkPushConstantRange megaPushRange{};
      megaPushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
      megaPushRange.offset = 0u;
      megaPushRange.size = 64u;
      VkPipelineLayoutCreateInfo megaLayoutCi{
          VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      megaLayoutCi.setLayoutCount = 2u;
      megaLayoutCi.pSetLayouts = setLayouts;
      megaLayoutCi.pushConstantRangeCount = 1u;
      megaLayoutCi.pPushConstantRanges = &megaPushRange;
      check(vkCreatePipelineLayout(g_device, &megaLayoutCi, nullptr,
                                   &s_k2MegaCompactPipelineLayout),
            "K2-Mega compact pipeline layout failed");
    } catch (const std::exception &error) {
      g_k2MegaCompactPipelineFailed = true;
      RTLog(std::string("[K2-MEGA COMPACT] terrainHeight layout 创建失败: ") +
            error.what());
    }
  }

  if (s_k2iCompactPipelineLayout != VK_NULL_HANDLE) {
    auto ensureCompactComputePipelineWithLayout = [](const char *spvPath,
                                                     const char *tag,
                                                     VkPipelineLayout layout,
                                                     VkPipeline &pipe,
                                                     bool &failed) {
      if (pipe != VK_NULL_HANDLE || failed || layout == VK_NULL_HANDLE) {
        return;
      }
      try {
        const std::vector<uint8_t> code = loadSpv(spvPath);
        VkShaderModule shader = createShaderModule(g_device, code);

        VkPipelineShaderStageCreateInfo stage{
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        stage.module = shader;
        stage.pName = "main";

        VkComputePipelineCreateInfo pipeInfo{
            VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipeInfo.stage = stage;
        pipeInfo.layout = layout;

        const VkResult result = vkCreateComputePipelines(
            g_device, getSharedPipelineCache(), 1u, &pipeInfo, nullptr, &pipe);
        vkDestroyShaderModule(g_device, shader, nullptr);
        check(result, "K2 compact/compose compute pipeline failed");
        RTLog(std::string(tag) + " 就绪 (" + spvPath + ")");
      } catch (const std::exception &error) {
        pipe = VK_NULL_HANDLE;
        failed = true;
        RTLog(std::string(tag) + " 创建失败，回退常规调度: " + error.what());
      }
    };
    auto ensureCompactComputePipeline = [&](const char *spvPath,
                                            const char *tag, VkPipeline &pipe,
                                            bool &failed) {
      ensureCompactComputePipelineWithLayout(
          spvPath, tag, s_k2iCompactPipelineLayout, pipe, failed);
    };

    ensureCompactComputePipeline(
        "shaders/vpt_sparse_compact.comp.spv", "[K2-I COMPACT] compute 管线",
        g_k2iCompactPipeline, g_k2iCompactPipelineFailed);
    ensureCompactComputePipeline(
        "shaders/vpt_k2loc_compact.comp.spv", "[K2-LOC COMPACT] compute 管线",
        g_k2locCompactPipeline, g_k2locCompactPipelineFailed);
    ensureCompactComputePipeline("shaders/vpt_k1_glass_compact.comp.spv",
                                 "[K1-GLASS COMPACT] compute 管线",
                                 g_k1GlassCompactPipeline,
                                 g_k1GlassCompactPipelineFailed);
    ensureCompactComputePipeline(
        "shaders/vpt_sharc_compact.comp.spv", "[SHARC COMPACT] compute 管线",
        g_sharcCompactPipeline, g_sharcCompactPipelineFailed);
    ensureCompactComputePipelineWithLayout(
        "shaders/vpt_k2_mega_compact.comp.spv",
        "[K2-MEGA COMPACT] compute 管线",
        kMEGA_COMPACT_TERRAIN_HEIGHT_CULL ? s_k2MegaCompactPipelineLayout
                                          : s_k2iCompactPipelineLayout,
        g_k2MegaCompactPipeline, g_k2MegaCompactPipelineFailed);
    if (kVOXEL_SHARC_GI_OPT) {
      ensureCompactComputePipeline(
          "shaders/k2i_voxel_sharc.comp.spv", "[VOXEL-SHARC GI] compute 管线",
          s_k2iVoxelSharcPipeline, s_k2iVoxelSharcPipelineFailed);
    }
    if (kSTGI_RESAMPLE_OPT) {
      ensureCompactComputePipeline(
          "shaders/k2i_stgi_resolve.comp.spv", "[ST-GI RESOLVE] compute 管线",
          s_k2iStgiResolvePipeline, s_k2iStgiResolvePipelineFailed);
    }
    if (kK2_SUNB_INLINE_COMPUTE_OPT) {
      ensureCompactComputePipeline("shaders/rt_test_k2sunB_inline.comp.spv",
                                   "[K2-SUNB INLINE] compute 管线",
                                   s_k2sunBInlinePipeline,
                                   s_k2sunBInlinePipelineFailed);
    }
    if (kK2_LOC_NEE_INLINE_COMPUTE_OPT) {
      ensureCompactComputePipeline("shaders/rt_test_k2loc_nee_inline.comp.spv",
                                   "[K2-LOC-NEE INLINE] compute 管线",
                                   s_k2locNeeInlinePipeline,
                                   s_k2locNeeInlinePipelineFailed);
    }
    ensureCompactComputePipeline(
        "shaders/rt_k2_mat_resolve.comp.spv", "[K2-MAT-RESOLVE] compute 管线",
        g_k2MatResolvePipeline, g_k2MatResolvePipelineFailed);
    ensureCompactComputePipeline("shaders/rt_test_k2i_compose.comp.spv",
                                 "[K2-I COMPACT] compose compute 管线",
                                 g_k2iComposePipeline,
                                 s_k2iComposePipelineFailed);
    ensureCompactComputePipeline("shaders/lod_direct_capture.comp.spv",
                                 "[LOD-DIRECT-CAPTURE]", s_lodDirectCapture,
                                 s_lodDirectCaptureFailed);
    ensureCompactComputePipeline("shaders/glass_optics.comp.spv",
                                 "[GLASS OPTICS] filter", s_glassOpticsPipeline,
                                 s_glassOpticsFailed);
  }
}

void destroyK1K2Pipeline() {
  if (g_k2iComposeSbtBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, g_k2iComposeSbtBuffer, nullptr);
    g_k2iComposeSbtBuffer = VK_NULL_HANDLE;
  }
  if (g_k2iComposeSbtMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_k2iComposeSbtMemory, nullptr);
    g_k2iComposeSbtMemory = VK_NULL_HANDLE;
  }
  if (g_k2iComposePipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2iComposePipeline, nullptr);
    g_k2iComposePipeline = VK_NULL_HANDLE;
  }
  if (s_lodDirectCapture != VK_NULL_HANDLE)
    vkDestroyPipeline(g_device, s_lodDirectCapture, nullptr);
  s_lodDirectCapture = VK_NULL_HANDLE;
  s_lodDirectCaptureFailed = false;
  g_k2iComposeRaygenRegion = {};
  s_k2iComposePipelineFailed = false;
  if (s_glassOpticsPipeline != VK_NULL_HANDLE)
    vkDestroyPipeline(g_device, s_glassOpticsPipeline, nullptr);
  s_glassOpticsPipeline = VK_NULL_HANDLE;
  s_glassOpticsFailed = false;
  if (g_k1k2SbtBuffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, g_k1k2SbtBuffer, nullptr);
    g_k1k2SbtBuffer = VK_NULL_HANDLE;
  }
  if (g_k1k2SbtMemory != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, g_k1k2SbtMemory, nullptr);
    g_k1k2SbtMemory = VK_NULL_HANDLE;
  }
  if (g_k1Pipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k1Pipeline, nullptr);
    g_k1Pipeline = VK_NULL_HANDLE;
  }
  if (g_k1GlassPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k1GlassPipeline, nullptr);
    g_k1GlassPipeline = VK_NULL_HANDLE;
  }
  if (g_k2Pipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2Pipeline, nullptr);
    g_k2Pipeline = VK_NULL_HANDLE;
  }
  if (g_k2dPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2dPipeline, nullptr);
    g_k2dPipeline = VK_NULL_HANDLE;
  }
  if (g_k2iPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2iPipeline, nullptr);
    g_k2iPipeline = VK_NULL_HANDLE;
  }
  if (g_k2sunPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2sunPipeline, nullptr);
    g_k2sunPipeline = VK_NULL_HANDLE;
  }
  // ⑤ 四腿拆分：SUNA/SUNB 与三腿 SUN 互斥存活，销毁时一并兜底。
  if (g_k2sunAPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2sunAPipeline, nullptr);
    g_k2sunAPipeline = VK_NULL_HANDLE;
  }
  if (g_k2WaterPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2WaterPipeline, nullptr);
    g_k2WaterPipeline = VK_NULL_HANDLE;
  }
  if (g_k2sunBPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2sunBPipeline, nullptr);
    g_k2sunBPipeline = VK_NULL_HANDLE;
  }
  if (g_k2locPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2locPipeline, nullptr);
    g_k2locPipeline = VK_NULL_HANDLE;
  }
  if (g_k2locNeePipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2locNeePipeline, nullptr);
    g_k2locNeePipeline = VK_NULL_HANDLE;
  }
  if (g_k2locGlossyPipeline != VK_NULL_HANDLE) {
    vkDestroyPipeline(g_device, g_k2locGlossyPipeline, nullptr);
    g_k2locGlossyPipeline = VK_NULL_HANDLE;
  }
}

// ============================================================================
// ③ K2-D→K2-I 直射级交接图（binding 89，rgba32f，渲染分辨率）。
//   K2-D 在水/不透明出口写（rgb = 直射三项和或水的完整着色，a = rtaoFactor），
//   K2-I 在 RTAO 桩/水支读。同帧内 K2-D 完全覆盖 K2-I 会读的像素集
//   （两者都只在 landing 有效像素上运行）⇒ 无需清理，也不需要跨帧历史。
// 生命周期照 createGiHalfImage：分辨率变化整张重建。
// ============================================================================
static VkDescriptorSet s_k2DirectBoundSet = VK_NULL_HANDLE;
void updateK2DirectRayDescriptor() {
  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE ||
      g_k2DirectView == VK_NULL_HANDLE) {
    return;
  }

  VkDescriptorImageInfo info{};
  info.imageView = g_k2DirectView;
  info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

  VkDescriptorImageInfo localInfo{};
  localInfo.imageView = (g_k2LocalDirectView != VK_NULL_HANDLE)
                            ? g_k2LocalDirectView
                            : g_k2DirectView;
  localInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

  VkWriteDescriptorSet writes[2]{};
  writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  writes[0].dstSet = g_rayTracingDescriptorSet;
  writes[0].dstBinding = 89;
  writes[0].descriptorCount = 1;
  writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  writes[0].pImageInfo = &info;

  writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  writes[1].dstSet = g_rayTracingDescriptorSet;
  writes[1].dstBinding = 118;
  writes[1].descriptorCount = 1;
  writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  writes[1].pImageInfo = &localInfo;

  vkUpdateDescriptorSets(g_device, 2, writes, 0, nullptr);
}

void createK2DirectImage(uint32_t width, uint32_t height) {
  if (!k2DirectIndirectSplitEnabled() || width == 0u || height == 0u) {
    return;
  }

  if (g_k2DirectImage != VK_NULL_HANDLE &&
      g_k2LocalDirectImage != VK_NULL_HANDLE && g_k2DirectWidth == width &&
      g_k2DirectHeight == height) {
    // 描述符集可能被环形机制重建过，binding 89/118 需要随动
    if (s_k2DirectBoundSet != g_rayTracingDescriptorSet) {
      updateK2DirectRayDescriptor();
      s_k2DirectBoundSet = g_rayTracingDescriptorSet;
    }
    return;
  }

  if (g_k2DirectImage != VK_NULL_HANDLE ||
      g_k2LocalDirectImage != VK_NULL_HANDLE) {
    check(FGDeviceWaitIdle(g_device),
          "wait device before K2 direct image recreate failed");
    if (g_k2DirectImage != VK_NULL_HANDLE) {
      destroyHistoryImage(g_k2DirectImage, g_k2DirectMemory, g_k2DirectView,
                          g_k2DirectLayout);
    }
    if (g_k2LocalDirectImage != VK_NULL_HANDLE) {
      destroyHistoryImage(g_k2LocalDirectImage, g_k2LocalDirectMemory,
                          g_k2LocalDirectView, g_k2LocalDirectLayout);
    }
    s_k2DirectBoundSet = VK_NULL_HANDLE;
  }

  // 2026-11-22 (Batch 2): RGBA32F -> RGBA16F halves binding 89 bandwidth (6
  // full-screen ops/frame). Rollback: restore VK_FORMAT_R32G32B32A32_SFLOAT +
  // rgba32f in rt_test.rgen:320.
  createRRGuideImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT,
                     g_k2DirectImage, g_k2DirectMemory, g_k2DirectView,
                     g_k2DirectLayout);

  createRRGuideImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT,
                     g_k2LocalDirectImage, g_k2LocalDirectMemory,
                     g_k2LocalDirectView, g_k2LocalDirectLayout);

  g_k2DirectWidth = width;
  g_k2DirectHeight = height;

  updateK2DirectRayDescriptor();
  s_k2DirectBoundSet = g_rayTracingDescriptorSet;

  std::cerr << "[K1/K2] k2DirectImage + k2LocalDirectImage created " << width
            << "x" << height << std::endl;
}

void destroyK2DirectImage() {
  if (g_k2DirectImage != VK_NULL_HANDLE) {
    destroyHistoryImage(g_k2DirectImage, g_k2DirectMemory, g_k2DirectView,
                        g_k2DirectLayout);
  }
  if (g_k2LocalDirectImage != VK_NULL_HANDLE) {
    destroyHistoryImage(g_k2LocalDirectImage, g_k2LocalDirectMemory,
                        g_k2LocalDirectView, g_k2LocalDirectLayout);
  }
  g_k2DirectWidth = 0u;
  g_k2DirectHeight = 0u;
  s_k2DirectBoundSet = VK_NULL_HANDLE;
}

namespace {
constexpr uint32_t TC_DESC_RING_SIZE = 4u;
constexpr uint32_t TC_MAX_LOCAL_LIGHTS = 1024u;
constexpr uint32_t TC_SUN_CELL_WORDS = 128u; // 4096 bits (64x64)
constexpr uint32_t TC_SUN_MAX_CELLS = 4096u;
constexpr VkDeviceSize TC_LIGHT_LIST_HEADER_CLEAR_BYTES =
    16ull + static_cast<VkDeviceSize>(TC_MAX_LOCAL_LIGHTS) * 4ull +
    static_cast<VkDeviceSize>(TC_SUN_CELL_WORDS) * 4ull; // 4624 bytes
constexpr VkDeviceSize TC_LIGHT_LIST_BYTES =
    TC_LIGHT_LIST_HEADER_CLEAR_BYTES +
    static_cast<VkDeviceSize>(TC_SUN_MAX_CELLS) * 4ull +
    static_cast<VkDeviceSize>(TC_MAX_LOCAL_LIGHTS) * 64ull; // 86544 bytes
constexpr VkDeviceSize TC_LIGHT_LIST_INDIRECT_OFFSET = TC_LIGHT_LIST_BYTES;
constexpr VkDeviceSize TC_LIGHT_LIST_INDIRECT_BYTES =
    5ull *
    16ull; // 5 x uvec4 (mode5, mode0, mode1, resolveStage1, resolveStage0)
constexpr VkDeviceSize TC_LIGHT_LIST_PERSISTENT_OFFSET =
    TC_LIGHT_LIST_INDIRECT_OFFSET + TC_LIGHT_LIST_INDIRECT_BYTES;
constexpr VkDeviceSize TC_LIGHT_LIST_PERSISTENT_BYTES =
    16ull; // uvec4 persistentState
constexpr VkDeviceSize TC_LIGHT_LIST_ALLOC_BYTES =
    TC_LIGHT_LIST_PERSISTENT_OFFSET +
    TC_LIGHT_LIST_PERSISTENT_BYTES; // 86640 bytes

struct TcDescSignature {
  VkAccelerationStructureKHR tlas = VK_NULL_HANDLE;
  VkBuffer cam = VK_NULL_HANDLE;
  VkBuffer vert = VK_NULL_HANDLE;
  VkImageView blockView = VK_NULL_HANDLE;
  VkSampler blockSampler = VK_NULL_HANDLE;
  VkImageView normView = VK_NULL_HANDLE;
  VkSampler normSampler = VK_NULL_HANDLE;
  VkBuffer matReuse = VK_NULL_HANDLE;
  VkBuffer accum = VK_NULL_HANDLE;
  VkImageView k2Direct = VK_NULL_HANDLE;
  VkBuffer pageTable = VK_NULL_HANDLE;
  VkImageView rtOut = VK_NULL_HANDLE;
  VkBuffer emitterIdx = VK_NULL_HANDLE;
  VkBuffer lightList = VK_NULL_HANDLE;
  VkImageView prevHist = VK_NULL_HANDLE;
  VkImageView currHist = VK_NULL_HANDLE;
  VkImageView prevMeta = VK_NULL_HANDLE;
  VkImageView currMeta = VK_NULL_HANDLE;
  VkBuffer dynamic = VK_NULL_HANDLE;
  VkBuffer landing = VK_NULL_HANDLE;
  VkBuffer handoff = VK_NULL_HANDLE;

  bool operator==(const TcDescSignature &o) const {
    return tlas == o.tlas && cam == o.cam && vert == o.vert &&
           blockView == o.blockView && blockSampler == o.blockSampler &&
           normView == o.normView && normSampler == o.normSampler &&
           matReuse == o.matReuse && accum == o.accum &&
           k2Direct == o.k2Direct && pageTable == o.pageTable &&
           rtOut == o.rtOut && emitterIdx == o.emitterIdx &&
           lightList == o.lightList && prevHist == o.prevHist &&
           currHist == o.currHist && prevMeta == o.prevMeta &&
           currMeta == o.currMeta && dynamic == o.dynamic &&
           landing == o.landing && handoff == o.handoff;
  }
};
TcDescSignature s_tcDescSigs[TC_DESC_RING_SIZE] = {};
VkDescriptorSetLayout s_tcSetLayout = VK_NULL_HANDLE;
VkPipelineLayout s_tcPipeLayout = VK_NULL_HANDLE;
VkPipeline s_tcSplatPipe = VK_NULL_HANDLE;
VkPipeline s_tcResolvePipe = VK_NULL_HANDLE;
VkPipeline s_tcAnalyticPipe = VK_NULL_HANDLE;
VkPipeline s_tcPrepPipe = VK_NULL_HANDLE;
VkPipeline s_tcNeuralSmsPipe = VK_NULL_HANDLE;
static constexpr bool kTC_USE_ANALYTIC_CUBE = true;
bool s_tcNeuralGuideValid = false;
VkDescriptorPool s_tcDescPool = VK_NULL_HANDLE;
VkDescriptorSet s_tcDescSets[TC_DESC_RING_SIZE] = {};
uint32_t s_tcRingCursor = 0u;
VkBuffer s_tcAccumBuffer = VK_NULL_HANDLE;
VkDeviceMemory s_tcAccumMemory = VK_NULL_HANDLE;
VkDeviceSize s_tcAccumBytes = 0ull;
VkBuffer s_tcLightListBuffer = VK_NULL_HANDLE;
VkDeviceMemory s_tcLightListMemory = VK_NULL_HANDLE;
VkImage s_tcHistoryImages[2] = {};
VkDeviceMemory s_tcHistoryMemories[2] = {};
VkImageView s_tcHistoryViews[2] = {};
VkImageLayout s_tcHistoryLayouts[2] = {VK_IMAGE_LAYOUT_UNDEFINED,
                                       VK_IMAGE_LAYOUT_UNDEFINED};
VkImage s_tcHistoryMetaImages[2] = {};
VkDeviceMemory s_tcHistoryMetaMemories[2] = {};
VkImageView s_tcHistoryMetaViews[2] = {};
VkImageLayout s_tcHistoryMetaLayouts[2] = {VK_IMAGE_LAYOUT_UNDEFINED,
                                           VK_IMAGE_LAYOUT_UNDEFINED};
uint32_t s_tcHistorySlot = 0u;
bool s_tcHistoryValid = false;
uint32_t s_tcHalfWidth = 0u;
uint32_t s_tcHalfHeight = 0u;
bool s_tcInitFailed = false;

struct TranslucentCausticPush {
  uint32_t fullW;
  uint32_t fullH;
  uint32_t halfW;
  uint32_t halfH;
  uint32_t matReuseSlots;
  uint32_t hasNormalAtlas;
  float strength;
  float emitterExtent;
};

void ensureTranslucentCausticResources(uint32_t width, uint32_t height,
                                       bool hardcore) {
  if (s_tcInitFailed || g_device == VK_NULL_HANDLE || width == 0u ||
      height == 0u) {
    return;
  }

  const uint32_t halfW = width;
  const uint32_t halfH = height;
  const VkDeviceSize needBytes = std::max(
      static_cast<VkDeviceSize>(halfW) * static_cast<VkDeviceSize>(halfH) *
              3ull * sizeof(uint32_t) +
          (hardcore ? 128ull * 128ull * 128ull * 3ull * sizeof(uint32_t)
                    : 0ull),
      4ull * 1024ull *
          1024ull); // >= 4 MB for 65536x2 persistent + staging hash cache

  if (s_tcSetLayout == VK_NULL_HANDLE) {
    try {
      VkDescriptorSetLayoutBinding bindings[19]{};
      bindings[0].binding = 0u;
      bindings[0].descriptorType =
          VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
      bindings[0].descriptorCount = 1u;
      bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[1].binding = 1u;
      bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      bindings[1].descriptorCount = 1u;
      bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[2].binding = 2u;
      bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      bindings[2].descriptorCount = 1u;
      bindings[2].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[3].binding = 3u;
      bindings[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      bindings[3].descriptorCount = 1u;
      bindings[3].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[4].binding = 4u;
      bindings[4].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      bindings[4].descriptorCount = 1u;
      bindings[4].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[5].binding = 5u;
      bindings[5].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      bindings[5].descriptorCount = 1u;
      bindings[5].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[6].binding = 6u;
      bindings[6].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      bindings[6].descriptorCount = 1u;
      bindings[6].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[7].binding = 7u;
      bindings[7].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      bindings[7].descriptorCount = 1u;
      bindings[7].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[8].binding = 8u;
      bindings[8].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      bindings[8].descriptorCount = 1u;
      bindings[8].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[9].binding = 9u;
      bindings[9].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      bindings[9].descriptorCount = 1u;
      bindings[9].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[10].binding = 10u;
      bindings[10].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      bindings[10].descriptorCount = 1u;
      bindings[10].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[11].binding = 11u;
      bindings[11].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      bindings[11].descriptorCount = 1u;
      bindings[11].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[12].binding = 12u;
      bindings[12].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      bindings[12].descriptorCount = 1u;
      bindings[12].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[13].binding = 13u;
      bindings[13].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      bindings[13].descriptorCount = 1u;
      bindings[13].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[14].binding = 14u;
      bindings[14].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      bindings[14].descriptorCount = 1u;
      bindings[14].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      bindings[15].binding = 15u;
      bindings[15].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      bindings[15].descriptorCount = 1u;
      bindings[15].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

      VkDescriptorSetLayoutCreateInfo dlci{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      for (uint32_t i = 16u; i <= 18u; ++i) {
        bindings[i] = bindings[11];
        bindings[i].binding = i;
      }
      dlci.bindingCount = 19u;
      dlci.pBindings = bindings;
      check(
          vkCreateDescriptorSetLayout(g_device, &dlci, nullptr, &s_tcSetLayout),
          "translucent caustic set layout failed");

      VkPushConstantRange pcr{};
      pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
      pcr.offset = 0u;
      pcr.size = sizeof(TranslucentCausticPush);

      VkPipelineLayoutCreateInfo plci{
          VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      plci.setLayoutCount = 1u;
      plci.pSetLayouts = &s_tcSetLayout;
      plci.pushConstantRangeCount = 1u;
      plci.pPushConstantRanges = &pcr;
      check(vkCreatePipelineLayout(g_device, &plci, nullptr, &s_tcPipeLayout),
            "translucent caustic pipeline layout failed");

      auto makePipe = [](const char *spvPath, const char *tag,
                         VkPipeline &outPipe) {
        const std::vector<uint8_t> code = loadSpv(spvPath);
        VkShaderModule mod = createShaderModule(g_device, code);
        try {
          VkPipelineShaderStageCreateInfo st{
              VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
          st.stage = VK_SHADER_STAGE_COMPUTE_BIT;
          st.module = mod;
          st.pName = "main";
          VkComputePipelineCreateInfo ci{
              VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
          ci.stage = st;
          ci.layout = s_tcPipeLayout;
          check(vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u,
                                         &ci, nullptr, &outPipe),
                tag);
        } catch (...) {
          vkDestroyShaderModule(g_device, mod, nullptr);
          throw;
        }
        vkDestroyShaderModule(g_device, mod, nullptr);
      };
      makePipe("shaders/translucent_caustic_splat.comp.spv",
               "translucent caustic splat pipe failed", s_tcSplatPipe);
      makePipe("shaders/translucent_caustic_resolve.comp.spv",
               "translucent caustic resolve pipe failed", s_tcResolvePipe);
      makePipe("shaders/translucent_caustic_analytic.comp.spv",
               "translucent caustic analytic pipe failed", s_tcAnalyticPipe);
      makePipe("shaders/translucent_caustic_prep.comp.spv",
               "translucent caustic prep pipe failed", s_tcPrepPipe);
      makePipe("shaders/translucent_caustic_neural_sms.comp.spv",
               "translucent caustic neural sms pipe failed", s_tcNeuralSmsPipe);

      VkDescriptorPoolSize poolSizes[5]{};
      poolSizes[0] = {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
                      TC_DESC_RING_SIZE};
      poolSizes[1] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, TC_DESC_RING_SIZE};
      poolSizes[2] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                      TC_DESC_RING_SIZE * 9u};
      poolSizes[3] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                      TC_DESC_RING_SIZE * 2u};
      poolSizes[4] = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, TC_DESC_RING_SIZE * 6u};
      VkDescriptorPoolCreateInfo dpci{
          VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      dpci.maxSets = TC_DESC_RING_SIZE;
      dpci.poolSizeCount = 5u;
      dpci.pPoolSizes = poolSizes;
      check(vkCreateDescriptorPool(g_device, &dpci, nullptr, &s_tcDescPool),
            "translucent caustic desc pool failed");

      VkDescriptorSetLayout layouts[TC_DESC_RING_SIZE] = {
          s_tcSetLayout, s_tcSetLayout, s_tcSetLayout, s_tcSetLayout};
      VkDescriptorSetAllocateInfo dsai{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      dsai.descriptorPool = s_tcDescPool;
      dsai.descriptorSetCount = TC_DESC_RING_SIZE;
      dsai.pSetLayouts = layouts;
      check(vkAllocateDescriptorSets(g_device, &dsai, s_tcDescSets),
            "translucent caustic desc alloc failed");
    } catch (const std::exception &error) {
      s_tcInitFailed = true;
      RTLog(std::string("[TRANSLUCENT CAUSTIC] init failed: ") + error.what());
      destroyTranslucentCausticResources();
      return;
    }
  }

  if (s_tcLightListBuffer == VK_NULL_HANDLE) {
    createBuffer(g_device, g_physicalDevice, TC_LIGHT_LIST_ALLOC_BYTES,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                     VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, s_tcLightListBuffer,
                 s_tcLightListMemory, false);
    if (s_tcLightListBuffer == VK_NULL_HANDLE) {
      s_tcInitFailed = true;
      return;
    }
  }

  if (s_tcAccumBuffer == VK_NULL_HANDLE || s_tcAccumBytes != needBytes ||
      s_tcHalfWidth != halfW || s_tcHalfHeight != halfH ||
      s_tcHistoryImages[0] == VK_NULL_HANDLE ||
      s_tcHistoryImages[1] == VK_NULL_HANDLE ||
      s_tcHistoryMetaImages[0] == VK_NULL_HANDLE ||
      s_tcHistoryMetaImages[1] == VK_NULL_HANDLE) {
    if (s_tcAccumBuffer != VK_NULL_HANDLE) {
      FGDeviceWaitIdle(g_device);
      vkDestroyBuffer(g_device, s_tcAccumBuffer, nullptr);
      s_tcAccumBuffer = VK_NULL_HANDLE;
    }
    if (s_tcAccumMemory != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, s_tcAccumMemory, nullptr);
      s_tcAccumMemory = VK_NULL_HANDLE;
    }
    for (uint32_t i = 0u; i < 2u; ++i) {
      if (s_tcHistoryImages[i] != VK_NULL_HANDLE) {
        FGDeviceWaitIdle(g_device);
        destroyHistoryImage(s_tcHistoryImages[i], s_tcHistoryMemories[i],
                            s_tcHistoryViews[i], s_tcHistoryLayouts[i]);
      }
      if (s_tcHistoryMetaImages[i] != VK_NULL_HANDLE) {
        FGDeviceWaitIdle(g_device);
        destroyHistoryImage(s_tcHistoryMetaImages[i],
                            s_tcHistoryMetaMemories[i], s_tcHistoryMetaViews[i],
                            s_tcHistoryMetaLayouts[i]);
      }
    }
    createBuffer(g_device, g_physicalDevice, needBytes,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, s_tcAccumBuffer,
                 s_tcAccumMemory, false);
    if (s_tcAccumBuffer == VK_NULL_HANDLE) {
      s_tcInitFailed = true;
      return;
    }
    for (uint32_t i = 0u; i < 2u; ++i) {
      createRRGuideImage(halfW, halfH, VK_FORMAT_R16G16B16A16_SFLOAT,
                         s_tcHistoryImages[i], s_tcHistoryMemories[i],
                         s_tcHistoryViews[i], s_tcHistoryLayouts[i]);
      if (s_tcHistoryViews[i] == VK_NULL_HANDLE) {
        s_tcInitFailed = true;
        return;
      }
      createRRGuideImage(halfW, halfH, VK_FORMAT_R16G16B16A16_SFLOAT,
                         s_tcHistoryMetaImages[i], s_tcHistoryMetaMemories[i],
                         s_tcHistoryMetaViews[i], s_tcHistoryMetaLayouts[i]);
      if (s_tcHistoryMetaViews[i] == VK_NULL_HANDLE) {
        s_tcInitFailed = true;
        return;
      }
    }
    s_tcAccumBytes = needBytes;
    s_tcHalfWidth = halfW;
    s_tcHalfHeight = halfH;
    s_tcHistorySlot = 0u;
    s_tcHistoryValid = false;
    s_tcNeuralGuideValid = false;
    // Resizing on a quality change may recycle the same native handles.
    for (auto &sig : s_tcDescSigs)
      sig = TcDescSignature{};
  }
}
} // namespace

void destroyTranslucentCausticResources() {
  if (g_device != VK_NULL_HANDLE) {
    if (s_tcSplatPipe != VK_NULL_HANDLE)
      vkDestroyPipeline(g_device, s_tcSplatPipe, nullptr);
    if (s_tcResolvePipe != VK_NULL_HANDLE)
      vkDestroyPipeline(g_device, s_tcResolvePipe, nullptr);
    if (s_tcAnalyticPipe != VK_NULL_HANDLE)
      vkDestroyPipeline(g_device, s_tcAnalyticPipe, nullptr);
    if (s_tcPrepPipe != VK_NULL_HANDLE)
      vkDestroyPipeline(g_device, s_tcPrepPipe, nullptr);
    if (s_tcNeuralSmsPipe != VK_NULL_HANDLE)
      vkDestroyPipeline(g_device, s_tcNeuralSmsPipe, nullptr);
    if (s_tcPipeLayout != VK_NULL_HANDLE)
      vkDestroyPipelineLayout(g_device, s_tcPipeLayout, nullptr);
    if (s_tcDescPool != VK_NULL_HANDLE)
      vkDestroyDescriptorPool(g_device, s_tcDescPool, nullptr);
    if (s_tcSetLayout != VK_NULL_HANDLE)
      vkDestroyDescriptorSetLayout(g_device, s_tcSetLayout, nullptr);
    if (s_tcAccumBuffer != VK_NULL_HANDLE)
      vkDestroyBuffer(g_device, s_tcAccumBuffer, nullptr);
    if (s_tcAccumMemory != VK_NULL_HANDLE)
      vkFreeMemory(g_device, s_tcAccumMemory, nullptr);
    if (s_tcLightListBuffer != VK_NULL_HANDLE)
      vkDestroyBuffer(g_device, s_tcLightListBuffer, nullptr);
    if (s_tcLightListMemory != VK_NULL_HANDLE)
      vkFreeMemory(g_device, s_tcLightListMemory, nullptr);
    for (uint32_t i = 0u; i < 2u; ++i) {
      if (s_tcHistoryImages[i] != VK_NULL_HANDLE) {
        destroyHistoryImage(s_tcHistoryImages[i], s_tcHistoryMemories[i],
                            s_tcHistoryViews[i], s_tcHistoryLayouts[i]);
      }
      if (s_tcHistoryMetaImages[i] != VK_NULL_HANDLE) {
        destroyHistoryImage(s_tcHistoryMetaImages[i],
                            s_tcHistoryMetaMemories[i], s_tcHistoryMetaViews[i],
                            s_tcHistoryMetaLayouts[i]);
      }
    }
  }
  s_tcSplatPipe = VK_NULL_HANDLE;
  s_tcResolvePipe = VK_NULL_HANDLE;
  s_tcAnalyticPipe = VK_NULL_HANDLE;
  s_tcPrepPipe = VK_NULL_HANDLE;
  s_tcNeuralSmsPipe = VK_NULL_HANDLE;
  s_tcNeuralGuideValid = false;
  s_tcPipeLayout = VK_NULL_HANDLE;
  s_tcDescPool = VK_NULL_HANDLE;
  s_tcSetLayout = VK_NULL_HANDLE;
  s_tcAccumBuffer = VK_NULL_HANDLE;
  s_tcAccumMemory = VK_NULL_HANDLE;
  s_tcAccumBytes = 0ull;
  s_tcLightListBuffer = VK_NULL_HANDLE;
  s_tcLightListMemory = VK_NULL_HANDLE;
  s_tcHistorySlot = 0u;
  s_tcHistoryValid = false;
  s_tcHalfWidth = 0u;
  s_tcHalfHeight = 0u;
  s_tcRingCursor = 0u;
  for (uint32_t i = 0u; i < TC_DESC_RING_SIZE; ++i) {
    s_tcDescSets[i] = VK_NULL_HANDLE;
    s_tcDescSigs[i] = TcDescSignature{};
  }
}

bool recordTranslucentCausticPass(VkCommandBuffer cmd, uint32_t width,
                                  uint32_t height, bool overlapSharcResolve) {
  const float strength = g_materialReflectCausticStrength.load();
  // Geometry.cpp routes optical solids to split.alpha. A dry scene
  // can contain glass; rely on the GPU portal mask for empty dispatches.
  if (strength <= 0.01f) {
    s_tcHistoryValid = false;
    s_tcNeuralGuideValid = false;
    return false;
  }
  if (s_tcInitFailed || g_device == VK_NULL_HANDLE ||
      g_tlas == VK_NULL_HANDLE || g_cameraUboBuffer == VK_NULL_HANDLE ||
      g_sectionVertexAddressBuffer == VK_NULL_HANDLE ||
      g_atlasImageView == VK_NULL_HANDLE || g_atlasSampler == VK_NULL_HANDLE ||
      g_matReuseBuffer == VK_NULL_HANDLE || g_k2DirectView == VK_NULL_HANDLE ||
      g_rtOutputView == VK_NULL_HANDLE) {
    return false;
  }

  const bool isHardcore = (strength >= 1.5f);
  ensureTranslucentCausticResources(width, height,
                                    !kTC_USE_ANALYTIC_CUBE && isHardcore);
  if (s_tcSplatPipe == VK_NULL_HANDLE || s_tcResolvePipe == VK_NULL_HANDLE ||
      (kTC_USE_ANALYTIC_CUBE && s_tcAnalyticPipe == VK_NULL_HANDLE) ||
      (kTC_USE_ANALYTIC_CUBE && isHardcore &&
       (s_tcPrepPipe == VK_NULL_HANDLE ||
        s_tcNeuralSmsPipe == VK_NULL_HANDLE)) ||
      s_tcAccumBuffer == VK_NULL_HANDLE ||
      s_tcLightListBuffer == VK_NULL_HANDLE ||
      s_tcHistoryViews[0] == VK_NULL_HANDLE ||
      s_tcHistoryViews[1] == VK_NULL_HANDLE ||
      s_tcHistoryMetaViews[0] == VK_NULL_HANDLE ||
      s_tcHistoryMetaViews[1] == VK_NULL_HANDLE) {
    return false;
  }

  const uint32_t ringIdx = s_tcHistorySlot & (TC_DESC_RING_SIZE - 1u);
  const uint32_t currSlot = s_tcHistorySlot & 1u;
  const uint32_t prevSlot = currSlot ^ 1u;
  VkDescriptorSet ds = s_tcDescSets[ringIdx];

  const bool hasNormal = (g_normalAtlasView != VK_NULL_HANDLE);
  const VkSampler normSampler = (g_pbrAtlasSampler != VK_NULL_HANDLE)
                                    ? g_pbrAtlasSampler
                                    : g_atlasSampler;
  const VkImageView normView = hasNormal ? g_normalAtlasView : g_atlasImageView;
  const bool hasVli = (g_vliPageTableBuffer != VK_NULL_HANDLE &&
                       g_vptEmitterIndexBuffer != VK_NULL_HANDLE);
  const VkBuffer pageTableBuf =
      hasVli ? g_vliPageTableBuffer : s_tcLightListBuffer;
  const VkBuffer emitterIndexBuf =
      hasVli ? g_vptEmitterIndexBuffer : s_tcLightListBuffer;

  TcDescSignature curSig{};
  curSig.tlas = g_tlas;
  curSig.cam = g_cameraUboBuffer;
  curSig.vert = g_sectionVertexAddressBuffer;
  curSig.blockView = g_atlasImageView;
  curSig.blockSampler = g_atlasSampler;
  curSig.normView = normView;
  curSig.normSampler = normSampler;
  curSig.matReuse = g_matReuseBuffer;
  curSig.accum = s_tcAccumBuffer;
  curSig.k2Direct = g_k2DirectView;
  curSig.pageTable = pageTableBuf;
  curSig.rtOut = g_rtOutputView;
  curSig.emitterIdx = emitterIndexBuf;
  curSig.lightList = s_tcLightListBuffer;
  curSig.prevHist = s_tcHistoryViews[prevSlot];
  curSig.currHist = s_tcHistoryViews[currSlot];
  curSig.prevMeta = s_tcHistoryMetaViews[prevSlot];
  curSig.currMeta = s_tcHistoryMetaViews[currSlot];

  const bool hasDynamic = (kTC_USE_ANALYTIC_CUBE || isHardcore) &&
                          g_dynamicLightBuffer != VK_NULL_HANDLE &&
                          g_dynamicLightUpload.count > 0u;
  // Both analytic and spectral receivers may lie behind a refracting pane.
  const bool hasHandoff = g_k1LandingBuffer != VK_NULL_HANDLE &&
                          g_glassHandoffBuffer != VK_NULL_HANDLE &&
                          g_k1LandingSlots == g_matReuseSlots &&
                          g_glassHandoffSlots == g_matReuseSlots &&
                          g_glassHandoffWidth == width &&
                          g_glassHandoffHeight == height;
  curSig.dynamic = hasDynamic ? g_dynamicLightBuffer : s_tcLightListBuffer;
  curSig.landing = hasHandoff ? g_k1LandingBuffer : g_matReuseBuffer;
  curSig.handoff = hasHandoff ? g_glassHandoffBuffer : g_matReuseBuffer;
  if (!(s_tcDescSigs[ringIdx] == curSig)) {
    VkWriteDescriptorSetAccelerationStructureKHR asInfo{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    asInfo.accelerationStructureCount = 1u;
    asInfo.pAccelerationStructures = &g_tlas;

    VkDescriptorBufferInfo camInfo{g_cameraUboBuffer, 0u, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo vertInfo{g_sectionVertexAddressBuffer, 0u,
                                    VK_WHOLE_SIZE};
    VkDescriptorImageInfo blockInfo{g_atlasSampler, g_atlasImageView,
                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo normInfo{normSampler, normView,
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo matReuseInfo{g_matReuseBuffer, 0u, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo accumInfo{s_tcAccumBuffer, 0u, VK_WHOLE_SIZE};
    VkDescriptorImageInfo k2DirectInfo{VK_NULL_HANDLE, g_k2DirectView,
                                       VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo pageTableInfo{pageTableBuf, 0u, VK_WHOLE_SIZE};
    VkDescriptorImageInfo rtOutInfo{VK_NULL_HANDLE, g_rtOutputView,
                                    VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo emitterIndexInfo{emitterIndexBuf, 0u, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo lightListInfo{s_tcLightListBuffer, 0u,
                                         VK_WHOLE_SIZE};
    VkDescriptorImageInfo prevHistInfo{
        VK_NULL_HANDLE, s_tcHistoryViews[prevSlot], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo currHistInfo{
        VK_NULL_HANDLE, s_tcHistoryViews[currSlot], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo prevHistMetaInfo{VK_NULL_HANDLE,
                                           s_tcHistoryMetaViews[prevSlot],
                                           VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo currHistMetaInfo{VK_NULL_HANDLE,
                                           s_tcHistoryMetaViews[currSlot],
                                           VK_IMAGE_LAYOUT_GENERAL};

    VkDescriptorBufferInfo extra[3] = {{curSig.dynamic, 0u, VK_WHOLE_SIZE},
                                       {curSig.landing, 0u, VK_WHOLE_SIZE},
                                       {curSig.handoff, 0u, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet writes[19]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 &asInfo,
                 ds,
                 0u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
                 nullptr,
                 nullptr,
                 nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 1u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                 nullptr,
                 &camInfo,
                 nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 2u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                 nullptr,
                 &vertInfo,
                 nullptr};
    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 3u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &blockInfo,
                 nullptr,
                 nullptr};
    writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 4u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &normInfo,
                 nullptr,
                 nullptr};
    writes[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 5u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                 nullptr,
                 &matReuseInfo,
                 nullptr};
    writes[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 6u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                 nullptr,
                 &accumInfo,
                 nullptr};
    writes[7] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 7u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 &k2DirectInfo,
                 nullptr,
                 nullptr};
    writes[8] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 8u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                 nullptr,
                 &pageTableInfo,
                 nullptr};
    writes[9] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 9u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 &rtOutInfo,
                 nullptr,
                 nullptr};
    writes[10] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  ds,
                  10u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                  nullptr,
                  &emitterIndexInfo,
                  nullptr};
    writes[11] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  ds,
                  11u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                  nullptr,
                  &lightListInfo,
                  nullptr};
    writes[12] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  ds,
                  12u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                  &prevHistInfo,
                  nullptr,
                  nullptr};
    writes[13] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  ds,
                  13u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                  &currHistInfo,
                  nullptr,
                  nullptr};
    writes[14] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  ds,
                  14u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                  &prevHistMetaInfo,
                  nullptr,
                  nullptr};
    writes[15] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  ds,
                  15u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                  &currHistMetaInfo,
                  nullptr,
                  nullptr};
    for (uint32_t i = 0u; i < 3u; ++i) {
      writes[16 + i] = writes[11];
      writes[16 + i].dstBinding = 16u + i;
      writes[16 + i].pBufferInfo = &extra[i];
    }
    vkUpdateDescriptorSets(g_device, 19u, writes, 0u, nullptr);
    s_tcDescSigs[ringIdx] = curSig;
  }

  static constexpr bool kTC_INDIRECT_DISPATCH_OPT = true;

  const bool hasVliEmitters =
      hasVli && (!kTC_INDIRECT_DISPATCH_OPT ||
                 g_vptTotalEmitterCount.load(std::memory_order_relaxed) > 0u);
  const bool hasLocalEmitters = hasVliEmitters || hasDynamic;

  const uint32_t baseFlags =
      (hasNormal ? 1u : 0u) | (hasLocalEmitters ? 2u : 0u) |
      (hasDynamic ? 256u : 0u) | (hasHandoff ? 512u : 0u) |
      (hasVliEmitters ? 1024u : 0u) | (hasVli ? 2048u : 0u) |
      (isHardcore ? 32u : 0u);
  TranslucentCausticPush push{};
  push.fullW = width;
  push.fullH = height;
  push.halfW = s_tcHalfWidth;
  push.halfH = s_tcHalfHeight;
  push.matReuseSlots = std::max(1u, g_matReuseSlots);
  push.hasNormalAtlas = baseFlags;
  push.strength = 1.0f;
  // Each dispatch row has 64 workgroups of 16x16 invocations.
  // Matched RGB triplets: each wavelength gets the same 160 rows
  // of independent launch positions. No change to the standard pass.
  constexpr uint32_t tcBandSamples = 160u * 16384u;
  push.emitterExtent = isHardcore ? float(3u * tcBandSamples) : 65536.0f;

  // 2026-12-14: Two-Tier Screen-Driven Translucent Caustics (O(1) w.r.t. glass
  // count):
  //   - Standard Mode (strength < 1.5): Pure Flat-Cube Multi-Hop Analytic
  //   Reverse Trace
  //   - Hardcore Mode (strength >= 1.5): Guided 1-Shot 2x2 LM Shooting SMS + C2
  //   Curved Optics
  //     + 65536x2 World-Space Hash Guiding Cache + Screen-Space RGB Dispersion
  if (kTC_USE_ANALYTIC_CUBE && isHardcore &&
      s_tcNeuralSmsPipe != VK_NULL_HANDLE) {
    push.strength = std::clamp(strength, 0.0f, 2.0f);
    ScopedVkDebugLabel tcLabel(cmd, "Translucent-Caustic-Hardcore-Guided-SMS");

    VkMemoryBarrier preBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    preBarrier.srcAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
        VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    preBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT |
                               VK_ACCESS_SHADER_READ_BIT |
                               VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_TRANSFER_BIT |
                             VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0u, 1u, &preBarrier, 0u, nullptr, 0u, nullptr);

    // Clear per-frame sun portal mask + coarse mask + local light count +
    // indirect cmds (preserves persistentState)
    vkCmdFillBuffer(cmd, s_tcLightListBuffer, 0u,
                    TC_LIGHT_LIST_HEADER_CLEAR_BYTES, 0u);
    vkCmdFillBuffer(cmd, s_tcLightListBuffer, TC_LIGHT_LIST_INDIRECT_OFFSET,
                    TC_LIGHT_LIST_INDIRECT_BYTES, 0u);
    if (!s_tcNeuralGuideValid) {
      vkCmdFillBuffer(cmd, s_tcAccumBuffer, 0u, 4ull * 1024ull * 1024ull, 0u);
      vkCmdFillBuffer(cmd, s_tcLightListBuffer, TC_LIGHT_LIST_PERSISTENT_OFFSET,
                      TC_LIGHT_LIST_PERSISTENT_BYTES, 0u);
    }

    VkMemoryBarrier fillBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    fillBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    fillBarrier.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                         &fillBarrier, 0u, nullptr, 0u, nullptr);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcPrepPipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcPipeLayout,
                            0u, 1u, &ds, 0u, nullptr);

    auto stageBarrier = [&](bool needIndirect = false) {
      VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      b.dstAccessMask =
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
          (needIndirect ? VK_ACCESS_INDIRECT_COMMAND_READ_BIT : 0u);
      vkCmdPipelineBarrier(
          cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
              (needIndirect ? VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT : 0u),
          0u, 1u, &b, 0u, nullptr, 0u, nullptr);
    };

    // 2026-12-14 Pure-Flat Enhanced Hardcore Mode (zero wobble, 12-hop spectral
    // R/G/B + L-corner 2-bounce reflections + Top-2 local-light
    // Method-of-Images parallax LM-SMS). Mode 0 writes directly into
    // k2DirectImage (no Mode 1/4/3 passes needed) and uses Mode 5 + Mode 2
    // indirectCmds[2] so zero-glass/zero-light scenes cost 0 WGs!
    static constexpr bool kTC_HARDCORE_INDIRECT_OPT = true;

    // Pass 1a (Mode 5): 64x64 deterministic sun glass portal discovery (4x4
    // WGs)
    push.hasNormalAtlas = baseFlags | (5u << 2u);
    vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                       sizeof(push), &push);
    vkCmdDispatch(cmd, 4u, 4u, 1u);
    stageBarrier(false);

    // Pass 1b (Mode 2): Compact sun portal count + collect <= 64 local/dyn
    // lights + fill indirectCmds[2] (1 WG)
    push.hasNormalAtlas = baseFlags | (2u << 2u);
    vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                       sizeof(push), &push);
    vkCmdDispatch(cmd, 1u, 1u, 1u);
    stageBarrier(kTC_HARDCORE_INDIRECT_OPT);

    // Pass 2 (Mode 0): Full-res 12-hop pure-flat spectral sun + top-2 local
    // LM-SMS -> k2DirectImage
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcNeuralSmsPipe);
    push.hasNormalAtlas = baseFlags | (0u << 2u);
    vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                       sizeof(push), &push);
    if (kTC_HARDCORE_INDIRECT_OPT) {
      vkCmdDispatchIndirect(cmd, s_tcLightListBuffer,
                            TC_LIGHT_LIST_INDIRECT_OFFSET + 32ull);
    } else {
      vkCmdDispatch(cmd, (width + 15u) / 16u, (height + 15u) / 16u, 1u);
    }

    // 2026-12-14 Perf Round 2: Overlap 44MB SHaRC-Resolve concurrently with
    // Mode 0 SMS (zero shared resources) and fuse both into outBarrier before
    // K2-I-Trace.
    if (overlapSharcResolve) {
      recordSharcResolveImpl(cmd, /*skipLeadingBarrier=*/true,
                             /*skipTrailingBarrier=*/true);
    }

    VkMemoryBarrier outBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    outBarrier.srcAccessMask =
        VK_ACCESS_SHADER_WRITE_BIT |
        (overlapSharcResolve ? VK_ACCESS_SHADER_READ_BIT : 0u);
    outBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                               VK_ACCESS_SHADER_WRITE_BIT |
                               VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0u, 1u, &outBarrier, 0u, nullptr, 0u, nullptr);

    s_tcNeuralGuideValid = true;
    ++s_tcHistorySlot;
    s_tcHistoryValid = true;
    return overlapSharcResolve;
  }

  if (kTC_USE_ANALYTIC_CUBE && s_tcAnalyticPipe != VK_NULL_HANDLE) {
    s_tcNeuralGuideValid = false;
    push.strength = std::clamp(strength, 0.0f, 1.5f);
    ScopedVkDebugLabel tcLabel(cmd, "Translucent-Caustic-Analytic-Cube");

    VkMemoryBarrier preBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    preBarrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT |
                               VK_ACCESS_SHADER_WRITE_BIT |
                               VK_ACCESS_TRANSFER_WRITE_BIT;
    preBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT |
                               VK_ACCESS_SHADER_READ_BIT |
                               VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0u, 1u, &preBarrier, 0u, nullptr, 0u, nullptr);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcAnalyticPipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcPipeLayout,
                            0u, 1u, &ds, 0u, nullptr);

    if (hasLocalEmitters) {
      vkCmdFillBuffer(cmd, s_tcLightListBuffer, 0u, 16ull, 0u);
      VkMemoryBarrier fillBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      fillBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      fillBarrier.dstAccessMask =
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                           &fillBarrier, 0u, nullptr, 0u, nullptr);

      push.hasNormalAtlas = baseFlags | (2u << 2u);
      vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                         sizeof(push), &push);
      vkCmdDispatch(cmd, 1u, 1u, 1u);

      VkMemoryBarrier collectBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      collectBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      collectBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                           &collectBarrier, 0u, nullptr, 0u, nullptr);
    }

    push.hasNormalAtlas = baseFlags | (0u << 2u);
    vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                       sizeof(push), &push);
    vkCmdDispatch(cmd, (width + 15u) / 16u, (height + 15u) / 16u, 1u);

    if (overlapSharcResolve) {
      recordSharcResolveImpl(cmd, /*skipLeadingBarrier=*/true,
                             /*skipTrailingBarrier=*/true);
    }

    VkMemoryBarrier outBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    outBarrier.srcAccessMask =
        VK_ACCESS_SHADER_WRITE_BIT |
        (overlapSharcResolve ? VK_ACCESS_SHADER_READ_BIT : 0u);
    outBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                               VK_ACCESS_SHADER_WRITE_BIT |
                               VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0u, 1u, &outBarrier, 0u, nullptr, 0u, nullptr);

    ++s_tcHistorySlot;
    s_tcHistoryValid = true;
    return overlapSharcResolve;
  }

  ScopedVkDebugLabel tcLabel(cmd, "Translucent-Caustic-Unbiased");

  VkMemoryBarrier preClearBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  preClearBarrier.srcAccessMask =
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
      VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
  preClearBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_TRANSFER_BIT |
                           VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u, &preClearBarrier,
                       0u, nullptr, 0u, nullptr);

  vkCmdFillBuffer(cmd, s_tcAccumBuffer, 0u, s_tcAccumBytes, 0u);
  vkCmdFillBuffer(cmd, s_tcLightListBuffer, 0u,
                  TC_LIGHT_LIST_HEADER_CLEAR_BYTES, 0u);
  vkCmdFillBuffer(cmd, s_tcLightListBuffer, TC_LIGHT_LIST_INDIRECT_OFFSET,
                  TC_LIGHT_LIST_INDIRECT_BYTES, 0u);
  if (!s_tcHistoryValid) {
    vkCmdFillBuffer(cmd, s_tcLightListBuffer, TC_LIGHT_LIST_PERSISTENT_OFFSET,
                    TC_LIGHT_LIST_PERSISTENT_BYTES, 0u);
  }

  VkMemoryBarrier clearBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  clearBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT |
                               VK_ACCESS_SHADER_WRITE_BIT |
                               VK_ACCESS_SHADER_READ_BIT;
  clearBarrier.dstAccessMask =
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_TRANSFER_BIT |
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                       &clearBarrier, 0u, nullptr, 0u, nullptr);

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcSplatPipe);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcPipeLayout,
                          0u, 1u, &ds, 0u, nullptr);

  // Phase 1: Sun 64x64 portal discovery (Mode 3) + Local light collection (Mode
  // 2)
  push.hasNormalAtlas = baseFlags | (3u << 2u);
  vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                     sizeof(push), &push);
  vkCmdDispatch(cmd, 4u, 4u, 1u);

  if (hasLocalEmitters) {
    push.hasNormalAtlas = baseFlags | (2u << 2u);
    vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                       sizeof(push), &push);
    vkCmdDispatch(cmd, 1u, 1u, 1u);
  }

  VkMemoryBarrier phase1Barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  phase1Barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  phase1Barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                VK_ACCESS_SHADER_WRITE_BIT |
                                VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                       0u, 1u, &phase1Barrier, 0u, nullptr, 0u, nullptr);

  // Phase 2: Sun active cell compaction (Mode 4) + Local light 64-bin
  // directional portal discovery (Mode 5)
  push.hasNormalAtlas = baseFlags | (4u << 2u);
  vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                     sizeof(push), &push);
  vkCmdDispatch(cmd, 1u, 1u, 1u);

  if (hasLocalEmitters) {
    push.hasNormalAtlas = baseFlags | (5u << 2u);
    vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                       sizeof(push), &push);
    if (kTC_INDIRECT_DISPATCH_OPT) {
      vkCmdDispatchIndirect(cmd, s_tcLightListBuffer,
                            TC_LIGHT_LIST_INDIRECT_OFFSET + 0ull);
    } else {
      vkCmdDispatch(cmd, 256u, 1u, 1u);
    }
  }

  VkMemoryBarrier phase2Barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  phase2Barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  phase2Barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                VK_ACCESS_SHADER_WRITE_BIT |
                                VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                       0u, 1u, &phase2Barrier, 0u, nullptr, 0u, nullptr);

  // Phase 3: Local light guided CDF rebuild (Mode 6)
  if (hasLocalEmitters) {
    push.hasNormalAtlas = baseFlags | (6u << 2u);
    vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                       sizeof(push), &push);
    vkCmdDispatch(cmd, 1u, 1u, 1u);

    VkMemoryBarrier phase3Barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    phase3Barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    phase3Barrier.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                         0u, 1u, &phase3Barrier, 0u, nullptr, 0u, nullptr);
  }

  const uint32_t dispatchY = static_cast<uint32_t>(push.emitterExtent) / 16384u;
  push.hasNormalAtlas = baseFlags | (0u << 2u);
  vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                     sizeof(push), &push);
  if (kTC_INDIRECT_DISPATCH_OPT) {
    vkCmdDispatchIndirect(cmd, s_tcLightListBuffer,
                          TC_LIGHT_LIST_INDIRECT_OFFSET + 16ull);
  } else {
    vkCmdDispatch(cmd, 64u, dispatchY, 1u);
  }

  if (hasLocalEmitters) {
    push.hasNormalAtlas = baseFlags | (1u << 2u);
    vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                       sizeof(push), &push);
    if (kTC_INDIRECT_DISPATCH_OPT) {
      vkCmdDispatchIndirect(cmd, s_tcLightListBuffer,
                            TC_LIGHT_LIST_INDIRECT_OFFSET + 32ull);
    } else {
      vkCmdDispatch(cmd, 64u, dispatchY, 1u);
    }
  }

  VkMemoryBarrier splatBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  splatBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  splatBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                               VK_ACCESS_SHADER_WRITE_BIT |
                               VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                       0u, 1u, &splatBarrier, 0u, nullptr, 0u, nullptr);

  push.hasNormalAtlas = baseFlags | (!s_tcHistoryValid ? 64u : 0u);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcResolvePipe);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcPipeLayout,
                          0u, 1u, &ds, 0u, nullptr);
  vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                     sizeof(push), &push);
  if (kTC_INDIRECT_DISPATCH_OPT && s_tcHistoryValid) {
    vkCmdDispatchIndirect(cmd, s_tcLightListBuffer,
                          TC_LIGHT_LIST_INDIRECT_OFFSET + 64ull);
  } else {
    vkCmdDispatch(cmd, (width + 15u) / 16u, (height + 15u) / 16u, 1u);
  }

  VkMemoryBarrier resolveStageBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  resolveStageBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  resolveStageBarrier.dstAccessMask =
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                       0u, 1u, &resolveStageBarrier, 0u, nullptr, 0u, nullptr);

  push.hasNormalAtlas = baseFlags | 128u;
  vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                     sizeof(push), &push);
  if (kTC_INDIRECT_DISPATCH_OPT) {
    vkCmdDispatchIndirect(cmd, s_tcLightListBuffer,
                          TC_LIGHT_LIST_INDIRECT_OFFSET + 48ull);
  } else {
    vkCmdDispatch(cmd, (width + 15u) / 16u, (height + 15u) / 16u, 1u);
  }

  VkMemoryBarrier outBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  outBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  outBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                             VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0u, 1u, &outBarrier, 0u, nullptr, 0u, nullptr);

  ++s_tcHistorySlot;
  s_tcHistoryValid = true;
  return false;
}

// 2026-12-16 Arch Opt: True Concurrent Wave-Graph for Hardcore Caustics &
// SHaRC-Resolve. Overlaps Mode 5 with Wave 1 (K2-SunB + Glossy + SHaRC-Update),
// Mode 2 + SHaRC-Resolve with Wave 2 (K2-Loc-NEE), and Mode 0 with Wave 3
// (K2-I-Trace). 100% bit-exact & barrier-minimal.
struct TcHardcoreWaveContext {
  bool active = false;
  VkDescriptorSet ds = VK_NULL_HANDLE;
  TranslucentCausticPush push{};
  uint32_t baseFlags = 0u;
  uint32_t width = 0u;
  uint32_t height = 0u;
};

// 2026-12-16 Batch 5: Enable full Wave-Graph concurrency (Caustic Mode5/2/0 +
// SHaRC-Resolve Wave 2 + Spatial||K2-I-Trace Wave 3) even when ReSTIR DI
// Spatial Pass is active.
static constexpr bool kRESTIR_WAVE3_OVERLAP_OPT = true;

static void prepareTranslucentCausticHardcoreWave(
    VkCommandBuffer cmd, uint32_t width, uint32_t height,
    bool alreadySyncedTransferFromCompute, TcHardcoreWaveContext &outCtx) {
  outCtx = TcHardcoreWaveContext{};
  const float strength = g_materialReflectCausticStrength.load();
  if (!kTC_USE_ANALYTIC_CUBE || strength < 1.5f ||
      (g_vptRestirSpatialActiveFrame && !kRESTIR_WAVE3_OVERLAP_OPT)) {
    return;
  }
  if (s_tcInitFailed || g_device == VK_NULL_HANDLE ||
      g_tlas == VK_NULL_HANDLE || g_cameraUboBuffer == VK_NULL_HANDLE ||
      g_sectionVertexAddressBuffer == VK_NULL_HANDLE ||
      g_atlasImageView == VK_NULL_HANDLE || g_atlasSampler == VK_NULL_HANDLE ||
      g_matReuseBuffer == VK_NULL_HANDLE || g_k2DirectView == VK_NULL_HANDLE ||
      g_rtOutputView == VK_NULL_HANDLE) {
    return;
  }

  ensureTranslucentCausticResources(width, height, false);
  if (s_tcPrepPipe == VK_NULL_HANDLE || s_tcNeuralSmsPipe == VK_NULL_HANDLE ||
      s_tcPipeLayout == VK_NULL_HANDLE || s_tcAccumBuffer == VK_NULL_HANDLE ||
      s_tcLightListBuffer == VK_NULL_HANDLE ||
      s_tcHistoryViews[0] == VK_NULL_HANDLE ||
      s_tcHistoryViews[1] == VK_NULL_HANDLE ||
      s_tcHistoryMetaViews[0] == VK_NULL_HANDLE ||
      s_tcHistoryMetaViews[1] == VK_NULL_HANDLE) {
    return;
  }

  const uint32_t ringIdx = s_tcHistorySlot & (TC_DESC_RING_SIZE - 1u);
  const uint32_t currSlot = s_tcHistorySlot & 1u;
  const uint32_t prevSlot = currSlot ^ 1u;
  VkDescriptorSet ds = s_tcDescSets[ringIdx];

  const bool hasNormal = (g_normalAtlasView != VK_NULL_HANDLE);
  const VkSampler normSampler = (g_pbrAtlasSampler != VK_NULL_HANDLE)
                                    ? g_pbrAtlasSampler
                                    : g_atlasSampler;
  const VkImageView normView = hasNormal ? g_normalAtlasView : g_atlasImageView;
  const bool hasVli = (g_vliPageTableBuffer != VK_NULL_HANDLE &&
                       g_vptEmitterIndexBuffer != VK_NULL_HANDLE);
  const VkBuffer pageTableBuf =
      hasVli ? g_vliPageTableBuffer : s_tcLightListBuffer;
  const VkBuffer emitterIndexBuf =
      hasVli ? g_vptEmitterIndexBuffer : s_tcLightListBuffer;
  const bool hasDynamic =
      g_dynamicLightBuffer != VK_NULL_HANDLE && g_dynamicLightUpload.count > 0u;
  const bool hasHandoff = g_k1LandingBuffer != VK_NULL_HANDLE &&
                          g_glassHandoffBuffer != VK_NULL_HANDLE &&
                          g_k1LandingSlots == g_matReuseSlots &&
                          g_glassHandoffSlots == g_matReuseSlots &&
                          g_glassHandoffWidth == width &&
                          g_glassHandoffHeight == height;

  TcDescSignature curSig{};
  curSig.tlas = g_tlas;
  curSig.cam = g_cameraUboBuffer;
  curSig.vert = g_sectionVertexAddressBuffer;
  curSig.blockView = g_atlasImageView;
  curSig.blockSampler = g_atlasSampler;
  curSig.normView = normView;
  curSig.normSampler = normSampler;
  curSig.matReuse = g_matReuseBuffer;
  curSig.accum = s_tcAccumBuffer;
  curSig.k2Direct = g_k2DirectView;
  curSig.pageTable = pageTableBuf;
  curSig.rtOut = g_rtOutputView;
  curSig.emitterIdx = emitterIndexBuf;
  curSig.lightList = s_tcLightListBuffer;
  curSig.prevHist = s_tcHistoryViews[prevSlot];
  curSig.currHist = s_tcHistoryViews[currSlot];
  curSig.prevMeta = s_tcHistoryMetaViews[prevSlot];
  curSig.currMeta = s_tcHistoryMetaViews[currSlot];
  curSig.dynamic = hasDynamic ? g_dynamicLightBuffer : s_tcLightListBuffer;
  curSig.landing = hasHandoff ? g_k1LandingBuffer : g_matReuseBuffer;
  curSig.handoff = hasHandoff ? g_glassHandoffBuffer : g_matReuseBuffer;

  if (!(s_tcDescSigs[ringIdx] == curSig)) {
    VkWriteDescriptorSetAccelerationStructureKHR asInfo{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    asInfo.accelerationStructureCount = 1u;
    asInfo.pAccelerationStructures = &g_tlas;

    VkDescriptorBufferInfo camInfo{g_cameraUboBuffer, 0u, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo vertInfo{g_sectionVertexAddressBuffer, 0u,
                                    VK_WHOLE_SIZE};
    VkDescriptorImageInfo blockInfo{g_atlasSampler, g_atlasImageView,
                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo normInfo{normSampler, normView,
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo matReuseInfo{g_matReuseBuffer, 0u, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo accumInfo{s_tcAccumBuffer, 0u, VK_WHOLE_SIZE};
    VkDescriptorImageInfo k2DirectInfo{VK_NULL_HANDLE, g_k2DirectView,
                                       VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo pageTableInfo{pageTableBuf, 0u, VK_WHOLE_SIZE};
    VkDescriptorImageInfo rtOutInfo{VK_NULL_HANDLE, g_rtOutputView,
                                    VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo emitterIndexInfo{emitterIndexBuf, 0u, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo lightListInfo{s_tcLightListBuffer, 0u,
                                         VK_WHOLE_SIZE};
    VkDescriptorImageInfo prevHistInfo{
        VK_NULL_HANDLE, s_tcHistoryViews[prevSlot], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo currHistInfo{
        VK_NULL_HANDLE, s_tcHistoryViews[currSlot], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo prevHistMetaInfo{VK_NULL_HANDLE,
                                           s_tcHistoryMetaViews[prevSlot],
                                           VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo currHistMetaInfo{VK_NULL_HANDLE,
                                           s_tcHistoryMetaViews[currSlot],
                                           VK_IMAGE_LAYOUT_GENERAL};

    VkDescriptorBufferInfo extra[3] = {{curSig.dynamic, 0u, VK_WHOLE_SIZE},
                                       {curSig.landing, 0u, VK_WHOLE_SIZE},
                                       {curSig.handoff, 0u, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet writes[19]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 &asInfo,
                 ds,
                 0u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
                 nullptr,
                 nullptr,
                 nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 1u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                 nullptr,
                 &camInfo,
                 nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 2u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                 nullptr,
                 &vertInfo,
                 nullptr};
    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 3u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &blockInfo,
                 nullptr,
                 nullptr};
    writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 4u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &normInfo,
                 nullptr,
                 nullptr};
    writes[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 5u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                 nullptr,
                 &matReuseInfo,
                 nullptr};
    writes[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 6u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                 nullptr,
                 &accumInfo,
                 nullptr};
    writes[7] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 7u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 &k2DirectInfo,
                 nullptr,
                 nullptr};
    writes[8] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 8u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                 nullptr,
                 &pageTableInfo,
                 nullptr};
    writes[9] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 ds,
                 9u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 &rtOutInfo,
                 nullptr,
                 nullptr};
    writes[10] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  ds,
                  10u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                  nullptr,
                  &emitterIndexInfo,
                  nullptr};
    writes[11] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  ds,
                  11u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                  nullptr,
                  &lightListInfo,
                  nullptr};
    writes[12] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  ds,
                  12u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                  &prevHistInfo,
                  nullptr,
                  nullptr};
    writes[13] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  ds,
                  13u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                  &currHistInfo,
                  nullptr,
                  nullptr};
    writes[14] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  ds,
                  14u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                  &prevHistMetaInfo,
                  nullptr,
                  nullptr};
    writes[15] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  ds,
                  15u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                  &currHistMetaInfo,
                  nullptr,
                  nullptr};
    for (uint32_t i = 0u; i < 3u; ++i) {
      writes[16 + i] = writes[11];
      writes[16 + i].dstBinding = 16u + i;
      writes[16 + i].pBufferInfo = &extra[i];
    }
    vkUpdateDescriptorSets(g_device, 19u, writes, 0u, nullptr);
    s_tcDescSigs[ringIdx] = curSig;
  }

  const bool hasVliEmitters =
      hasVli && (g_vptTotalEmitterCount.load(std::memory_order_relaxed) > 0u);
  const bool hasLocalEmitters = hasVliEmitters || hasDynamic;
  const uint32_t baseFlags =
      (hasNormal ? 1u : 0u) | (hasLocalEmitters ? 2u : 0u) |
      (hasDynamic ? 256u : 0u) | (hasHandoff ? 512u : 0u) |
      (hasVliEmitters ? 1024u : 0u) | (hasVli ? 2048u : 0u) | 32u;

  constexpr uint32_t tcBandSamples = 160u * 16384u;
  outCtx.active = true;
  outCtx.ds = ds;
  outCtx.baseFlags = baseFlags;
  outCtx.width = width;
  outCtx.height = height;
  outCtx.push.fullW = width;
  outCtx.push.fullH = height;
  outCtx.push.halfW = s_tcHalfWidth;
  outCtx.push.halfH = s_tcHalfHeight;
  outCtx.push.matReuseSlots = std::max(1u, g_matReuseSlots);
  outCtx.push.hasNormalAtlas = baseFlags;
  outCtx.push.strength = std::clamp(strength, 0.0f, 2.0f);
  outCtx.push.emitterExtent = float(3u * tcBandSamples);

  if (!alreadySyncedTransferFromCompute) {
    VkMemoryBarrier preFill{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    preFill.srcAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
        VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    preFill.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_TRANSFER_BIT |
                             VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u, &preFill, 0u,
                         nullptr, 0u, nullptr);
  }

  vkCmdFillBuffer(cmd, s_tcLightListBuffer, 0u,
                  TC_LIGHT_LIST_HEADER_CLEAR_BYTES, 0u);
  vkCmdFillBuffer(cmd, s_tcLightListBuffer, TC_LIGHT_LIST_INDIRECT_OFFSET,
                  TC_LIGHT_LIST_INDIRECT_BYTES, 0u);
  if (!s_tcNeuralGuideValid) {
    vkCmdFillBuffer(cmd, s_tcAccumBuffer, 0u, 4ull * 1024ull * 1024ull, 0u);
    vkCmdFillBuffer(cmd, s_tcLightListBuffer, TC_LIGHT_LIST_PERSISTENT_OFFSET,
                    TC_LIGHT_LIST_PERSISTENT_BYTES, 0u);
  }
}

static void recordTcHardcoreMode5(VkCommandBuffer cmd,
                                  TcHardcoreWaveContext &ctx) {
  if (!ctx.active)
    return;
  ScopedVkDebugLabel lbl(cmd, "Caustic-Mode5-PortalProj");
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcPrepPipe);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcPipeLayout,
                          0u, 1u, &ctx.ds, 0u, nullptr);
  ctx.push.hasNormalAtlas = ctx.baseFlags | (5u << 2u);
  vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                     sizeof(ctx.push), &ctx.push);
  vkCmdDispatch(cmd, 4u, 4u, 1u);
}

static void recordTcHardcoreMode2(VkCommandBuffer cmd,
                                  TcHardcoreWaveContext &ctx) {
  if (!ctx.active)
    return;
  ScopedVkDebugLabel lbl(cmd, "Caustic-Mode2-LightBoxCompact");
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcPrepPipe);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcPipeLayout,
                          0u, 1u, &ctx.ds, 0u, nullptr);
  ctx.push.hasNormalAtlas = ctx.baseFlags | (2u << 2u);
  vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                     sizeof(ctx.push), &ctx.push);
  vkCmdDispatch(cmd, 1u, 1u, 1u);
}

static void recordTcHardcoreMode0(VkCommandBuffer cmd,
                                  TcHardcoreWaveContext &ctx) {
  if (!ctx.active)
    return;
  ScopedVkDebugLabel lbl(cmd, "Caustic-Mode0-ForwardGuidedSMS");
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcNeuralSmsPipe);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_tcPipeLayout,
                          0u, 1u, &ctx.ds, 0u, nullptr);
  ctx.push.hasNormalAtlas = ctx.baseFlags | (0u << 2u);
  vkCmdPushConstants(cmd, s_tcPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                     sizeof(ctx.push), &ctx.push);
  vkCmdDispatchIndirect(cmd, s_tcLightListBuffer,
                        TC_LIGHT_LIST_INDIRECT_OFFSET + 32ull);
  s_tcNeuralGuideValid = true;
  ++s_tcHistorySlot;
  s_tcHistoryValid = true;
}

std::function<void()> prepareK1K2SbtUpload() {
  const bool k2Split = k2DirectIndirectSplitEnabled();
  // ④ K2-D 再拆分：三腿 SUN/LOC/I（ORION_K2_SPLIT2=0 回退 ③ 两腿 D/I）
  const bool k2Three = k2Split && k2ThreeSplitEnabled();
  // ⑤ K2-SUN 再拆分：四腿 SUNA/SUNB/LOC/I（ORION_K2_SPLIT3=0 回退 ④ 三腿）
  const bool k2Four = k2Three && k2FourSplitEnabled();
  const bool k2TransportReady =
      k2Four    ? (g_k2sunAPipeline != VK_NULL_HANDLE &&
                   g_k2WaterPipeline != VK_NULL_HANDLE &&
                   g_k2sunBPipeline != VK_NULL_HANDLE &&
                   g_k2locNeePipeline != VK_NULL_HANDLE &&
                   g_k2locGlossyPipeline != VK_NULL_HANDLE &&
                   g_k2iPipeline != VK_NULL_HANDLE)
      : k2Three ? (g_k2sunPipeline != VK_NULL_HANDLE &&
                   g_k2locPipeline != VK_NULL_HANDLE &&
                   g_k2iPipeline != VK_NULL_HANDLE)
      : k2Split
          ? (g_k2dPipeline != VK_NULL_HANDLE && g_k2iPipeline != VK_NULL_HANDLE)
          : (g_k2Pipeline != VK_NULL_HANDLE);
  if ((g_k1Pipeline != VK_NULL_HANDLE && g_k1GlassPipeline != VK_NULL_HANDLE &&
       k2TransportReady) ||
      g_k1K2PipelineFailed) {
    return {};
  }
  if (!k1k2SplitEnabled()) {
    return {};
  }
  if (g_rayTracingPipelineLayout == VK_NULL_HANDLE ||
      g_handleSizeAligned == 0u) {
    return {};
  }

  std::cerr << "[K1/K2] 开始创建 K1/K2 拆分管线（驱动编译着色器，可能阻塞数秒）"
            << std::endl;

  try {
    // SER 选择条件与 Device.cpp 主管线同源（serShaderVariantWanted()：env +
    // 特性， 2026-11-07 起不再额外要求硬件重排提示，见 Settings.cpp 的说明）
    // 二分开关（2026-11-05 设备丢失排查）：ORION_K1K2_NO_SER=1 强制 plain
    const bool k1k2NoSer = []() {
      const char *raw = std::getenv("ORION_K1K2_NO_SER");
      return raw != nullptr && raw[0] != '\0' && raw[0] != '0';
    }();
    const bool serShaderRequested = !k1k2NoSer && serShaderVariantWanted();
    auto loadRgen = [serShaderRequested](const char *serPath,
                                         const char *plainPath) {
      if (serShaderRequested) {
        try {
          return loadSpv(serPath);
        } catch (const std::exception &) {
          RTLog(std::string("[K1/K2] ser spv 加载失败，回退 plain: ") +
                serPath);
        }
      }
      return loadSpv(plainPath);
    };
    // 2026-11-27 (Batch AI): Per-leg SER assignment:
    //   Coherent primary / visibility-only legs (k1, k2sunB, k2loc_nee) ->
    //   plain Divergent shading legs (k1_glass, k2sunA, k2loc_glossy, k2i) ->
    //   fused-only SER
    auto k1Code = loadSpv("shaders/rt_test_k1.rgen.spv");
    auto k1GlassCode = loadRgen("shaders/rt_test_k1_glass_ser.rgen.spv",
                                "shaders/rt_test_k1_glass.rgen.spv");
    // 2026-11-05 设备丢失二分：ORION_K2_VARIANT=1 → nocall 桩版（不执行
    // callable）；=2 → B① 内联材质版（D1 之前的 k2 spv，基线 32d637b6）。
    // 两个诊断变体不分 SER；=0/未设走正常 D1 双变体。
    const int k2Variant = []() {
      const char *raw = std::getenv("ORION_K2_VARIANT");
      if (raw == nullptr || raw[0] == '\0') {
        return 0;
      }
      return raw[0] == '1' ? 1 : (raw[0] == '2' ? 2 : 0);
    }();
    RTLog("[K1/K2] ORION_K2_VARIANT=" + std::to_string(k2Variant));
    const bool k2SerProbe = []() {
      const char *raw = std::getenv("ORION_K2_SER_PROBE");
      return raw != nullptr && raw[0] != '\0' && raw[0] != '0';
    }();
    auto k2dCode = (k2Split && !k2Three)
                       ? loadRgen("shaders/rt_test_k2d_ser.rgen.spv",
                                  "shaders/rt_test_k2d.rgen.spv")
                       : std::vector<uint8_t>{};
    auto k2iCode = k2Split ? loadRgen("shaders/rt_test_k2i_ser.rgen.spv",
                                      "shaders/rt_test_k2i.rgen.spv")
                           : std::vector<uint8_t>{};
    auto k2sunCode = k2Three && !k2Four
                         ? loadRgen("shaders/rt_test_k2sun_ser.rgen.spv",
                                    "shaders/rt_test_k2sun.rgen.spv")
                         : std::vector<uint8_t>{};
    auto k2sunACode = k2Four ? loadRgen("shaders/rt_test_k2sunA_ser.rgen.spv",
                                        "shaders/rt_test_k2sunA.rgen.spv")
                             : std::vector<uint8_t>{};
    auto k2WaterCode = k2Four ? loadRgen("shaders/rt_test_k2water_ser.rgen.spv",
                                         "shaders/rt_test_k2water.rgen.spv")
                              : std::vector<uint8_t>{};
    auto k2sunBCode = k2Four ? loadSpv("shaders/rt_test_k2sunB.rgen.spv")
                             : std::vector<uint8_t>{};
    auto k2locCode = (k2Three && !k2Four)
                         ? loadRgen("shaders/rt_test_k2loc_ser.rgen.spv",
                                    "shaders/rt_test_k2loc.rgen.spv")
                         : std::vector<uint8_t>{};
    auto k2locNeeCode = k2Four ? loadSpv("shaders/rt_test_k2loc_nee.rgen.spv")
                               : std::vector<uint8_t>{};
    auto k2locGlossyCode =
        k2Four ? loadRgen("shaders/rt_test_k2loc_glossy_ser.rgen.spv",
                          "shaders/rt_test_k2loc_glossy.rgen.spv")
               : std::vector<uint8_t>{};
    if (k2SerProbe && k2Split) {
      auto fnv32 = [](const std::vector<uint8_t> &b) {
        uint32_t h = 0x811c9dc5u;
        for (uint8_t c : b) {
          h = (h ^ c) * 0x01000193u;
        }
        return h;
      };
      char buf[160]{};
      std::snprintf(
          buf, sizeof(buf),
          "[K2SERPROBE] k2d bytes=%zu fnv=%08x | k2i bytes=%zu fnv=%08x",
          k2dCode.size(), fnv32(k2dCode), k2iCode.size(), fnv32(k2iCode));
      RTLog(buf);
    }
    auto k2Code =
        k2Split          ? std::vector<uint8_t>{}
        : k2Variant == 1 ? loadSpv("shaders/rt_test_k2_nocall.rgen.spv")
        : k2Variant == 2 ? loadSpv("shaders/rt_test_k2_inline.rgen.spv")
                         : loadRgen("shaders/rt_test_k2_ser.rgen.spv",
                                    "shaders/rt_test_k2.rgen.spv");
    // B①：K1 的主命中组用极简 primary rchit（仅落身份+MV）；K1 次级射线用
    // k1Chit；K2 与玻璃命中组用全功能版。
    auto chit = loadSpv("shaders/rt_test.rchit.spv");
    auto k1Chit = loadSpv("shaders/rt_test_k1.rchit.spv");
    auto k1PrimaryChit = loadSpv("shaders/rt_test_k1_primary.rchit.spv");
    auto visDummyChit = loadSpv("shaders/rt_vis_dummy.rchit.spv");
    auto visOnlyMiss = loadSpv("shaders/rt_vis_only.rmiss.spv");
    auto secondaryGiChit = loadSpv("shaders/rt_secondary_gi.rchit.spv");
    // 2026-12-26 (§153): Slim K1-Glass translucent rchit (~86 KB vs 143.4 KB
    // rt_test_translucent.rchit.spv; strips 48-step POM/normal-map/rain-ripple
    // dead code since all K1-Glass rays set RT_STATE_GI_NO_POM_BIT, while
    // preserving exact k1LandingRay identity handoff + AGENTS.md #11 glass
    // materialId precision). Rollback: set kK1_GLASS_SLIM_PIPELINE_OPT = false.
    static constexpr bool kK1_GLASS_SLIM_PIPELINE_OPT = true;
    auto k1GlassTranslucentChit =
        kK1_GLASS_SLIM_PIPELINE_OPT
            ? loadSpv("shaders/rt_k1_glass_translucent.rchit.spv")
            : std::vector<uint8_t>{};
    auto miss = loadSpv("shaders/rt_test.rmiss.spv");
    auto nocloudMiss = loadSpv("shaders/rt_test_nocloud.rmiss.spv");
    // 2026-12-31 Batch 10: 100% lossless ~30 KB secondary reflection/glass miss
    // (replaces 315.5 KB full primary sky rmiss on k1-glass & k2loc-glossy).
    // Rollback: set kREFL_SLIM_RMISS_OPT = false.
    static constexpr bool kREFL_SLIM_RMISS_OPT = true;
    auto reflSlimMiss = kREFL_SLIM_RMISS_OPT
                            ? loadSpv("shaders/rt_refl_slim.rmiss.spv")
                            : std::vector<uint8_t>{};
    auto ahit = loadSpv("shaders/rt_test.rahit.spv");
    auto secondaryAhit = loadSpv("shaders/rt_secondary.rahit.spv");
    auto translucentChit = loadSpv("shaders/rt_test_translucent.rchit.spv");
    auto translucentAhit = loadSpv("shaders/rt_test_translucent.rahit.spv");
    auto secondaryTranslucentAhit =
        loadSpv("shaders/rt_secondary_translucent.rahit.spv");
    // D1：材质 callable（仅非拆分的单发 K2 挂；所有 k2Split 档都走内联
    // ORION_K2_MATERIAL_INLINE，绝不调 executeCallableEXT，摘掉 145 KB 死模块与
    // SBT 槽位）
    const bool includeMaterialCallable = !k2Split;
    auto materialCode = includeMaterialCallable
                            ? loadSpv("shaders/rt_test_material.spv")
                            : std::vector<uint8_t>{};

    VkShaderModule mods[18]{};
    const char *entry = "main";
    VkShaderModuleCreateInfo mci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    auto makeModule = [&](const std::vector<uint8_t> &code,
                          VkShaderModule &out) {
      mci.codeSize = code.size();
      mci.pCode = reinterpret_cast<const uint32_t *>(code.data());
      check(vkCreateShaderModule(g_device, &mci, nullptr, &out),
            "Failed to create K1/K2 shader module");
    };
    makeModule(k1Code, mods[0]);
    makeModule(k1GlassCode, mods[14]);
    if (k2Four) {
      // Batch U + AJ: SUNA / WATER / SUNB / LOC_NEE / LOC_GLOSSY / K2I
      makeModule(k2sunACode, mods[9]);
      makeModule(k2WaterCode, mods[17]);
      makeModule(k2sunBCode, mods[10]);
      makeModule(k2locNeeCode, mods[15]);
      makeModule(k2locGlossyCode, mods[16]);
      makeModule(k2iCode, mods[12]);
    } else if (k2Three) {
      makeModule(k2sunCode, mods[9]);
      makeModule(k2locCode, mods[10]);
      makeModule(k2iCode, mods[11]);
    } else if (k2Split) {
      makeModule(k2dCode, mods[9]);
      makeModule(k2iCode, mods[10]);
    } else {
      makeModule(k2Code, mods[1]);
    }
    makeModule(chit, mods[2]);
    makeModule(k1Chit, mods[3]);
    VkShaderModule k1PrimaryChitMod = VK_NULL_HANDLE;
    makeModule(k1PrimaryChit, k1PrimaryChitMod);
    VkShaderModule visDummyChitMod = VK_NULL_HANDLE;
    makeModule(visDummyChit, visDummyChitMod);
    VkShaderModule visOnlyMissMod = VK_NULL_HANDLE;
    makeModule(visOnlyMiss, visOnlyMissMod);
    VkShaderModule secondaryGiChitMod = VK_NULL_HANDLE;
    makeModule(secondaryGiChit, secondaryGiChitMod);
    VkShaderModule k1GlassTranslucentChitMod = VK_NULL_HANDLE;
    if (kK1_GLASS_SLIM_PIPELINE_OPT) {
      makeModule(k1GlassTranslucentChit, k1GlassTranslucentChitMod);
    }
    makeModule(miss, mods[4]);
    makeModule(ahit, mods[5]);
    VkShaderModule secondaryAhitMod = VK_NULL_HANDLE;
    makeModule(secondaryAhit, secondaryAhitMod);
    makeModule(translucentChit, mods[6]);
    makeModule(translucentAhit, mods[7]);
    VkShaderModule secondaryTranslucentAhitMod = VK_NULL_HANDLE;
    makeModule(secondaryTranslucentAhit, secondaryTranslucentAhitMod);
    if (includeMaterialCallable) {
      makeModule(materialCode, mods[8]);
    }
    makeModule(nocloudMiss, mods[13]);
    VkShaderModule reflSlimMissMod = VK_NULL_HANDLE;
    if (kREFL_SLIM_RMISS_OPT && !reflSlimMiss.empty()) {
      makeModule(reflSlimMiss, reflSlimMissMod);
    }

    // 每条管线的 stage 0 换成自己的 rgen；stage 1（主命中组 chit）K1 用精简版；
    // stage 6 = 材质 callable（仅单发 K2 启用，k2Split 全部走内联材质）
    const uint32_t stageCount = includeMaterialCallable ? 7u : 6u;
    const uint32_t groupCount = includeMaterialCallable ? 6u : 5u;
    VkPipelineShaderStageCreateInfo stages1[7]{};
    VkPipelineShaderStageCreateInfo stages2[7]{};
    const VkShaderStageFlagBits stageKinds[7] = {
        VK_SHADER_STAGE_RAYGEN_BIT_KHR,
        VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR,
        VK_SHADER_STAGE_MISS_BIT_KHR,
        VK_SHADER_STAGE_ANY_HIT_BIT_KHR,
        VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR,
        VK_SHADER_STAGE_ANY_HIT_BIT_KHR,
        VK_SHADER_STAGE_CALLABLE_BIT_KHR};
    const uint32_t stageModules[7] = {0u, 2u, 4u, 5u, 6u, 7u, 8u};
    for (uint32_t i = 0u; i < stageCount; ++i) {
      stages1[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages1[i].stage = stageKinds[i];
      stages1[i].module = mods[stageModules[i]];
      stages1[i].pName = entry;
      stages2[i] = stages1[i];
    }
    // 传输管线 rgen：默认 = K2 单发；拆分 = 先 K2-D 后 K2-I（创建前切换）
    stages2[0].module = k2Split ? mods[9] : mods[1];
    // 主命中组（含水）走精简 chit；玻璃命中组（stage 4/5）两条管线共用全功能版
    stages1[1].module = mods[3];

    VkRayTracingShaderGroupCreateInfoKHR groups[6]{};
    groups[0].sType =
        VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
    groups[0].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
    groups[0].generalShader = 0u;
    groups[0].closestHitShader = VK_SHADER_UNUSED_KHR;
    groups[0].anyHitShader = VK_SHADER_UNUSED_KHR;
    groups[0].intersectionShader = VK_SHADER_UNUSED_KHR;
    groups[1] = groups[0];
    groups[1].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
    groups[1].generalShader = VK_SHADER_UNUSED_KHR;
    groups[1].closestHitShader = 1u;
    groups[1].anyHitShader = 3u;
    groups[2] = groups[0];
    groups[2].generalShader = 2u;
    groups[3] = groups[1];
    groups[3].closestHitShader = 4u;
    groups[3].anyHitShader = 5u;
    groups[4] = groups[1];
    if (includeMaterialCallable) {
      // D1：材质 callable 组（general = stage 6）
      groups[5] = groups[0];
      groups[5].generalShader = 6u;
    }

    VkRayTracingPipelineCreateInfoKHR pci{
        VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR};
    pci.stageCount = stageCount;
    pci.pStages = stages1;
    pci.groupCount = groupCount;
    pci.pGroups = groups;
    pci.maxPipelineRayRecursionDepth = 1u;
    pci.layout = g_rayTracingPipelineLayout;
    if (g_ommNativeEnabled) {
      pci.flags |= VK_PIPELINE_CREATE_RAY_TRACING_OPACITY_MICROMAP_BIT_EXT;
    }

    if (OrionPipelineStatsCaptureEnabled()) {
      pci.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    }

    VkPipelineShaderStageCreateInfo k1Stages[8]{};
    for (uint32_t i = 0u; i < stageCount; ++i) {
      k1Stages[i] = stages1[i];
    }
    const uint32_t k1PrimaryStageIdx = stageCount;
    k1Stages[k1PrimaryStageIdx].sType =
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    k1Stages[k1PrimaryStageIdx].stage = VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR;
    k1Stages[k1PrimaryStageIdx].module = k1PrimaryChitMod;
    k1Stages[k1PrimaryStageIdx].pName = entry;
    const uint32_t k1StageCount = stageCount + 1u;

    VkRayTracingShaderGroupCreateInfoKHR k1Groups[7]{};
    for (uint32_t i = 0u; i < groupCount; ++i) {
      k1Groups[i] = groups[i];
    }
    const uint32_t k1PrimaryGroupIdx = groupCount;
    k1Groups[k1PrimaryGroupIdx] = groups[1];
    k1Groups[k1PrimaryGroupIdx].closestHitShader = k1PrimaryStageIdx;
    const uint32_t k1GroupCount = groupCount + 1u;

    VkRayTracingPipelineCreateInfoKHR k1Pci = pci;
    k1Pci.stageCount = k1StageCount;
    k1Pci.pStages = k1Stages;
    k1Pci.groupCount = k1GroupCount;
    k1Pci.pGroups = k1Groups;

    RTLogFlushed("[K1/K2] leg 1/6 k1-primary compiling...");
    check(OrionCreateRayTracingPipelineTimed("k1-primary", 1u, &k1Pci,
                                             getSharedPipelineCache(),
                                             &g_k1Pipeline),
          "Failed to create K1 RT pipeline");
    OrionLogPipelineStats("k1-primary", g_k1Pipeline);

    // Batch U + AM-2 + 2026-12-09 Caustica Build->Fill: K1-Glass 独立稀疏腿
    // 携带 k1PrimaryGroupIdx (rt_test_k1_primary.rchit)
    // 供透射末端直接落五元组身份， 反射次级射线仍走 sbtRecordOffset=0
    // (rt_secondary_gi.rchit)。
    VkPipelineShaderStageCreateInfo k1GlassStages[8]{};
    for (uint32_t i = 0u; i < k1StageCount; ++i) {
      k1GlassStages[i] = k1Stages[i];
    }
    k1GlassStages[0].module = mods[14];
    k1GlassStages[1].module = secondaryGiChitMod;
    if (kREFL_SLIM_RMISS_OPT && reflSlimMissMod != VK_NULL_HANDLE) {
      k1GlassStages[2].module = reflSlimMissMod;
    }
    // 2026-12-31 Batch 10: k1-glass only traces secondary refraction/reflection rays
    // (never RT_PURPOSE_PRIMARY_SKY), so switch to secondaryAhitMod / secondaryTranslucentAhitMod.
    // Rollback: set kK1_GLASS_SEC_AHIT_OPT = false.
    static constexpr bool kK1_GLASS_SEC_AHIT_OPT = true;
    if (kK1_GLASS_SEC_AHIT_OPT) {
      k1GlassStages[3].module = secondaryAhitMod;
      k1GlassStages[5].module = secondaryTranslucentAhitMod;
    }
    if (kK1_GLASS_SLIM_PIPELINE_OPT &&
        k1GlassTranslucentChitMod != VK_NULL_HANDLE) {
      k1GlassStages[4].module = k1GlassTranslucentChitMod;
    }
    {
      RTLogFlushed("[K1/K2] leg k1-glass compiling...");
      VkRayTracingPipelineCreateInfoKHR glassPci = k1Pci;
      glassPci.pStages = k1GlassStages;
      VkResult rGlass = OrionCreateRayTracingPipelineTimed(
          "k1-glass", 1u, &glassPci, getSharedPipelineCache(),
          &g_k1GlassPipeline);
      if (g_k1GlassPipeline == VK_NULL_HANDLE && serShaderRequested) {
        vkDestroyShaderModule(g_device, mods[14], nullptr);
        makeModule(loadSpv("shaders/rt_test_k1_glass.rgen.spv"), mods[14]);
        k1GlassStages[0].module = mods[14];
        RTLog("[K1/K2] k1-glass SER 档创建失败，降级 plain 重建");
        rGlass = OrionCreateRayTracingPipelineTimed(
            "k1-glass-plain", 1u, &glassPci, getSharedPipelineCache(),
            &g_k1GlassPipeline);
      }
      if (g_k1GlassPipeline == VK_NULL_HANDLE) {
        check(rGlass, "Failed to create k1-glass RT pipeline");
      }
      OrionLogPipelineStats("k1-glass", g_k1GlassPipeline);
    }

    if (k2Split) {
      pci.pStages = stages2;
      auto tryCreateSplit = [&](const char *tag, VkPipelineCache cache,
                                VkPipeline *out) -> VkResult {
        VkRayTracingPipelineCreateInfoKHR p = pci;
        p.pStages = stages2;
        return OrionCreateRayTracingPipelineTimed(tag, 1u, &p, cache, out);
      };
      if (k2Three) {
        struct K2LegDef {
          const char *tag;
          const char *plainSpv;
          VkShaderModule *mod;
          VkPipeline *out;
          VkShaderModule opaqueChit;
          VkShaderModule missMod;
          VkShaderModule translucentChit;
          VkShaderModule opaqueAhit;
          VkShaderModule translucentAhit;
        };
        // 2026-12-25 (§147): K2-Water slim pipeline — above-water reflections
        // already set RT_STATE_GI_SKIP_CLOUDS_BIT | NO_SUN_DISK | NO_SUN_GLOW
        // and RT_STATE_GI_NO_POM_BIT, so mods[13] (15.9KB nocloud rmiss) +
        // secondaryGiChitMod (85.9KB unified hit) replace 395KB of dead
        // volumetric-cloud/End-orb rmiss + POM translucent rchit (-293KB,
        // -74%). Rollback: set kK2_WATER_SLIM_PIPELINE_OPT = false.
        static constexpr bool kK2_WATER_SLIM_PIPELINE_OPT = true;
        const K2LegDef k2LegsFour[] = {
            {"k2sunA-direct", "shaders/rt_test_k2sunA.rgen.spv", &mods[9],
             &g_k2sunAPipeline, mods[2], mods[4], mods[6], mods[5], mods[7]},
            {"k2-water", "shaders/rt_test_k2water.rgen.spv", &mods[17],
             &g_k2WaterPipeline, secondaryGiChitMod,
             kK2_WATER_SLIM_PIPELINE_OPT ? mods[13] : mods[4],
             kK2_WATER_SLIM_PIPELINE_OPT ? secondaryGiChitMod : mods[6],
             secondaryAhitMod, secondaryTranslucentAhitMod},
            {"k2sunB-direct", "shaders/rt_test_k2sunB.rgen.spv", &mods[10],
             &g_k2sunBPipeline, visDummyChitMod, mods[13], visDummyChitMod,
             secondaryAhitMod, secondaryTranslucentAhitMod},
            {"k2loc-nee", "shaders/rt_test_k2loc_nee.rgen.spv", &mods[15],
             &g_k2locNeePipeline, visDummyChitMod, visOnlyMissMod,
             visDummyChitMod, secondaryAhitMod, secondaryTranslucentAhitMod},
            {"k2loc-glossy", "shaders/rt_test_k2loc_glossy.rgen.spv", &mods[16],
             &g_k2locGlossyPipeline, secondaryGiChitMod,
             (kREFL_SLIM_RMISS_OPT && reflSlimMissMod != VK_NULL_HANDLE)
                 ? reflSlimMissMod
                 : mods[4],
             secondaryGiChitMod, secondaryAhitMod, secondaryTranslucentAhitMod},
            {"k2i-indirect", "shaders/rt_test_k2i.rgen.spv", &mods[12],
             &g_k2iPipeline, secondaryGiChitMod, mods[13], secondaryGiChitMod,
             secondaryAhitMod, secondaryTranslucentAhitMod},
        };
        const K2LegDef k2LegsThree[] = {
            {"k2sun-direct", "shaders/rt_test_k2sun.rgen.spv", &mods[9],
             &g_k2sunPipeline, mods[2], mods[4], mods[6], mods[5], mods[7]},
            {"k2loc-local", "shaders/rt_test_k2loc.rgen.spv", &mods[10],
             &g_k2locPipeline, mods[2], mods[4], mods[6], mods[5], mods[7]},
            {"k2i-indirect", "shaders/rt_test_k2i.rgen.spv", &mods[11],
             &g_k2iPipeline, secondaryGiChitMod, mods[13], secondaryGiChitMod,
             secondaryAhitMod, secondaryTranslucentAhitMod},
        };
        const K2LegDef *k2Legs = k2Four ? k2LegsFour : k2LegsThree;
        const uint32_t k2LegCountCreate = k2Four ? 6u : 3u;
        for (uint32_t legIdx = 0u; legIdx < k2LegCountCreate; ++legIdx) {
          const K2LegDef &leg = k2Legs[legIdx];
          RTLogFlushed(std::string("[K1/K2] leg ") +
                       std::to_string(legIdx + 2u) + "/" +
                       (k2Four ? "7" : "4") + " " + leg.tag + " compiling...");
          stages2[0].module = *leg.mod;
          stages2[1].module = leg.opaqueChit;
          stages2[2].module = leg.missMod;
          stages2[3].module = leg.opaqueAhit;
          stages2[4].module = leg.translucentChit;
          stages2[5].module = leg.translucentAhit;
          VkResult r =
              tryCreateSplit(leg.tag, getSharedPipelineCache(), leg.out);
          if (*leg.out == VK_NULL_HANDLE && serShaderRequested) {
            vkDestroyShaderModule(g_device, *leg.mod, nullptr);
            makeModule(loadSpv(leg.plainSpv), *leg.mod);
            stages2[0].module = *leg.mod;
            RTLog(std::string("[K1/K2] ") + leg.tag +
                  " SER 档创建失败，降级 plain 重建");
            r = tryCreateSplit((std::string(leg.tag) + "-plain").c_str(),
                               getSharedPipelineCache(), leg.out);
          }
          if (*leg.out == VK_NULL_HANDLE) {
            check(r,
                  (std::string("Failed to create ") + leg.tag + " RT pipeline")
                      .c_str());
          }
        }
        stages2[3].module = mods[5];
        stages2[5].module = mods[7];
      } else {
        VkResult k2dR = tryCreateSplit("k2d-direct", getSharedPipelineCache(),
                                       &g_k2dPipeline);
        if (k2dR != VK_SUCCESS && k2SerProbe) {
          char buf[192]{};
          std::snprintf(buf, sizeof(buf),
                        "[K2SERPROBE] k2d 主尝试 result=%d "
                        "stageCount=7 groupCount=6 flags=0x%x recursion=%u "
                        "layout=%p cache=%p",
                        static_cast<int>(k2dR), pci.flags,
                        pci.maxPipelineRayRecursionDepth,
                        reinterpret_cast<void *>(pci.layout),
                        reinterpret_cast<void *>(getSharedPipelineCache()));
          RTLog(buf);
          VkResult rNocache = tryCreateSplit("k2d-probe-nocache",
                                             VK_NULL_HANDLE, &g_k2dPipeline);
          RTLog(std::string("[K2SERPROBE] k2d nocache result=") +
                std::to_string(static_cast<int>(rNocache)));
          if (rNocache != VK_SUCCESS) {
            VkPipelineCache fresh = VK_NULL_HANDLE;
            VkPipelineCacheCreateInfo fci{
                VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
            vkCreatePipelineCache(g_device, &fci, nullptr, &fresh);
            VkResult rFresh =
                tryCreateSplit("k2d-probe-freshcache", fresh, &g_k2dPipeline);
            RTLog(std::string("[K2SERPROBE] k2d freshcache result=") +
                  std::to_string(static_cast<int>(rFresh)));
            vkDestroyPipelineCache(g_device, fresh, nullptr);
          }
          if (g_k2dPipeline == VK_NULL_HANDLE) {
            VkPipelineCreateFlags savedFlags = pci.flags;
            pci.flags &=
                ~VK_PIPELINE_CREATE_RAY_TRACING_OPACITY_MICROMAP_BIT_EXT;
            VkResult rNoOmm = tryCreateSplit(
                "k2d-probe-noomm", getSharedPipelineCache(), &g_k2dPipeline);
            RTLog(std::string("[K2SERPROBE] k2d noomm result=") +
                  std::to_string(static_cast<int>(rNoOmm)));
            pci.flags = savedFlags;
          }
          if (g_k2dPipeline != VK_NULL_HANDLE) {
            RTLog("[K2SERPROBE] k2d 采用探针成功档");
          }
        }
        if (g_k2dPipeline == VK_NULL_HANDLE && serShaderRequested) {
          // SER 档最终失败（含 wrapper 内重试）→ 降级 plain 重建，
          // 保住拆分模式，只丢这两条传输腿的 SER。
          vkDestroyShaderModule(g_device, mods[9], nullptr);
          makeModule(loadSpv("shaders/rt_test_k2d.rgen.spv"), mods[9]);
          stages2[0].module = mods[9];
          RTLog("[K1/K2] k2d SER 档创建失败，降级 plain 重建");
          VkResult rPlain = tryCreateSplit(
              "k2d-plain", getSharedPipelineCache(), &g_k2dPipeline);
          if (rPlain != VK_SUCCESS) {
            check(rPlain, "Failed to create K2-D RT pipeline");
          }
        }
        if (g_k2dPipeline == VK_NULL_HANDLE) {
          check(k2dR, "Failed to create K2-D RT pipeline");
        }
        stages2[0].module = mods[10];
        stages2[2].module = mods[13];
        VkResult k2iR = tryCreateSplit("k2i-indirect", getSharedPipelineCache(),
                                       &g_k2iPipeline);
        if (k2iR != VK_SUCCESS && k2SerProbe) {
          VkResult rNocache = tryCreateSplit("k2i-probe-nocache",
                                             VK_NULL_HANDLE, &g_k2iPipeline);
          RTLog(std::string("[K2SERPROBE] k2i nocache result=") +
                std::to_string(static_cast<int>(rNocache)));
          if (g_k2iPipeline == VK_NULL_HANDLE) {
            VkPipelineCreateFlags savedFlags = pci.flags;
            pci.flags &=
                ~VK_PIPELINE_CREATE_RAY_TRACING_OPACITY_MICROMAP_BIT_EXT;
            VkResult rNoOmm = tryCreateSplit(
                "k2i-probe-noomm", getSharedPipelineCache(), &g_k2iPipeline);
            RTLog(std::string("[K2SERPROBE] k2i noomm result=") +
                  std::to_string(static_cast<int>(rNoOmm)));
            pci.flags = savedFlags;
          }
          if (g_k2iPipeline != VK_NULL_HANDLE) {
            RTLog("[K2SERPROBE] k2i 采用探针成功档");
          }
        }
        if (g_k2iPipeline == VK_NULL_HANDLE && serShaderRequested) {
          vkDestroyShaderModule(g_device, mods[10], nullptr);
          makeModule(loadSpv("shaders/rt_test_k2i.rgen.spv"), mods[10]);
          stages2[0].module = mods[10];
          RTLog("[K1/K2] k2i SER 档创建失败，降级 plain 重建");
          VkResult rPlain = tryCreateSplit(
              "k2i-plain", getSharedPipelineCache(), &g_k2iPipeline);
          if (rPlain != VK_SUCCESS) {
            check(rPlain, "Failed to create K2-I RT pipeline");
          }
        }
        if (g_k2iPipeline == VK_NULL_HANDLE) {
          check(k2iR, "Failed to create K2-I RT pipeline");
        }
      } // ④ 两腿创建分支收口（三腿分支见上方 k2Three）
    } else {
      pci.pStages = stages2;
      check(OrionCreateRayTracingPipelineTimed("k2-transport", 1u, &pci,
                                               getSharedPipelineCache(),
                                               &g_k2Pipeline),
            "Failed to create K2 RT pipeline");
    }

    if (k2Four) {
      OrionLogPipelineStats("k2sunA-direct", g_k2sunAPipeline);
      OrionLogPipelineStats("k2-water", g_k2WaterPipeline);
      OrionLogPipelineStats("k2sunB-direct", g_k2sunBPipeline);
      OrionLogPipelineStats("k2loc-nee", g_k2locNeePipeline);
      OrionLogPipelineStats("k2loc-glossy", g_k2locGlossyPipeline);
      OrionLogPipelineStats("k2i-indirect", g_k2iPipeline);
    } else if (k2Three) {
      OrionLogPipelineStats("k2sun-direct", g_k2sunPipeline);
      OrionLogPipelineStats("k2loc-local", g_k2locPipeline);
      OrionLogPipelineStats("k2i-indirect", g_k2iPipeline);
    } else if (k2Split) {
      OrionLogPipelineStats("k2d-direct", g_k2dPipeline);
      OrionLogPipelineStats("k2i-indirect", g_k2iPipeline);
    } else {
      OrionLogPipelineStats("k2-transport", g_k2Pipeline);
    }

    for (uint32_t i = 0u; i < 18u; ++i) {
      vkDestroyShaderModule(g_device, mods[i], nullptr);
    }
    vkDestroyShaderModule(g_device, k1PrimaryChitMod, nullptr);
    vkDestroyShaderModule(g_device, visDummyChitMod, nullptr);
    vkDestroyShaderModule(g_device, visOnlyMissMod, nullptr);
    vkDestroyShaderModule(g_device, secondaryGiChitMod, nullptr);
    if (k1GlassTranslucentChitMod != VK_NULL_HANDLE) {
      vkDestroyShaderModule(g_device, k1GlassTranslucentChitMod, nullptr);
    }
    if (reflSlimMissMod != VK_NULL_HANDLE) {
      vkDestroyShaderModule(g_device, reflSlimMissMod, nullptr);
    }
    vkDestroyShaderModule(g_device, secondaryAhitMod, nullptr);
    vkDestroyShaderModule(g_device, secondaryTranslucentAhitMod, nullptr);

    auto getHandles =
        reinterpret_cast<PFN_vkGetRayTracingShaderGroupHandlesKHR>(
            vkGetDeviceProcAddr(g_device,
                                "vkGetRayTracingShaderGroupHandlesKHR"));
    if (!getHandles) {
      throw std::runtime_error(
          "vkGetRayTracingShaderGroupHandlesKHR unavailable");
    }

    VkPhysicalDeviceRayTracingPipelinePropertiesKHR rtProps{};
    rtProps.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR;
    VkPhysicalDeviceProperties2 props2{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    props2.pNext = &rtProps;
    vkGetPhysicalDeviceProperties2(g_physicalDevice, &props2);

    const uint32_t hs = rtProps.shaderGroupHandleSize;
    const uint32_t ha = rtProps.shaderGroupHandleAlignment;
    const uint32_t ba = rtProps.shaderGroupBaseAlignment;
    const uint32_t handleAligned = ((hs + ha - 1u) / ha) * ha;
    // ④ SBT 按腿泛化：K1 之后每条 K2 腿各占一套 raygen/miss/hit/callable
    // 记录（句柄按管线区分，不能互借）。腿表：⑤ 四腿=SUNA/SUNB/LOC/I，
    // 三腿=SUN/LOC/I，两腿=D/I（③ 回退档），单发=K2。
    constexpr uint32_t kMaxExtraLegs = 7u;
    VkPipeline k2LegPipelines[kMaxExtraLegs]{};
    VkStridedDeviceAddressRegionKHR *k2LegRaygen[kMaxExtraLegs]{};
    VkStridedDeviceAddressRegionKHR *k2LegMiss[kMaxExtraLegs]{};
    VkStridedDeviceAddressRegionKHR *k2LegHit[kMaxExtraLegs]{};
    VkStridedDeviceAddressRegionKHR *k2LegCallable[kMaxExtraLegs]{};
    uint32_t k2LegCount = 0u;
    auto pushExtraLeg = [&](VkPipeline pipe,
                            VkStridedDeviceAddressRegionKHR *rg,
                            VkStridedDeviceAddressRegionKHR *ms,
                            VkStridedDeviceAddressRegionKHR *ht,
                            VkStridedDeviceAddressRegionKHR *cb) {
      k2LegPipelines[k2LegCount] = pipe;
      k2LegRaygen[k2LegCount] = rg;
      k2LegMiss[k2LegCount] = ms;
      k2LegHit[k2LegCount] = ht;
      k2LegCallable[k2LegCount] = cb;
      ++k2LegCount;
    };
    pushExtraLeg(g_k1GlassPipeline, &g_k1GlassRaygenRegion,
                 &g_k1GlassMissRegion, &g_k1GlassHitRegion,
                 &g_k1GlassCallableRegion);
    if (k2Four) {
      pushExtraLeg(g_k2sunAPipeline, &g_k2sunARaygenRegion, &g_k2sunAMissRegion,
                   &g_k2sunAHitRegion, &g_k2sunACallableRegion);
      pushExtraLeg(g_k2WaterPipeline, &g_k2WaterRaygenRegion,
                   &g_k2WaterMissRegion, &g_k2WaterHitRegion,
                   &g_k2WaterCallableRegion);
      pushExtraLeg(g_k2sunBPipeline, &g_k2sunBRaygenRegion, &g_k2sunBMissRegion,
                   &g_k2sunBHitRegion, &g_k2sunBCallableRegion);
      pushExtraLeg(g_k2locNeePipeline, &g_k2locNeeRaygenRegion,
                   &g_k2locNeeMissRegion, &g_k2locNeeHitRegion,
                   &g_k2locNeeCallableRegion);
      pushExtraLeg(g_k2locGlossyPipeline, &g_k2locGlossyRaygenRegion,
                   &g_k2locGlossyMissRegion, &g_k2locGlossyHitRegion,
                   &g_k2locGlossyCallableRegion);
      pushExtraLeg(g_k2iPipeline, &g_k2iRaygenRegion, &g_k2iMissRegion,
                   &g_k2iHitRegion, &g_k2iCallableRegion);
    } else if (k2Three) {
      pushExtraLeg(g_k2sunPipeline, &g_k2sunRaygenRegion, &g_k2sunMissRegion,
                   &g_k2sunHitRegion, &g_k2sunCallableRegion);
      pushExtraLeg(g_k2locPipeline, &g_k2locRaygenRegion, &g_k2locMissRegion,
                   &g_k2locHitRegion, &g_k2locCallableRegion);
      pushExtraLeg(g_k2iPipeline, &g_k2iRaygenRegion, &g_k2iMissRegion,
                   &g_k2iHitRegion, &g_k2iCallableRegion);
    } else if (k2Split) {
      pushExtraLeg(g_k2dPipeline, &g_k2dRaygenRegion, &g_k2dMissRegion,
                   &g_k2dHitRegion, &g_k2dCallableRegion);
      pushExtraLeg(g_k2iPipeline, &g_k2iRaygenRegion, &g_k2iMissRegion,
                   &g_k2iHitRegion, &g_k2iCallableRegion);
    } else {
      pushExtraLeg(g_k2Pipeline, &g_k2RaygenRegion, &g_k2MissRegion,
                   &g_k2HitRegion, &g_k2CallableRegion);
    }

    const auto alignTo = [ba](uint32_t v) { return ((v + ba - 1u) / ba) * ba; };
    const uint32_t raygen1Offset = 0u;
    uint32_t sbtCursor = alignTo(raygen1Offset + handleAligned);
    uint32_t legRaygenOffset[kMaxExtraLegs]{};
    uint32_t legMissOffset[kMaxExtraLegs]{};
    uint32_t legHitOffset[kMaxExtraLegs]{};
    uint32_t legCallableOffset[kMaxExtraLegs]{};
    for (uint32_t leg = 0u; leg < k2LegCount; ++leg) {
      legRaygenOffset[leg] = sbtCursor;
      sbtCursor = alignTo(sbtCursor + handleAligned);
    }
    const uint32_t missOffset = sbtCursor;
    sbtCursor = alignTo(sbtCursor + handleAligned);
    for (uint32_t leg = 0u; leg < k2LegCount; ++leg) {
      legMissOffset[leg] = sbtCursor;
      sbtCursor = alignTo(sbtCursor + handleAligned);
    }
    const uint32_t k1HitRecordCount = 2u * SBT_HIT_RECORD_COUNT;
    const uint32_t hitOffset = sbtCursor;
    sbtCursor = alignTo(sbtCursor + k1HitRecordCount * handleAligned);
    for (uint32_t leg = 0u; leg < k2LegCount; ++leg) {
      const uint32_t legHitCount =
          (leg == 0u) ? (2u * SBT_HIT_RECORD_COUNT) : SBT_HIT_RECORD_COUNT;
      legHitOffset[leg] = sbtCursor;
      sbtCursor = alignTo(sbtCursor + legHitCount * handleAligned);
    }
    uint32_t callableOffset = 0u;
    if (includeMaterialCallable) {
      callableOffset = sbtCursor;
      sbtCursor = alignTo(sbtCursor + handleAligned);
      for (uint32_t leg = 0u; leg < k2LegCount; ++leg) {
        legCallableOffset[leg] = sbtCursor;
        sbtCursor = alignTo(sbtCursor + handleAligned);
      }
    }
    const uint32_t sbtSize = sbtCursor;

    std::vector<uint8_t> handles1((size_t)k1GroupCount * hs, 0);
    std::vector<uint8_t> legHandles[kMaxExtraLegs]{
        std::vector<uint8_t>((size_t)groupCount * hs, 0),
        std::vector<uint8_t>((size_t)groupCount * hs, 0),
        std::vector<uint8_t>((size_t)groupCount * hs, 0),
        std::vector<uint8_t>((size_t)groupCount * hs, 0),
        std::vector<uint8_t>((size_t)groupCount * hs, 0),
        std::vector<uint8_t>((size_t)groupCount * hs, 0),
        std::vector<uint8_t>((size_t)groupCount * hs, 0)};
    check(getHandles(g_device, g_k1Pipeline, 0u, k1GroupCount, handles1.size(),
                     handles1.data()),
          "Failed to get K1 RT shader handles");
    for (uint32_t leg = 0u; leg < k2LegCount; ++leg) {
      const uint32_t legGroupCount = (leg == 0u) ? k1GroupCount : groupCount;
      if (leg == 0u) {
        legHandles[0].assign((size_t)legGroupCount * hs, 0);
      }
      check(getHandles(g_device, k2LegPipelines[leg], 0u, legGroupCount,
                       legHandles[leg].size(), legHandles[leg].data()),
            "Failed to get K2-leg RT shader handles");
    }

    std::vector<uint8_t> data((size_t)sbtSize, 0);
    std::memcpy(data.data() + raygen1Offset, handles1.data(), hs);
    std::memcpy(data.data() + missOffset, handles1.data() + 2u * hs, hs);
    // hit 记录组与 giHalf 相同：opaque, opaque, alpha, water, opaque
    const uint32_t recordGroups[SBT_HIT_RECORD_COUNT] = {1u, 1u, 3u, 4u, 1u};
    const uint32_t k1PrimaryRecordGroups[SBT_HIT_RECORD_COUNT] = {
        k1PrimaryGroupIdx, k1PrimaryGroupIdx, 3u, k1PrimaryGroupIdx,
        k1PrimaryGroupIdx};
    for (uint32_t record = 0u; record < SBT_HIT_RECORD_COUNT; ++record) {
      std::memcpy(data.data() + hitOffset + record * handleAligned,
                  handles1.data() + recordGroups[record] * hs, hs);
      std::memcpy(data.data() + hitOffset +
                      (SBT_HIT_RECORD_COUNT + record) * handleAligned,
                  handles1.data() + k1PrimaryRecordGroups[record] * hs, hs);
    }
    if (includeMaterialCallable) {
      std::memcpy(data.data() + callableOffset, legHandles[1].data() + 5u * hs,
                  hs);
    }
    for (uint32_t leg = 0u; leg < k2LegCount; ++leg) {
      std::memcpy(data.data() + legRaygenOffset[leg], legHandles[leg].data(),
                  hs);
      std::memcpy(data.data() + legMissOffset[leg],
                  legHandles[leg].data() + 2u * hs, hs);
      for (uint32_t record = 0u; record < SBT_HIT_RECORD_COUNT; ++record) {
        std::memcpy(data.data() + legHitOffset[leg] + record * handleAligned,
                    legHandles[leg].data() + recordGroups[record] * hs, hs);
      }
      if (leg == 0u) {
        for (uint32_t record = 0u; record < SBT_HIT_RECORD_COUNT; ++record) {
          std::memcpy(
              data.data() + legHitOffset[leg] +
                  (SBT_HIT_RECORD_COUNT + record) * handleAligned,
              legHandles[leg].data() + k1PrimaryRecordGroups[record] * hs, hs);
        }
      }
      if (includeMaterialCallable) {
        std::memcpy(data.data() + legCallableOffset[leg],
                    legHandles[leg].data() + 5u * hs, hs);
      }
    }

    // Copy offsets and arrays of pointers to static regions by value.
    // No stack references or shader module handles survive the worker.
    return [=, data = std::move(data)] {
      uploadDeviceLocalBufferOnce(data.data(), sbtSize,
                                  VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR |
                                      VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                  g_k1k2SbtBuffer, g_k1k2SbtMemory);

      const uint64_t sbtAddress =
          getBufferDeviceAddress(g_device, g_k1k2SbtBuffer);

      if (!sbtAddress || sbtAddress % ba != 0u)
        throw std::runtime_error("Invalid K1/K2 SBT device address");

      g_k1RaygenRegion.deviceAddress = sbtAddress + raygen1Offset;
      g_k1RaygenRegion.stride = handleAligned;
      g_k1RaygenRegion.size = handleAligned;
      g_k1MissRegion.deviceAddress = sbtAddress + missOffset;
      g_k1MissRegion.stride = handleAligned;
      g_k1MissRegion.size = handleAligned;
      g_k1HitRegion.deviceAddress = sbtAddress + hitOffset;
      g_k1HitRegion.stride = handleAligned;
      g_k1HitRegion.size = k1HitRecordCount * handleAligned;
      if (includeMaterialCallable) {
        g_k1CallableRegion.deviceAddress = sbtAddress + callableOffset;
        g_k1CallableRegion.stride = handleAligned;
        g_k1CallableRegion.size = handleAligned;
      } else {
        g_k1CallableRegion = {};
      }
      for (uint32_t leg = 0u; leg < k2LegCount; ++leg) {
        k2LegRaygen[leg]->deviceAddress = sbtAddress + legRaygenOffset[leg];
        k2LegRaygen[leg]->stride = handleAligned;
        k2LegRaygen[leg]->size = handleAligned;
        k2LegMiss[leg]->deviceAddress = sbtAddress + legMissOffset[leg];
        k2LegMiss[leg]->stride = handleAligned;
        k2LegMiss[leg]->size = handleAligned;
        const uint32_t legHitCount =
            (leg == 0u) ? (2u * SBT_HIT_RECORD_COUNT) : SBT_HIT_RECORD_COUNT;
        k2LegHit[leg]->deviceAddress = sbtAddress + legHitOffset[leg];
        k2LegHit[leg]->stride = handleAligned;
        k2LegHit[leg]->size = legHitCount * handleAligned;
        if (includeMaterialCallable) {
          k2LegCallable[leg]->deviceAddress = sbtAddress + legCallableOffset[leg];
          k2LegCallable[leg]->stride = handleAligned;
          k2LegCallable[leg]->size = handleAligned;
        } else {
          *k2LegCallable[leg] = {};
        }
      }
      if (!k2Split) {
        g_k2CallableRegion = g_k1CallableRegion;
      }

      {
        std::ostringstream dbg;
        dbg << "[K1/K2] SBT addr=0x" << std::hex << sbtAddress
            << " hs=" << std::dec << hs << " ha=" << ha << " ba=" << ba
            << " rg1=" << raygen1Offset << " miss=" << missOffset
            << " hit1=" << hitOffset << " call=" << callableOffset
            << " legs=" << k2LegCount << " size=" << sbtSize;
        RTLog(dbg.str());
      }

      std::cerr << "[K1/K2] 管线已创建（k1=主视线落盘, k2=读盘续算传输）"
                << std::endl;

      // 2026-11-06：同 GI HALF，改为交给 maybePersist 去抖。
      g_pipelineCachePersistCountdown = 60u;
    };
  } catch (const std::exception &error) {
    // 2026-11-22 批A：失败必须同时进 RTLog。原来只写 std::cerr（不进
    // rt_debug.log），2026-11-21 夜三连败时 rt_debug.log 里"查无死因"
    // 的根因之一——排查时只看 rt_debug.log 会误判成"编译静默消失"。
    std::cerr
        << "[K1/K2] 管线创建失败（本会话不再重试；主管线已退役，整局无 RT）："
        << error.what() << std::endl;
    RTLogFlushed(
        std::string("[K1/K2] 管线创建失败（本会话不再重试；整局无 RT）：") +
        error.what());
    destroyK1K2Pipeline();
    g_k1K2PipelineFailed = true;
    g_k1Pipeline = VK_NULL_HANDLE;
    g_k2Pipeline = VK_NULL_HANDLE;
  }
  return {};
}

bool finishK1K2SbtUpload(std::function<void()> upload) {
  if (!upload)
    return false;
  try {
    upload();
    return true;
  } catch (const std::exception &error) {
    RTLogFlushed(std::string("[K1/K2] SBT upload FAILED: ") + error.what());
  } catch (...) {
    RTLogFlushed("[K1/K2] SBT upload FAILED (unknown exception)");
  }
  destroyK1K2Pipeline();
  g_k1K2PipelineFailed = true;
  return false;
}

// Synchronous entry for the standalone precache tool.
void ensureK1K2Pipelines() {
  finishK1K2SbtUpload(prepareK1K2SbtUpload());
}

namespace {
void recordCompactIndirectTrace(
    VkCommandBuffer cmd, uint32_t width, uint32_t height,
    VkPipeline compactPipeline, VkPipeline rtPipeline,
    const VkStridedDeviceAddressRegionKHR *raygenRegion,
    const VkStridedDeviceAddressRegionKHR *missRegion,
    const VkStridedDeviceAddressRegionKHR *hitRegion,
    const VkStridedDeviceAddressRegionKHR *callableRegion,
    PFN_vkCmdTraceRaysIndirectKHR traceIndirect, uint32_t compactMode,
    uint32_t dispatchX, uint32_t dispatchY, uint32_t slotIndex) {
  VkMemoryBarrier preUpdateBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  preUpdateBarrier.srcAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
                                   VK_ACCESS_SHADER_READ_BIT |
                                   VK_ACCESS_SHADER_WRITE_BIT;
  preUpdateBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u,
                       &preUpdateBarrier, 0u, nullptr, 0u, nullptr);

  if (slotIndex == 2u || slotIndex == 3u) {
    const uint32_t cap = g_k2iCompactCapacityPixels;
    const CompactSlotHeaderHost pairHdr[2] = {
        {0u, 1u, 1u, (slotIndex == 2u) ? compactMode : 0u, 0u, 2u * cap, 0u,
         0u},
        {0u, 1u, 1u, (slotIndex == 3u) ? compactMode : 0u, 0u, 3u * cap, 0u,
         0u},
    };
    vkCmdUpdateBuffer(cmd, g_k2iCompactBuffer,
                      2ull * sizeof(CompactSlotHeaderHost), sizeof(pairHdr),
                      pairHdr);
  } else {
    const CompactSlotHeaderHost hdr{
        0u, 1u, 1u, compactMode, 0u, slotIndex * g_k2iCompactCapacityPixels,
        0u, 0u};
    vkCmdUpdateBuffer(cmd, g_k2iCompactBuffer,
                      static_cast<VkDeviceSize>(slotIndex) *
                          sizeof(CompactSlotHeaderHost),
                      sizeof(hdr), &hdr);
  }

  VkMemoryBarrier xferToComp{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  xferToComp.srcAccessMask =
      VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  xferToComp.dstAccessMask =
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_TRANSFER_BIT |
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                       &xferToComp, 0u, nullptr, 0u, nullptr);

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, compactPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          s_k2iCompactPipelineLayout, 0u, 1u,
                          &g_rayTracingDescriptorSet, 0u, nullptr);
  const uint32_t gx = dispatchX > 0u ? dispatchX : (width + 15u) / 16u;
  const uint32_t gy = dispatchY > 0u ? dispatchY : (height + 15u) / 16u;
  vkCmdDispatch(cmd, gx, gy, 1u);

  VkMemoryBarrier compToTrace{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  compToTrace.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  compToTrace.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
                              VK_ACCESS_SHADER_READ_BIT |
                              VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                       0u, 1u, &compToTrace, 0u, nullptr, 0u, nullptr);

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, rtPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                          g_rayTracingPipelineLayout, 0u, 1u,
                          &g_rayTracingDescriptorSet, 0u, nullptr);
  traceIndirect(cmd, raygenRegion, missRegion, hitRegion, callableRegion,
                g_k2iCompactBufferAddress +
                    static_cast<VkDeviceSize>(slotIndex) *
                        sizeof(CompactSlotHeaderHost));
}

void recordCompactBufferDisabledFallback(VkCommandBuffer cmd, uint32_t height,
                                         uint32_t slotIndex) {
  if (g_k2iCompactBuffer == VK_NULL_HANDLE) {
    return;
  }
  VkMemoryBarrier preUpdate{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  preUpdate.srcAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
                            VK_ACCESS_SHADER_READ_BIT |
                            VK_ACCESS_SHADER_WRITE_BIT;
  preUpdate.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u, &preUpdate, 0u,
                       nullptr, 0u, nullptr);

  const CompactSlotHeaderHost hdr{
      0u, height, 1u, 0u, 0u, slotIndex * g_k2iCompactCapacityPixels, 0u, 0u};
  vkCmdUpdateBuffer(cmd, g_k2iCompactBuffer,
                    static_cast<VkDeviceSize>(slotIndex) *
                        sizeof(CompactSlotHeaderHost),
                    sizeof(hdr), &hdr);

  VkMemoryBarrier xferToTrace{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  xferToTrace.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  xferToTrace.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, 0u, 1u,
                       &xferToTrace, 0u, nullptr, 0u, nullptr);
}

void recordK1GlassDispatch(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                           uint32_t slots, PFN_vkCmdTraceRaysKHR trace) {
  ensureK2iCompactResources(width, height);
  auto traceIndirect = getCmdTraceRaysIndirect();
  const bool useCompact =
      traceRaysIndirectSupported() && traceIndirect != nullptr &&
      g_k1GlassCompactPipeline != VK_NULL_HANDLE &&
      s_k2iCompactPipelineLayout != VK_NULL_HANDLE &&
      g_k2iCompactBuffer != VK_NULL_HANDLE && g_k2iCompactBufferAddress != 0u &&
      g_k2DirectView != VK_NULL_HANDLE && slots == 1u;

  ScopedVkDebugLabel glassLabel(cmd, "K1-Glass");
  if (useCompact) {
    recordCompactIndirectTrace(
        cmd, width, height, g_k1GlassCompactPipeline, g_k1GlassPipeline,
        &g_k1GlassRaygenRegion, &g_k1GlassMissRegion, &g_k1GlassHitRegion,
        &g_k1GlassCallableRegion, traceIndirect, 1u, 0u, 0u, 0u);
    if (kGlassOpticsIndirectOpt &&
        s_glassOpticsIndirectBuffer != VK_NULL_HANDLE &&
        g_k2iCompactBuffer != VK_NULL_HANDLE) {
      VkMemoryBarrier preCopy{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      preCopy.srcAccessMask =
          VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
      preCopy.dstAccessMask =
          VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
      vkCmdPipelineBarrier(cmd,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                               VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u, &preCopy, 0u,
                           nullptr, 0u, nullptr);
      if (!s_glassOpticsIndirectInited) {
        const uint32_t initCmd[4] = {0u, 0u, 1u, 0u};
        vkCmdUpdateBuffer(cmd, s_glassOpticsIndirectBuffer, 0ull,
                          sizeof(initCmd), initCmd);
        VkMemoryBarrier initBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        initBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        initBar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u, &initBar,
                             0u, nullptr, 0u, nullptr);
        s_glassOpticsIndirectInited = true;
      }
      const VkBufferCopy cp{24ull, 0ull, 8ull};
      vkCmdCopyBuffer(cmd, g_k2iCompactBuffer, s_glassOpticsIndirectBuffer, 1u,
                      &cp);
      VkMemoryBarrier postCopy{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      postCopy.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      postCopy.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0u, 1u,
                           &postCopy, 0u, nullptr, 0u, nullptr);
    }
    return;
  }

  if (kGlassOpticsIndirectOpt &&
      s_glassOpticsIndirectBuffer != VK_NULL_HANDLE) {
    const uint32_t fullCmd[4] = {(width + 15u) / 16u, (height + 15u) / 16u, 1u,
                                 0u};
    VkMemoryBarrier preUp{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    preUp.srcAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    preUp.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u, &preUp, 0u,
                         nullptr, 0u, nullptr);
    vkCmdUpdateBuffer(cmd, s_glassOpticsIndirectBuffer, 0ull, sizeof(fullCmd),
                      fullCmd);
    s_glassOpticsIndirectInited = true;
    VkMemoryBarrier postUp{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    postUp.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    postUp.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0u, 1u, &postUp,
                         0u, nullptr, 0u, nullptr);
  }

  recordCompactBufferDisabledFallback(cmd, height, 0u);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                    g_k1GlassPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                          g_rayTracingPipelineLayout, 0u, 1u,
                          &g_rayTracingDescriptorSet, 0u, nullptr);
  trace(cmd, &g_k1GlassRaygenRegion, &g_k1GlassMissRegion, &g_k1GlassHitRegion,
        &g_k1GlassCallableRegion, width, height, 1u);
}

void recordK2locDispatch(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                         uint32_t slots, PFN_vkCmdTraceRaysKHR trace) {
  ensureK2iCompactResources(width, height);

  static const bool k2locCompactEnabled = []() {
    const char *raw = std::getenv("ORION_K2LOC_COMPACT");
    return raw != nullptr && raw[0] != '\0' && raw[0] != '0';
  }();
  static bool s_k2locCompactModeLogged = false;

  const int sparsePct = sparseRatePercent();
  auto traceIndirect = getCmdTraceRaysIndirect();
  const bool zeroSceneLights =
      (g_vptTotalEmitterCount.load(std::memory_order_relaxed) == 0u) &&
      (g_localLightGpuCount == 0u) && (g_dynamicLightUpload.count == 0u);
  const bool useCompact =
      (k2locCompactEnabled || zeroSceneLights) &&
      traceRaysIndirectSupported() && traceIndirect != nullptr &&
      g_k2locCompactPipeline != VK_NULL_HANDLE &&
      s_k2iCompactPipelineLayout != VK_NULL_HANDLE &&
      g_k2iCompactBuffer != VK_NULL_HANDLE && g_k2iCompactBufferAddress != 0u &&
      g_sparseActiveMaskImage != VK_NULL_HANDLE &&
      g_matReuseBuffer != VK_NULL_HANDLE && matReuseLegsEnabled() &&
      (zeroSceneLights || (sparsePct > 0 && sparsePct < 100)) && slots == 1u &&
      g_cameraUboHost.giHalfParams[0] == 0.0f;

  if (!s_k2locCompactModeLogged) {
    s_k2locCompactModeLogged = true;
    RTLog(std::string("[K2-LOC COMPACT] active=") + (useCompact ? "1" : "0") +
          " zeroLights=" + (zeroSceneLights ? "1" : "0") +
          " indirectSup=" + (traceRaysIndirectSupported() ? "1" : "0") +
          " sparsePct=" + std::to_string(sparsePct) +
          " matReuse=" + (g_matReuseBuffer != VK_NULL_HANDLE ? "1" : "0"));
  }

  if (useCompact) {
    recordCompactIndirectTrace(cmd, width, height, g_k2locCompactPipeline,
                               g_k2locPipeline, &g_k2locRaygenRegion,
                               &g_k2locMissRegion, &g_k2locHitRegion,
                               &g_k2locCallableRegion, traceIndirect,
                               zeroSceneLights ? 2u : 1u, 0u, 0u, 3u);
    return;
  }

  recordCompactBufferDisabledFallback(cmd, height, 3u);

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                    g_k2locPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                          g_rayTracingPipelineLayout, 0u, 1u,
                          &g_rayTracingDescriptorSet, 0u, nullptr);
  trace(cmd, &g_k2locRaygenRegion, &g_k2locMissRegion, &g_k2locHitRegion,
        &g_k2locCallableRegion, width, height, 1u);
}

void recordK2locSplitDispatch(VkCommandBuffer cmd, uint32_t width,
                              uint32_t height, uint32_t slots,
                              PFN_vkCmdTraceRaysKHR trace) {
  ensureK2iCompactResources(width, height);

  const int sparsePct = sparseRatePercent();
  auto traceIndirect = getCmdTraceRaysIndirect();
  const bool zeroSceneLights =
      (g_vptTotalEmitterCount.load(std::memory_order_relaxed) == 0u) &&
      (g_localLightGpuCount == 0u) && (g_dynamicLightUpload.count == 0u);
  const bool compactCommon =
      traceRaysIndirectSupported() && traceIndirect != nullptr &&
      g_k2locCompactPipeline != VK_NULL_HANDLE &&
      s_k2iCompactPipelineLayout != VK_NULL_HANDLE &&
      g_k2iCompactBuffer != VK_NULL_HANDLE && g_k2iCompactBufferAddress != 0u &&
      g_matReuseBuffer != VK_NULL_HANDLE && matReuseLegsEnabled() &&
      slots == 1u && g_cameraUboHost.giHalfParams[0] == 0.0f;

  if (!zeroSceneLights) {
    ScopedVkDebugLabel neeLabel(cmd, "K2-Loc-NEE");
    const bool useNeeCompact = compactCommon &&
                               g_sparseActiveMaskImage != VK_NULL_HANDLE &&
                               sparsePct > 0 && sparsePct < 100 &&
                               g_cameraUboHost.sparseParams[0] < 0.5f;
    if (useNeeCompact) {
      recordCompactIndirectTrace(
          cmd, width, height, g_k2locCompactPipeline, g_k2locNeePipeline,
          &g_k2locNeeRaygenRegion, &g_k2locNeeMissRegion, &g_k2locNeeHitRegion,
          &g_k2locNeeCallableRegion, traceIndirect, 3u, 0u, 0u, 2u);
    } else {
      recordCompactBufferDisabledFallback(cmd, height, 2u);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                        g_k2locNeePipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                              g_rayTracingPipelineLayout, 0u, 1u,
                              &g_rayTracingDescriptorSet, 0u, nullptr);
      trace(cmd, &g_k2locNeeRaygenRegion, &g_k2locNeeMissRegion,
            &g_k2locNeeHitRegion, &g_k2locNeeCallableRegion, width, height, 1u);
    }

    VkMemoryBarrier neeToGlossy{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    neeToGlossy.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    neeToGlossy.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0u, 1u, &neeToGlossy, 0u, nullptr, 0u, nullptr);
  }

  {
    ScopedVkDebugLabel glossyLabel(cmd, "K2-Loc-Glossy");
    if (compactCommon) {
      recordCompactIndirectTrace(
          cmd, width, height, g_k2locCompactPipeline, g_k2locGlossyPipeline,
          &g_k2locGlossyRaygenRegion, &g_k2locGlossyMissRegion,
          &g_k2locGlossyHitRegion, &g_k2locGlossyCallableRegion, traceIndirect,
          2u, 0u, 0u, 3u);
    } else {
      recordCompactBufferDisabledFallback(cmd, height, 3u);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                        g_k2locGlossyPipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                              g_rayTracingPipelineLayout, 0u, 1u,
                              &g_rayTracingDescriptorSet, 0u, nullptr);
      trace(cmd, &g_k2locGlossyRaygenRegion, &g_k2locGlossyMissRegion,
            &g_k2locGlossyHitRegion, &g_k2locGlossyCallableRegion, width,
            height, 1u);
    }
  }
}

void recordK2iComposePass(VkCommandBuffer cmd, uint32_t width,
                          uint32_t height) {
  if (g_k2iComposePipeline != VK_NULL_HANDLE &&
      s_k2iCompactPipelineLayout != VK_NULL_HANDLE) {
    recordLodDirectCapture(cmd, s_lodDirectCapture, s_k2iCompactPipelineLayout,
                           width, height);
    ScopedVkDebugLabel k2iComposeLabel(cmd, "K2-I-Compose");
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                      g_k2iComposePipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            s_k2iCompactPipelineLayout, 0u, 1u,
                            &g_rayTracingDescriptorSet, 0u, nullptr);
    vkCmdDispatch(cmd, (width + 15u) / 16u, (height + 15u) / 16u, 1u);

    VkMemoryBarrier composeToDownstream{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    composeToDownstream.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    composeToDownstream.dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                        VK_ACCESS_SHADER_WRITE_BIT |
                                        VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0u, 1u, &composeToDownstream, 0u, nullptr, 0u,
                         nullptr);

    if (s_glassOpticsPipeline != VK_NULL_HANDLE) {
      ScopedVkDebugLabel opticsLabel(cmd, "Glass-Optics");
      // Same layout/set as compose, with a read-only snapshot in landing.d.
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                        s_glassOpticsPipeline);
      if (kGlassOpticsIndirectOpt &&
          s_glassOpticsIndirectBuffer != VK_NULL_HANDLE &&
          s_glassOpticsIndirectInited) {
        vkCmdDispatchIndirect(cmd, s_glassOpticsIndirectBuffer, 0ull);
      } else {
        vkCmdDispatch(cmd, (width + 15u) / 16u, (height + 15u) / 16u, 1u);
      }
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                               VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0u, 1u, &composeToDownstream, 0u, nullptr, 0u,
                           nullptr);
    }
  }
}

void recordK2iDispatch(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                       uint32_t slots, PFN_vkCmdTraceRaysKHR trace,
                       bool skipTrace = false) {
  ensureK2iCompactResources(width, height);

  static const bool k2iCompactEnabled = []() {
    const char *raw = std::getenv("ORION_K2I_COMPACT");
    return raw == nullptr || raw[0] != '0';
  }();
  static bool s_k2iCompactModeLogged = false;

  const int sparsePct = sparseRatePercent();
  auto traceIndirect = getCmdTraceRaysIndirect();
  const bool giHalfActive = (g_cameraUboHost.giHalfParams[0] != 0.0f);
  const bool useCompact =
      k2iCompactEnabled && traceRaysIndirectSupported() &&
      traceIndirect != nullptr && g_k2iCompactPipeline != VK_NULL_HANDLE &&
      s_k2iCompactPipelineLayout != VK_NULL_HANDLE &&
      g_k2GiTraceImage != VK_NULL_HANDLE &&
      g_k2iCompactBuffer != VK_NULL_HANDLE && g_k2iCompactBufferAddress != 0u &&
      g_sparseActiveMaskImage != VK_NULL_HANDLE && sparsePct > 0 && slots == 1u;

  if (!s_k2iCompactModeLogged && sparsePct > 0) {
    s_k2iCompactModeLogged = true;
    RTLog(std::string("[K2-I COMPACT] active=") + (useCompact ? "1" : "0") +
          " indirectSup=" + (traceRaysIndirectSupported() ? "1" : "0") +
          " sparsePct=" + std::to_string(sparsePct) +
          " slots=" + std::to_string(slots));
  }

  if (!skipTrace && !giHalfActive) {
    ScopedVkDebugLabel k2iTraceLabel(cmd, "K2-I-Trace");
    preparePathGuide(cmd);
    if (useCompact) {
      recordCompactIndirectTrace(cmd, width, height, g_k2iCompactPipeline,
                                 g_k2iPipeline, &g_k2iRaygenRegion,
                                 &g_k2iMissRegion, &g_k2iHitRegion,
                                 &g_k2iCallableRegion, traceIndirect,
                                 (sparsePct < 100) ? 1u : 2u, 0u, 0u, 4u);
    } else {
      recordCompactBufferDisabledFallback(cmd, height, 4u);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                        g_k2iPipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                              g_rayTracingPipelineLayout, 0u, 1u,
                              &g_rayTracingDescriptorSet, 0u, nullptr);
      trace(cmd, &g_k2iRaygenRegion, &g_k2iMissRegion, &g_k2iHitRegion,
            &g_k2iCallableRegion, width, height, 1u);
    }

    VkMemoryBarrier traceToCompose{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    traceToCompose.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    traceToCompose.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                         &traceToCompose, 0u, nullptr, 0u, nullptr);
  }

  recordK2iComposePass(cmd, width, height);
}
} // namespace

// Complete all size-dependent descriptor writes before any RT leg can
// bind the shared set. Keep the same SPP and capacity for the whole frame.
bool prepareK1K2FrameResources(uint32_t width, uint32_t height) {
  if (!k1k2SplitEnabled() || !g_rayTracingDescriptorSet || !width || !height)
    return false;
  const float spp = std::clamp(g_perfRtSpp.load(), 0.5f, 4.0f);
  const uint32_t slots = (uint32_t)std::max(1, (int)(spp + 0.5f));
  ensureK1LandingBuffer(width, height, slots);
  if (g_k1LandingBuffer == VK_NULL_HANDLE) {
    return false;
  }
  if (s_k1LandingBoundSet != g_rayTracingDescriptorSet) {
    writeK1LandingDescriptor();
  }

  ensureGlassHandoffBuffer(width, height, slots);
  if (g_glassHandoffBuffer != VK_NULL_HANDLE &&
      s_glassHandoffBoundSet != g_rayTracingDescriptorSet) {
    writeGlassHandoffDescriptor();
  }

  ensureMatReuseBuffer(width, height, slots);
  if (g_matReuseBuffer != VK_NULL_HANDLE &&
      s_matReuseBoundSet != g_rayTracingDescriptorSet) {
    writeMatReuseDescriptor();
  }

  ensureNeeVisCacheBuffer(width, height);
  if (g_neeVisCacheBuffer != VK_NULL_HANDLE &&
      s_neeVisCacheBoundSet != g_rayTracingDescriptorSet) {
    writeNeeVisCacheDescriptor();
  }

  if (k2DirectIndirectSplitEnabled()) {
    createK2DirectImage(width, height);
    ensureK2iCompactResources(width, height);
    if (!g_k2DirectView || !g_k2GiTraceView || !g_k2iCompactBuffer ||
        !g_k2iCompactBufferAddress || g_k2DirectWidth != width ||
        g_k2DirectHeight != height || g_k2GiTraceWidth != width ||
        g_k2GiTraceHeight != height ||
        uint64_t(g_k2iCompactCapacityPixels) < uint64_t(width) * height) {
      return false;
    }
  }

  return true;
}

bool traceK1K2(VkCommandBuffer cmd, uint32_t width, uint32_t height) {
  if (!k1k2SplitEnabled()) {
    return false;
  }
  if ((!g_rtMainPipelineLazy.load(std::memory_order_acquire) &&
       g_rayTracingPipeline == VK_NULL_HANDLE) ||
      g_rayTracingPipelineLayout == VK_NULL_HANDLE ||
      g_rayTracingDescriptorSet == VK_NULL_HANDLE) {
    return false;
  }

  if (g_k1k2SbtBuffer == VK_NULL_HANDLE)
    return false;
  {
    const bool k2Split = k2DirectIndirectSplitEnabled();
    const bool k2Three = k2Split && k2ThreeSplitEnabled();
    const bool k2Four = k2Three && k2FourSplitEnabled();
    const bool transportReady =
        k2Four    ? (g_k2sunAPipeline != VK_NULL_HANDLE &&
                     g_k2WaterPipeline != VK_NULL_HANDLE &&
                     g_k2sunBPipeline != VK_NULL_HANDLE &&
                     g_k2locNeePipeline != VK_NULL_HANDLE &&
                     g_k2locGlossyPipeline != VK_NULL_HANDLE &&
                     g_k2iPipeline != VK_NULL_HANDLE)
        : k2Three ? (g_k2sunPipeline != VK_NULL_HANDLE &&
                     g_k2locPipeline != VK_NULL_HANDLE &&
                     g_k2iPipeline != VK_NULL_HANDLE)
        : k2Split ? (g_k2dPipeline != VK_NULL_HANDLE &&
                     g_k2iPipeline != VK_NULL_HANDLE)
                  : (g_k2Pipeline != VK_NULL_HANDLE);
    if (g_k1Pipeline == VK_NULL_HANDLE || g_k1GlassPipeline == VK_NULL_HANDLE ||
        !transportReady) {
      return false;
    }
  }

  const uint32_t slots = g_k1LandingSlots;
  if (!g_k1LandingBuffer || g_k1LandingWidth != width ||
      g_k1LandingHeight != height || !slots)
    return false;

  auto trace = getCmdTraceRays();
  if (!trace) {
    return false;
  }

  static const bool k1k2K1Only = []() {
    const char *raw = std::getenv("ORION_K1K2_K1_ONLY");
    return raw != nullptr && raw[0] != '\0' && raw[0] != '0';
  }();
  static int s_k1k2TraceLog = 0;
  const bool logTrace = s_k1k2TraceLog < 3;
  if (logTrace)
    ++s_k1k2TraceLog;
  if (logTrace)
    RTLog("[K1/K2] pre bind-k1");

  rtCheckpoint(cmd, "k1k2:pre-k1");

  {
    ScopedVkDebugLabel k1PrimLabel(cmd, "K1-Primary");
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                      g_k1Pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                            g_rayTracingPipelineLayout, 0u, 1u,
                            &g_rayTracingDescriptorSet, 0u, nullptr);
    if (logTrace)
      RTLog("[K1/K2] pre trace-k1");
    trace(cmd, &g_k1RaygenRegion, &g_k1MissRegion, &g_k1HitRegion,
          &g_k1CallableRegion, width, height, 1u);
  }
  // 2026-12-16 Batch 7 + §148 + §149A: Launch deferred VLI-Irradiance,
  // VPT-LightGrid-Build, Clouds-Prepass-RT (Map/MsCache/ReflDome/Shadow), and
  // Sky-Aerial-LUT concurrently with K1-Primary!
  const bool vliOverlapped = recordDeferredVliAndLightGridCompute(cmd);
  const bool cloudPrepassOverlapped = recordDeferredCloudPrepassForRt(cmd);
  const bool aerialOverlapped = consumeDeferredAerialLutBarrier();
  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K1P);
  bool volRestirStage0Ran = false;
  {
    VkMemoryBarrier k1GlassBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    k1GlassBarrier.srcAccessMask =
        VK_ACCESS_SHADER_WRITE_BIT | ((vliOverlapped || cloudPrepassOverlapped)
                                          ? VK_ACCESS_TRANSFER_WRITE_BIT
                                          : 0u);
    k1GlassBarrier.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(
        cmd,
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
            ((vliOverlapped || cloudPrepassOverlapped || aerialOverlapped)
                 ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                 : 0u) |
            ((vliOverlapped || cloudPrepassOverlapped)
                 ? VK_PIPELINE_STAGE_TRANSFER_BIT
                 : 0u),
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0u, 1u, &k1GlassBarrier, 0u, nullptr, 0u, nullptr);
    recordK1GlassDispatch(cmd, width, height, slots, trace);
    recordCloudFogPrepassesForK1(cmd);
    volRestirStage0Ran = recordVolumeRestirWaveStage(cmd, 0u);
  }
  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K1);
  rtCheckpoint(cmd, "k1k2:post-k1");
  if (logTrace)
    RTLog("[K1/K2] post trace-k1");

  if (k1k2K1Only) {
    if (logTrace)
      RTLog("[K1/K2] K1_ONLY: 跳过 K2");
    rtCheckpoint(cmd, "k1k2:k1only-skip-k2");
    if (g_rayTracingPipeline != VK_NULL_HANDLE) {
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                        g_rayTracingPipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                              g_rayTracingPipelineLayout, 0u, 1u,
                              &g_rayTracingDescriptorSet, 0u, nullptr);
    }
    return true;
  }

  if (logTrace)
    RTLog("[K1/K2] pre bind-k2");

  VkMemoryBarrier k1k2Barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  k1k2Barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  k1k2Barrier.dstAccessMask =
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

  if (k2DirectIndirectSplitEnabled()) {
    if (k2FourSplitEnabled()) {
      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2SUN);
      if (g_k2sunAPipeline == VK_NULL_HANDLE ||
          g_k2WaterPipeline == VK_NULL_HANDLE ||
          g_k2sunBPipeline == VK_NULL_HANDLE ||
          g_k2locNeePipeline == VK_NULL_HANDLE ||
          g_k2locGlossyPipeline == VK_NULL_HANDLE ||
          g_k2iPipeline == VK_NULL_HANDLE) {
        return false;
      }
      createK2DirectImage(width, height);
      ensureK2iCompactResources(width, height);

      const uint32_t giBounces =
          g_perfGiBounces.load(std::memory_order_relaxed);
      if (giBounces > 0u && g_sharcZeroed && g_sharcBuffersReady &&
          g_matReuseBuffer != VK_NULL_HANDLE && sharcUpdateEnabled()) {
        ensureSharcUpdatePipeline();
      }
      const bool sharcActive = (giBounces > 0u) && g_sharcZeroed &&
                               g_sharcBuffersReady && sharcUpdateEnabled() &&
                               (g_sharcUpdatePipeline != VK_NULL_HANDLE);

      auto traceIndirect = getCmdTraceRaysIndirect();
      const bool useMatResolveCompute =
          traceRaysIndirectSupported() && traceIndirect != nullptr &&
          g_k2MatResolvePipeline != VK_NULL_HANDLE &&
          g_k2WaterPipeline != VK_NULL_HANDLE &&
          s_k2iCompactPipelineLayout != VK_NULL_HANDLE &&
          g_k2iCompactBuffer != VK_NULL_HANDLE &&
          g_k2iCompactBufferAddress != 0u && g_k2DirectView != VK_NULL_HANDLE &&
          g_matReuseBuffer != VK_NULL_HANDLE && matReuseLegsEnabled() &&
          !matReuseAssertEnabled() && slots == 1u &&
          g_cameraUboHost.perfSerAb[3] != 0u;

      if (kMEGA_COMPACT_TERRAIN_HEIGHT_CULL &&
          s_megaTerrainHeightSet != VK_NULL_HANDLE &&
          g_terrainHeightView != VK_NULL_HANDLE &&
          g_terrainHeightSampler != VK_NULL_HANDLE &&
          (s_megaTerrainHeightBoundView != g_terrainHeightView ||
           s_megaTerrainHeightBoundSampler != g_terrainHeightSampler)) {
        VkDescriptorImageInfo thImg{};
        thImg.sampler = g_terrainHeightSampler;
        thImg.imageView = g_terrainHeightView;
        thImg.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet thWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        thWrite.dstSet = s_megaTerrainHeightSet;
        thWrite.dstBinding = 0u;
        thWrite.descriptorCount = 1u;
        thWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        thWrite.pImageInfo = &thImg;
        vkUpdateDescriptorSets(g_device, 1u, &thWrite, 0u, nullptr);
        s_megaTerrainHeightBoundView = g_terrainHeightView;
        s_megaTerrainHeightBoundSampler = g_terrainHeightSampler;
      }
      const bool useMegaCompact =
          traceRaysIndirectSupported() && traceIndirect != nullptr &&
          g_k2MegaCompactPipeline != VK_NULL_HANDLE &&
          s_k2iCompactPipelineLayout != VK_NULL_HANDLE &&
          (!kMEGA_COMPACT_TERRAIN_HEIGHT_CULL ||
           (s_k2MegaCompactPipelineLayout != VK_NULL_HANDLE &&
            s_megaTerrainHeightSet != VK_NULL_HANDLE &&
            s_megaTerrainHeightBoundView != VK_NULL_HANDLE)) &&
          g_k2iCompactBuffer != VK_NULL_HANDLE &&
          g_k2iCompactBufferAddress != 0u && g_k2DirectView != VK_NULL_HANDLE &&
          g_k2GiTraceView != VK_NULL_HANDLE &&
          g_sparseActiveMaskImage != VK_NULL_HANDLE &&
          g_matReuseBuffer != VK_NULL_HANDLE && matReuseLegsEnabled() &&
          slots == 1u && g_cameraUboHost.giHalfParams[0] == 0.0f;

      const int sparsePct = sparseRatePercent();
      const float effectiveSparsePct = g_cameraUboHost.sparseParams[1];
      static constexpr bool kMEGA_COMPACT_SUNB_SPARSE_EXACT_CULL = true;
      const bool nrdActive =
          (g_denoiserMode.load(std::memory_order_relaxed) == DENOISER_MODE_NRD);
      const uint32_t sunBMode =
          (kMEGA_COMPACT_SUNB_SPARSE_EXACT_CULL && !nrdActive &&
           sparsePct > 0 && sparsePct < 100 && effectiveSparsePct > 0.0f &&
           effectiveSparsePct < 100.0f)
              ? 2u
              : 1u;
      const bool zeroSceneLights =
          (g_vptTotalEmitterCount.load(std::memory_order_relaxed) == 0u) &&
          (g_localLightGpuCount == 0u) && (g_dynamicLightUpload.count == 0u);
      // 2026-12-30 Batch 6 (ReSTIR DI Ultra-Fast):
      // Replace full-screen 857K-thread ReSTIR-InactiveCarry (~0.7ms + 77MB/frame)
      // with self-stamped frame-generation tags + 4x2 sparse-block active-snap in
      // Spatial + 5-tap L2-local Temporal reprojection + indirect compact Spatial dispatch.
      // Rollback: set kRESTIR_ACTIVE_SNAP_NO_CARRY_OPT = false.
      static constexpr bool kRESTIR_ACTIVE_SNAP_NO_CARRY_OPT = true;
      const bool restirActiveSnapNoCarry =
          kRESTIR_ACTIVE_SNAP_NO_CARRY_OPT && useMegaCompact &&
          !zeroSceneLights && (sparsePct > 0 && sparsePct < 100) &&
          (effectiveSparsePct > 0.0f && effectiveSparsePct < 100.0f) &&
          g_vptRestirSpatialActiveFrame &&
          (g_vptRestirSpatialPipeline != VK_NULL_HANDLE) &&
          (s_neeInputBuffer != VK_NULL_HANDLE) && (s_neeInputAddress != 0ull) &&
          kK2_LOC_NEE_INLINE_COMPUTE_OPT &&
          (s_k2locNeeInlinePipeline != VK_NULL_HANDLE);
      static constexpr bool kRESTIR_INACTIVE_CARRY_COMPUTE_OPT = true;
      const bool restirInactiveCarryCompute =
          !restirActiveSnapNoCarry && kRESTIR_INACTIVE_CARRY_COMPUTE_OPT &&
          !zeroSceneLights && (sparsePct > 0 && sparsePct < 100) &&
          (effectiveSparsePct > 0.0f && effectiveSparsePct < 100.0f) &&
          (g_cameraUboHost.sparseParams[0] >= 0.5f) &&
          (g_cameraUboHost.sparseParams[2] > 0.5f) &&
          (g_vptRestirInactiveCarryPipeline != VK_NULL_HANDLE);
      const uint32_t neeMode =
          zeroSceneLights
              ? 0u
              : ((sparsePct > 0 && sparsePct < 100)
                     ? ((restirInactiveCarryCompute || restirActiveSnapNoCarry)
                            ? 3u
                            : ((g_cameraUboHost.sparseParams[0] < 0.5f ||
                                g_cameraUboHost.sparseParams[2] <= 0.5f)
                                   ? 1u
                                   : 2u))
                     : 2u);
      const uint32_t giMode =
          (giBounces == 0u) ? 0u
                            : ((sparsePct > 0 && sparsePct < 100) ? 1u : 2u);
      const uint32_t cap = g_k2iCompactCapacityPixels;

      // 2026-12-29 ReSTIR PT Enhanced (optional UI toggle, default OFF = 0 VRAM / 0 cost).
      const int restirPtModeReq = g_restirPtGiMode.load();
      bool restirPtActive = false;
      const uint32_t restirPrevSlot = g_cameraUboHost.historyReadIndex & 1u;
      const uint32_t restirCurrSlot = 1u - restirPrevSlot;
      if (restirPtModeReq != RESTIR_PT_GI_OFF && giBounces > 0u &&
          useMegaCompact && (g_cameraUboHost.giRayParams[1] <= 0.5f)) {
        // Resources are lazily allocated/grown safely in ensureK2iCompactResources()
        // BEFORE command recording (with FGDeviceWaitIdle). Never reallocate mid-cmd!
        const uint32_t neededPixels = width * height;
        restirPtActive = (s_restirPtPipelineLayout != VK_NULL_HANDLE) &&
                         (s_restirPtDupMapPipeline != VK_NULL_HANDLE) &&
                         (s_restirPtTemporalPipeline != VK_NULL_HANDLE) &&
                         (s_restirPtSpatialPipeline != VK_NULL_HANDLE) &&
                         (s_restirPtResAddresses[0] != 0ull) &&
                         (s_restirPtResAddresses[1] != 0ull) &&
                         (s_restirPtDupAddress != 0ull) &&
                         (s_restirPtCapacity >= neededPixels) &&
                         (s_restirPtAllocWidth == width) &&
                         (s_restirPtAllocHeight == height);
      }
      if (!restirPtActive) {
        s_restirPtConsecutiveFrames = 0u;
      }

      static constexpr bool kFUSE_COMPACT_HEADER_CLEAR = true;
      bool megaHeadersPreCleared = false;

      if (useMatResolveCompute) {
        // 2026-12-10 Round 2A #5: 省掉 K1 后的冗余 RT->RT 屏障，并在
        // useMegaCompact 时把 Slots 0..5 (192 B) 合并为单次 vkCmdUpdateBuffer
        // 一次性清零（K2-MatResolve/K2-Water 仅读写 Slot 0，Slots 1..5 独立）。
        VkMemoryBarrier preWaterUpdate{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        preWaterUpdate.srcAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
                                       VK_ACCESS_SHADER_READ_BIT |
                                       VK_ACCESS_SHADER_WRITE_BIT;
        preWaterUpdate.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                 VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u,
                             &preWaterUpdate, 0u, nullptr, 0u, nullptr);

        if (kFUSE_COMPACT_HEADER_CLEAR && useMegaCompact) {
          const uint32_t rptModeVal =
              restirPtActive ? static_cast<uint32_t>(restirPtModeReq) : 0u;
          const uint64_t rptCurrBda =
              restirPtActive ? s_restirPtResAddresses[restirCurrSlot] : 0ull;
          const CompactSlotHeaderHost allHdrs[6] = {
              {0u, 1u, 1u, 1u, 0u, 0u, rptModeVal, 0u},
              {0u, 1u, 1u, sunBMode, 0u, 1u * cap, 0u,
               static_cast<uint32_t>(rptCurrBda & 0xFFFFFFFFull)},
              {0u, 1u, 1u, neeMode, 0u, 2u * cap, 0u,
               static_cast<uint32_t>(rptCurrBda >> 32u)},
              {0u, 1u, 1u, 1u, 0u, 3u * cap, 0u, 0u},
              {0u, 1u, 1u, giMode, 0u, 4u * cap, 0u, 0u},
              {0u, 1u, 1u, sharcActive ? 1u : 0u, 0u, 5u * cap, 0u, 0u},
          };
          vkCmdUpdateBuffer(cmd, g_k2iCompactBuffer, 0ull, sizeof(allHdrs),
                            allHdrs);
          if (kVOXEL_SHARC_GI_OPT &&
              s_voxelSharcCompactBuffer != VK_NULL_HANDLE) {
            const uint32_t voxelHdr[4] = {0u, 1u, 1u, 0u};
            vkCmdUpdateBuffer(cmd, s_voxelSharcCompactBuffer, 0ull,
                              sizeof(voxelHdr), voxelHdr);
          }
          if (kK2_SUNB_INLINE_COMPUTE_OPT &&
              s_sunBInputBuffer != VK_NULL_HANDLE) {
            const uint32_t sunBHdr[4] = {0u, 1u, 1u, 0u};
            vkCmdUpdateBuffer(cmd, s_sunBInputBuffer, 0ull, sizeof(sunBHdr),
                              sunBHdr);
          }
          if (kK2_LOC_NEE_INLINE_COMPUTE_OPT &&
              s_neeInputBuffer != VK_NULL_HANDLE) {
            const uint32_t neeHdr[4] = {0u, 1u, 1u, 0u};
            vkCmdUpdateBuffer(cmd, s_neeInputBuffer, 0ull, sizeof(neeHdr),
                              neeHdr);
          }
          megaHeadersPreCleared = true;
        } else {
          const CompactSlotHeaderHost waterHdr{0u, 1u, 1u, 1u, 0u, 0u, 0u, 0u};
          vkCmdUpdateBuffer(cmd, g_k2iCompactBuffer, 0ull,
                            sizeof(CompactSlotHeaderHost), &waterHdr);
        }

        VkMemoryBarrier xferToMatRes{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        xferToMatRes.srcAccessMask =
            VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        xferToMatRes.dstAccessMask =
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_TRANSFER_BIT |
                                 VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                                 (volRestirStage0Ran
                                      ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                                      : 0u),
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                             &xferToMatRes, 0u, nullptr, 0u, nullptr);

        {
          ScopedVkDebugLabel matResLabel(cmd, "K2-MatResolve");
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            g_k2MatResolvePipeline);
          vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                  s_k2iCompactPipelineLayout, 0u, 1u,
                                  &g_rayTracingDescriptorSet, 0u, nullptr);
          vkCmdDispatch(cmd, (width + 15u) / 16u, (height + 15u) / 16u, 1u);
        }

        // 2026-12-25 (§140 P1): Far-Voxel Brick RT 与 K2-Mat-Resolve 同波并发，
        // 共用下方 matResToWater 屏障（0 额外屏障，且 K1 ptLanding 精确门控跳过
        // 60%-97% 近场像素）。
        recordFarVoxelRtDeferredTrace(cmd, /*emitTrailingBarrier=*/false);

        VkMemoryBarrier matResToWater{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        matResToWater.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        matResToWater.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
                                      VK_ACCESS_SHADER_READ_BIT |
                                      VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                                 VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0u, 1u, &matResToWater, 0u, nullptr, 0u, nullptr);

        {
          ScopedVkDebugLabel waterLabel(cmd, "K2-Water");
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                            g_k2WaterPipeline);
          vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                  g_rayTracingPipelineLayout, 0u, 1u,
                                  &g_rayTracingDescriptorSet, 0u, nullptr);
          rtCheckpoint(cmd, "k1k2:trace-k2suna");
          traceIndirect(cmd, &g_k2WaterRaygenRegion, &g_k2WaterMissRegion,
                        &g_k2WaterHitRegion, &g_k2WaterCallableRegion,
                        g_k2iCompactBufferAddress);
        }
        (void)recordVolumeRestirWaveStage(cmd, 1u);
      } else {
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0u, 1u, &k1k2Barrier, 0u, nullptr, 0u, nullptr);

        recordFarVoxelRtDeferredTrace(cmd, /*emitTrailingBarrier=*/true);

        ScopedVkDebugLabel sunALabel(cmd, "K2-SunA");
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                          g_k2sunAPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                g_rayTracingPipelineLayout, 0u, 1u,
                                &g_rayTracingDescriptorSet, 0u, nullptr);
        rtCheckpoint(cmd, "k1k2:trace-k2suna");
        trace(cmd, &g_k2sunARaygenRegion, &g_k2sunAMissRegion,
              &g_k2sunAHitRegion, &g_k2sunACallableRegion, width, height, 1u);
      }
      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2SUNA);
      rtCheckpoint(cmd, "k1k2:post-k2suna");
      if (logTrace)
        RTLog("[K1/K2] post trace-k2suna");

      if (useMegaCompact) {
        if (megaHeadersPreCleared) {
          VkMemoryBarrier waterToComp{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
          waterToComp.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
          waterToComp.dstAccessMask =
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
          vkCmdPipelineBarrier(cmd,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                   VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                               &waterToComp, 0u, nullptr, 0u, nullptr);
        } else {
          const CompactSlotHeaderHost megaHdrs[5] = {
              {0u, 1u, 1u, sunBMode, 0u, 1u * cap, 0u, 0u},
              {0u, 1u, 1u, neeMode, 0u, 2u * cap, 0u, 0u},
              {0u, 1u, 1u, 1u, 0u, 3u * cap, 0u, 0u},
              {0u, 1u, 1u, giMode, 0u, 4u * cap, 0u, 0u},
              {0u, 1u, 1u, sharcActive ? 1u : 0u, 0u, 5u * cap, 0u, 0u},
          };

          VkMemoryBarrier preUpdateBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
          preUpdateBarrier.srcAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
          preUpdateBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u,
                               &preUpdateBarrier, 0u, nullptr, 0u, nullptr);

          vkCmdUpdateBuffer(cmd, g_k2iCompactBuffer,
                            sizeof(CompactSlotHeaderHost), sizeof(megaHdrs),
                            megaHdrs);
          if (kVOXEL_SHARC_GI_OPT &&
              s_voxelSharcCompactBuffer != VK_NULL_HANDLE) {
            const uint32_t voxelHdr[4] = {0u, 1u, 1u, 0u};
            vkCmdUpdateBuffer(cmd, s_voxelSharcCompactBuffer, 0ull,
                              sizeof(voxelHdr), voxelHdr);
          }
          if (kK2_SUNB_INLINE_COMPUTE_OPT &&
              s_sunBInputBuffer != VK_NULL_HANDLE) {
            const uint32_t sunBHdr[4] = {0u, 1u, 1u, 0u};
            vkCmdUpdateBuffer(cmd, s_sunBInputBuffer, 0ull, sizeof(sunBHdr),
                              sunBHdr);
          }
          if (kK2_LOC_NEE_INLINE_COMPUTE_OPT &&
              s_neeInputBuffer != VK_NULL_HANDLE) {
            const uint32_t neeHdr[4] = {0u, 1u, 1u, 0u};
            vkCmdUpdateBuffer(cmd, s_neeInputBuffer, 0ull, sizeof(neeHdr),
                              neeHdr);
          }

          VkMemoryBarrier xferToComp{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
          xferToComp.srcAccessMask =
              VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
          xferToComp.dstAccessMask =
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
          vkCmdPipelineBarrier(cmd,
                               VK_PIPELINE_STAGE_TRANSFER_BIT |
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                   VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                               &xferToComp, 0u, nullptr, 0u, nullptr);
        }

        // 2026-12-16 Arch Opt: True Concurrent Wave-Graph (0 extra queues, 100%
        // Streamline-safe):
        //   Pre-Wave1: K2-Mega-Compact + Caustic buffer clear (fused into
        //   compToTrace barrier) Wave 1: SHaRC-Update || K2-SunB ||
        //   K2-Loc-Glossy || Caustic-Mode5 Wave 2: K2-Loc-NEE || SHaRC-Resolve
        //   || Caustic-Mode2 Wave 3: Caustic-Mode0 (writes k2DirectImage) ||
        //   K2-I-Trace (writes k2GiTraceImage) Wave 4: K2-I-Compose
        static constexpr bool kK2_GLOSSY_SUNB_OVERLAP = true;
        // 2026-12-24/25 (§136/§137/§138): 实机证伪回退（与 §113 同源）：
        //   把 K2-SunB + K2-Loc-NEE + K2-Loc-Glossy 三路大体积不连贯 RT
        //   管线塞进同一 Wave 导致 L1/BVH 缓存争抢且把原本隐藏在 Wave 2 的
        //   SHaRC-Resolve/CloudFogWave2 暴露成 +0.60 ms 独立 Compute 波。保留
        //   binding 118 k2LocalDirectImage（零 RMW 收益）， 恢复 2-Wave
        //   错峰执行。
        static constexpr bool kK2_SUPERWAVE12_FUSION_OPT = false;
        static constexpr bool kSHARC_RESOLVE_CAUSTIC_OVERLAP = true;
        static constexpr bool kTC_WAVE_OVERLAP_OPT = true;
        static constexpr bool kSHARC_RESOLVE_WAVE2_OVERLAP_OPT = true;
        // 2026-12-21 §113 实机证伪：把带 TLAS rayQuery 的 Fog-Light 移进 Wave 3
        // 会与 K2-I-Trace 争抢 RT 核心与 BVH 缓存，导致 k2it 2.30->3.53 ms
        // (+1.23 ms)。保持关闭。
        static constexpr bool kCLOUD_FOG_SHIFT_WAVE2_TO_WAVE3_OPT = false;

        TcHardcoreWaveContext tcWave{};
        if (kTC_WAVE_OVERLAP_OPT) {
          prepareTranslucentCausticHardcoreWave(cmd, width, height,
                                                megaHeadersPreCleared, tcWave);
        }
        const bool cloudFogWaveActive =
            prepareCloudFogWaveOverlap(cmd, g_cloudFogWaveCtx);

        const uint32_t sharcModeValHost =
            (g_cameraUboHost.sharcCacheParams[0] != 0u)
                ? (g_cameraUboHost.sharcCacheParams[3] & 0xFFu)
                : 0u;
        const bool voxelSharcGiActive =
            kVOXEL_SHARC_GI_OPT && (giBounces > 0u) &&
            (sharcModeValHost == 2u || sharcModeValHost == 3u) &&
            (s_k2iVoxelSharcPipeline != VK_NULL_HANDLE) &&
            (s_voxelSharcCompactBuffer != VK_NULL_HANDLE) &&
            (s_voxelSharcCompactAddress != 0ull) && (g_vliPageCapacity > 0u);
        const bool stgiResampleActive =
            !restirPtActive && kSTGI_RESAMPLE_OPT && (giBounces > 0u) &&
            (g_cameraUboHost.giRayParams[1] <= 0.5f) &&
            (s_k2iStgiResolvePipeline != VK_NULL_HANDLE) &&
            (s_stgiMetaAddresses[0] != 0ull) &&
            (s_stgiMetaAddresses[1] != 0ull) &&
            (g_giTemporalHistoryImages[0] != VK_NULL_HANDLE) &&
            (g_giTemporalHistoryImages[1] != VK_NULL_HANDLE) &&
            (g_giTemporalHistoryWidth == width) &&
            (g_giTemporalHistoryHeight == height);
        if (restirPtActive && s_restirPtNeedsClear) {
          vkCmdFillBuffer(cmd, s_restirPtResBuffers[0], 0ull, VK_WHOLE_SIZE,
                          0u);
          vkCmdFillBuffer(cmd, s_restirPtResBuffers[1], 0ull, VK_WHOLE_SIZE,
                          0u);
          vkCmdFillBuffer(cmd, s_restirPtDupBuffer, 0ull, VK_WHOLE_SIZE, 0u);
          VkMemoryBarrier rptClearBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
          rptClearBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          rptClearBar.dstAccessMask =
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
          vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0u, 1u, &rptClearBar, 0u, nullptr, 0u, nullptr);
          s_restirPtNeedsClear = false;
          s_restirPtConsecutiveFrames = 0u;
        }
        if (stgiResampleActive && s_stgiMetaNeedsClear) {
          vkCmdFillBuffer(cmd, s_stgiMetaBuffers[0], 0ull, VK_WHOLE_SIZE, 0u);
          vkCmdFillBuffer(cmd, s_stgiMetaBuffers[1], 0ull, VK_WHOLE_SIZE, 0u);
          VkMemoryBarrier stgiClearBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
          stgiClearBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          stgiClearBar.dstAccessMask =
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
          vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                               &stgiClearBar, 0u, nullptr, 0u, nullptr);
          s_stgiMetaNeedsClear = false;
        }
        const bool sunBInlineComputeActive =
            kK2_SUNB_INLINE_COMPUTE_OPT &&
            (s_k2sunBInlinePipeline != VK_NULL_HANDLE) &&
            (s_sunBInputBuffer != VK_NULL_HANDLE) &&
            (s_sunBInputAddress != 0ull);
        const bool neeInlineComputeActive =
            kK2_LOC_NEE_INLINE_COMPUTE_OPT && !zeroSceneLights &&
            (s_k2locNeeInlinePipeline != VK_NULL_HANDLE) &&
            (s_neeInputBuffer != VK_NULL_HANDLE) && (s_neeInputAddress != 0ull);
        const bool terrainHeightCullActive =
            kMEGA_COMPACT_TERRAIN_HEIGHT_CULL &&
            (s_megaTerrainHeightBoundView != VK_NULL_HANDLE) &&
            g_terrainHeightBuilt &&
            (g_terrainHeightLayout == VK_IMAGE_LAYOUT_GENERAL) &&
            (std::fabs(g_cameraUboHost.weatherParams[2] - 1.0f) < 0.25f);
        const float thCenterX =
            std::floor(g_terrainHeightBuiltCenter[0] / 4.0f) * 4.0f;
        const float thCenterZ =
            std::floor(g_terrainHeightBuiltCenter[1] / 4.0f) * 4.0f;
        uint32_t thCenterXBits = 0u;
        uint32_t thCenterZBits = 0u;
        std::memcpy(&thCenterXBits, &thCenterX, sizeof(uint32_t));
        std::memcpy(&thCenterZBits, &thCenterZ, sizeof(uint32_t));
        const uint32_t megaFlags =
            (voxelSharcGiActive ? 1u : 0u) | (stgiResampleActive ? 2u : 0u) |
            (sunBInlineComputeActive ? 4u : 0u) |
            (neeInlineComputeActive ? 8u : 0u) |
            (terrainHeightCullActive ? 16u : 0u) |
            (restirPtActive ? ((restirPtModeReq == RESTIR_PT_GI_BALANCED)
                                   ? 32u
                                   : 64u)
                            : 0u) |
            (restirActiveSnapNoCarry ? 128u : 0u);
        const uint32_t megaPush[16] = {
            static_cast<uint32_t>(g_vliSolidBitmaskAddress & 0xFFFFFFFFull),
            static_cast<uint32_t>(g_vliSolidBitmaskAddress >> 32u),
            (g_vliSolidBitmaskAddress != 0ull) ? g_vliPageCapacity : 0u,
            megaFlags,
            static_cast<uint32_t>(s_voxelSharcCompactAddress & 0xFFFFFFFFull),
            static_cast<uint32_t>(s_voxelSharcCompactAddress >> 32u),
            width,
            height,
            static_cast<uint32_t>(s_sunBInputAddress & 0xFFFFFFFFull),
            static_cast<uint32_t>(s_sunBInputAddress >> 32u),
            static_cast<uint32_t>(s_neeInputAddress & 0xFFFFFFFFull),
            static_cast<uint32_t>(s_neeInputAddress >> 32u),
            thCenterXBits,
            thCenterZBits,
            0u,
            0u};
        {
          ScopedVkDebugLabel megaLabel(cmd, "K2-Mega-Compact");
          const VkPipelineLayout megaLayout =
              kMEGA_COMPACT_TERRAIN_HEIGHT_CULL ? s_k2MegaCompactPipelineLayout
                                                : s_k2iCompactPipelineLayout;
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            g_k2MegaCompactPipeline);
          if (kMEGA_COMPACT_TERRAIN_HEIGHT_CULL) {
            VkDescriptorSet megaSets[2] = {g_rayTracingDescriptorSet,
                                           s_megaTerrainHeightSet};
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                    megaLayout, 0u, 2u, megaSets, 0u, nullptr);
          } else {
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                    megaLayout, 0u, 1u,
                                    &g_rayTracingDescriptorSet, 0u, nullptr);
          }
          vkCmdPushConstants(cmd, megaLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                             sizeof(megaPush), megaPush);
          vkCmdDispatch(cmd, (width + 15u) / 16u, (height + 15u) / 16u, 1u);
        }

        const bool doVisCopy = kAUTO_INVISIBLE_SKY_LOD_CLOUD_CULL &&
                               (s_visReadbackBuffer != VK_NULL_HANDLE) &&
                               (s_visReadbackMapped != nullptr) &&
                               (g_k2iCompactBuffer != VK_NULL_HANDLE);
        VkMemoryBarrier compToTrace{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        compToTrace.srcAccessMask =
            VK_ACCESS_SHADER_WRITE_BIT |
            (tcWave.active ? VK_ACCESS_TRANSFER_WRITE_BIT : 0u);
        compToTrace.dstAccessMask =
            VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT |
            VK_ACCESS_SHADER_WRITE_BIT |
            (doVisCopy ? VK_ACCESS_TRANSFER_READ_BIT : 0u);
        vkCmdPipelineBarrier(
            cmd,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                (tcWave.active ? VK_PIPELINE_STAGE_TRANSFER_BIT : 0u),
            VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                ((tcWave.active || voxelSharcGiActive || stgiResampleActive ||
                  sunBInlineComputeActive || neeInlineComputeActive)
                     ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                     : 0u) |
                (doVisCopy ? VK_PIPELINE_STAGE_TRANSFER_BIT : 0u),
            0u, 1u, &compToTrace, 0u, nullptr, 0u, nullptr);
        const uint32_t rbSlot = static_cast<uint32_t>(
            g_perfL10FrameSerial & (VIS_READBACK_SLOTS - 1u));
        if (doVisCopy) {
          VkBufferCopy visCopy{};
          visCopy.srcOffset = 0ull;
          visCopy.dstOffset =
              static_cast<VkDeviceSize>(rbSlot) * VIS_READBACK_SLOT_BYTES;
          visCopy.size = VIS_READBACK_HDR_BYTES;
          vkCmdCopyBuffer(cmd, g_k2iCompactBuffer, s_visReadbackBuffer, 1u,
                          &visCopy);
          if (s_sunBInputBuffer != VK_NULL_HANDLE) {
            VkBufferCopy sbCopy{};
            sbCopy.srcOffset = 0ull;
            sbCopy.dstOffset =
                static_cast<VkDeviceSize>(rbSlot) * VIS_READBACK_SLOT_BYTES +
                VIS_READBACK_HDR_BYTES;
            sbCopy.size = 16ull;
            vkCmdCopyBuffer(cmd, s_sunBInputBuffer, s_visReadbackBuffer, 1u,
                            &sbCopy);
          }
          if (s_voxelSharcCompactBuffer != VK_NULL_HANDLE) {
            VkBufferCopy vxCopy{};
            vxCopy.srcOffset = 0ull;
            vxCopy.dstOffset =
                static_cast<VkDeviceSize>(rbSlot) * VIS_READBACK_SLOT_BYTES +
                VIS_READBACK_HDR_BYTES + 16ull;
            vxCopy.size = 16ull;
            vkCmdCopyBuffer(cmd, s_voxelSharcCompactBuffer, s_visReadbackBuffer,
                            1u, &vxCopy);
          }
          if (s_neeInputBuffer != VK_NULL_HANDLE) {
            VkBufferCopy niCopy{};
            niCopy.srcOffset = 0ull;
            niCopy.dstOffset =
                static_cast<VkDeviceSize>(rbSlot) * VIS_READBACK_SLOT_BYTES +
                VIS_READBACK_HDR_BYTES + 64ull;
            niCopy.size = 16ull;
            vkCmdCopyBuffer(cmd, s_neeInputBuffer, s_visReadbackBuffer, 1u,
                            &niCopy);
          }
          s_visReadbackSlotFrame[rbSlot] = g_perfL10FrameSerial;
        }

        auto recordK2LocGlossy = [&]() {
          ScopedVkDebugLabel glossyLabel(cmd, "K2-Loc-Glossy");
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                            g_k2locGlossyPipeline);
          vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                  g_rayTracingPipelineLayout, 0u, 1u,
                                  &g_rayTracingDescriptorSet, 0u, nullptr);
          traceIndirect(
              cmd, &g_k2locGlossyRaygenRegion, &g_k2locGlossyMissRegion,
              &g_k2locGlossyHitRegion, &g_k2locGlossyCallableRegion,
              g_k2iCompactBufferAddress + 3ull * sizeof(CompactSlotHeaderHost));
        };

        const bool restirWave3Candidate =
            kRESTIR_WAVE3_OVERLAP_OPT && g_vptRestirSpatialActiveFrame &&
            (g_vptRestirSpatialPipeline != VK_NULL_HANDLE);
        const bool sharcWave2Resolve =
            kSHARC_RESOLVE_WAVE2_OVERLAP_OPT && sharcActive &&
            (!g_vptRestirSpatialActiveFrame || restirWave3Candidate);
        const bool restirWave3Overlap =
            restirWave3Candidate && (!sharcActive || sharcWave2Resolve);

        const bool superWave12Active = kK2_SUPERWAVE12_FUSION_OPT &&
                                       (g_k2LocalDirectView != VK_NULL_HANDLE);

        // 2026-12-26 (§151-B 实机证伪回退 §152): Wave 2 已有 K2-Loc-NEE +
        // Fog-Light + SHaRC-Resolve + Caustic-Mode2 + VolReSTIR 五路负载，迁入
        // Clouds-March 触发 L2/SM 争抢（k2loc 1.93->4.40ms / max 7.37ms），且
        // Clouds-Resolve 进 Wave 3 挤压 K2-I-Trace（0.61->1.14ms）。保持关闭。
        static constexpr bool kCLOUD_MARCH_WAVE2_CITY_OPT = false;
        if (cloudFogWaveActive && kCLOUD_MARCH_WAVE2_CITY_OPT &&
            !superWave12Active && !kCLOUD_FOG_SHIFT_WAVE2_TO_WAVE3_OPT &&
            g_cloudFogWaveCtx.cloudOverlapped && !zeroSceneLights &&
            (g_localLightGpuCount >= 64u ||
             g_vptTotalEmitterCount.load(std::memory_order_relaxed) >= 64u)) {
          g_cloudFogWaveCtx.cloudShiftToWave2 = true;
        }

        bool volRestirStage3Ran = false;

        if (superWave12Active) {
          // =========================================================================
          // 2026-12-24/25 (§136/§137) Super-Wave 1+2 Fusion (100% 逐位无损):
          //   同时支持现役直出 .rgen 与内联 Compute 路径：
          //   Phase A (全并发，0 中间屏障):
          //     CloudFogWave1 || TcHardcoreMode5 || SHaRC-Update ||
          //     K2-Loc-Glossy || ReSTIR-InactiveCarry || K2-SunB
          //     (RT或InlineComp) || K2-Loc-NEE (RT或InlineComp)
          //   Single Barrier (superWaveAtoB)
          //   Phase B (直出 .rgen 下仅含极轻 Compute 波 ~0.25ms):
          //     CloudFogWave2 || TcHardcoreMode2 || SHaRC-Resolve [|| Inline
          //     RT-Fallbacks]
          // =========================================================================
          if (cloudFogWaveActive) {
            recordCloudFogWave1(cmd, g_cloudFogWaveCtx);
          }
          if (tcWave.active) {
            recordTcHardcoreMode5(cmd, tcWave);
          }
          if (sharcActive) {
            ScopedVkDebugLabel sharcUpLabel(cmd, "SHaRC-Update");
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                              g_sharcUpdatePipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                    g_rayTracingPipelineLayout, 0u, 1u,
                                    &g_rayTracingDescriptorSet, 0u, nullptr);
            traceIndirect(cmd, &g_sharcUpdateRaygenRegion,
                          &g_sharcUpdateMissRegion, &g_sharcUpdateHitRegion,
                          &g_sharcUpdateCallableRegion,
                          g_k2iCompactBufferAddress +
                              5ull * sizeof(CompactSlotHeaderHost));
          }
          if (kK2_GLOSSY_SUNB_OVERLAP) {
            recordK2LocGlossy();
          }
          if (restirInactiveCarryCompute) {
            recordVPTRestirInactiveCarryPass(cmd, width, height);
          }
          if (sunBInlineComputeActive) {
            ScopedVkDebugLabel sunBCompLabel(cmd, "K2-SunB-Inline-Comp");
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                              s_k2sunBInlinePipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                    s_k2iCompactPipelineLayout, 0u, 1u,
                                    &g_rayTracingDescriptorSet, 0u, nullptr);
            const uint32_t sunBPush[8] = {
                static_cast<uint32_t>(s_sunBInputAddress & 0xFFFFFFFFull),
                static_cast<uint32_t>(s_sunBInputAddress >> 32u),
                0u,
                0u,
                static_cast<uint32_t>(g_vliSolidBitmaskAddress & 0xFFFFFFFFull),
                static_cast<uint32_t>(g_vliSolidBitmaskAddress >> 32u),
                (g_vliSolidBitmaskAddress != 0ull) ? g_vliPageCapacity : 0u,
                0u};
            vkCmdPushConstants(cmd, s_k2iCompactPipelineLayout,
                               VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                               sizeof(sunBPush), sunBPush);
            rtCheckpoint(cmd, "k1k2:trace-k2sunb");
            vkCmdDispatchIndirect(cmd, s_sunBInputBuffer, 0ull);
          } else {
            ScopedVkDebugLabel sunBLabel(cmd, "K2-SunB");
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                              g_k2sunBPipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                    g_rayTracingPipelineLayout, 0u, 1u,
                                    &g_rayTracingDescriptorSet, 0u, nullptr);
            rtCheckpoint(cmd, "k1k2:trace-k2sunb");
            traceIndirect(cmd, &g_k2sunBRaygenRegion, &g_k2sunBMissRegion,
                          &g_k2sunBHitRegion, &g_k2sunBCallableRegion,
                          g_k2iCompactBufferAddress +
                              1ull * sizeof(CompactSlotHeaderHost));
          }
          if (!zeroSceneLights) {
            if (neeInlineComputeActive) {
              ScopedVkDebugLabel neeCompLabel(cmd, "K2-Loc-NEE-Inline-Comp");
              vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                s_k2locNeeInlinePipeline);
              vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                      s_k2iCompactPipelineLayout, 0u, 1u,
                                      &g_rayTracingDescriptorSet, 0u, nullptr);
              const uint32_t neePush[8] = {
                  static_cast<uint32_t>(s_neeInputAddress & 0xFFFFFFFFull),
                  static_cast<uint32_t>(s_neeInputAddress >> 32u),
                  0u,
                  0u,
                  static_cast<uint32_t>(g_vliSolidBitmaskAddress &
                                        0xFFFFFFFFull),
                  static_cast<uint32_t>(g_vliSolidBitmaskAddress >> 32u),
                  (g_vliSolidBitmaskAddress != 0ull) ? g_vliPageCapacity : 0u,
                  0u};
              vkCmdPushConstants(cmd, s_k2iCompactPipelineLayout,
                                 VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                                 sizeof(neePush), neePush);
              vkCmdDispatchIndirect(cmd, s_neeInputBuffer, 0ull);
            } else {
              ScopedVkDebugLabel neeLabel(cmd, "K2-Loc-NEE");
              vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                g_k2locNeePipeline);
              vkCmdBindDescriptorSets(cmd,
                                      VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                      g_rayTracingPipelineLayout, 0u, 1u,
                                      &g_rayTracingDescriptorSet, 0u, nullptr);
              traceIndirect(cmd, &g_k2locNeeRaygenRegion, &g_k2locNeeMissRegion,
                            &g_k2locNeeHitRegion, &g_k2locNeeCallableRegion,
                            g_k2iCompactBufferAddress +
                                2ull * sizeof(CompactSlotHeaderHost));
            }
          }
          writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2SUNB);
          rtCheckpoint(cmd, "k1k2:post-k2sunb");
          if (logTrace)
            RTLog("[K1/K2] post superwave12-phaseA");

          const bool needInlineFb =
              sunBInlineComputeActive ||
              (!zeroSceneLights && neeInlineComputeActive);
          const bool hasPhaseB =
              needInlineFb || sharcWave2Resolve || tcWave.active ||
              (cloudFogWaveActive && !kCLOUD_FOG_SHIFT_WAVE2_TO_WAVE3_OPT);

          if (hasPhaseB) {
            if (cloudFogWaveActive && !kCLOUD_FOG_SHIFT_WAVE2_TO_WAVE3_OPT) {
              recordCloudFogWave1To2Barrier(cmd, g_cloudFogWaveCtx);
            }
            VkMemoryBarrier superWaveAtoB{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            superWaveAtoB.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            superWaveAtoB.dstAccessMask =
                (needInlineFb ? VK_ACCESS_INDIRECT_COMMAND_READ_BIT : 0u) |
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                ((doVisCopy && needInlineFb) ? VK_ACCESS_TRANSFER_READ_BIT
                                             : 0u);
            vkCmdPipelineBarrier(
                cmd,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                    VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                (needInlineFb ? (VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                                 VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR)
                              : 0u) |
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                    ((doVisCopy && needInlineFb)
                         ? VK_PIPELINE_STAGE_TRANSFER_BIT
                         : 0u),
                0u, 1u, &superWaveAtoB, 0u, nullptr, 0u, nullptr);

            if (doVisCopy && needInlineFb) {
              if (sunBInlineComputeActive) {
                VkBufferCopy fbCopy{};
                fbCopy.srcOffset = sizeof(CompactSlotHeaderHost);
                fbCopy.dstOffset = static_cast<VkDeviceSize>(rbSlot) *
                                       VIS_READBACK_SLOT_BYTES +
                                   VIS_READBACK_HDR_BYTES + 32ull;
                fbCopy.size = sizeof(CompactSlotHeaderHost);
                vkCmdCopyBuffer(cmd, g_k2iCompactBuffer, s_visReadbackBuffer,
                                1u, &fbCopy);
              }
              if (!zeroSceneLights && neeInlineComputeActive) {
                VkBufferCopy neeFbCopy{};
                neeFbCopy.srcOffset = 2ull * sizeof(CompactSlotHeaderHost);
                neeFbCopy.dstOffset = static_cast<VkDeviceSize>(rbSlot) *
                                          VIS_READBACK_SLOT_BYTES +
                                      VIS_READBACK_HDR_BYTES + 80ull;
                neeFbCopy.size = sizeof(CompactSlotHeaderHost);
                vkCmdCopyBuffer(cmd, g_k2iCompactBuffer, s_visReadbackBuffer,
                                1u, &neeFbCopy);
              }
            }

            rtCheckpoint(cmd, "k1k2:trace-k2loc");
            if (cloudFogWaveActive && !kCLOUD_FOG_SHIFT_WAVE2_TO_WAVE3_OPT) {
              recordCloudFogWave2(cmd, g_cloudFogWaveCtx);
            }
            if (tcWave.active) {
              recordTcHardcoreMode2(cmd, tcWave);
            }
            if (sharcWave2Resolve) {
              recordSharcResolveImpl(cmd, /*skipLeadingBarrier=*/true,
                                     /*skipTrailingBarrier=*/true);
            }
            if (sunBInlineComputeActive) {
              ScopedVkDebugLabel sunBFbLabel(cmd, "K2-SunB-RT-Fallback");
              vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                g_k2sunBPipeline);
              vkCmdBindDescriptorSets(cmd,
                                      VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                      g_rayTracingPipelineLayout, 0u, 1u,
                                      &g_rayTracingDescriptorSet, 0u, nullptr);
              traceIndirect(cmd, &g_k2sunBRaygenRegion, &g_k2sunBMissRegion,
                            &g_k2sunBHitRegion, &g_k2sunBCallableRegion,
                            g_k2iCompactBufferAddress +
                                1ull * sizeof(CompactSlotHeaderHost));
            }
            if (!zeroSceneLights && neeInlineComputeActive) {
              ScopedVkDebugLabel neeFbLabel(cmd, "K2-Loc-NEE-RT-Fallback");
              vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                g_k2locNeePipeline);
              vkCmdBindDescriptorSets(cmd,
                                      VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                      g_rayTracingPipelineLayout, 0u, 1u,
                                      &g_rayTracingDescriptorSet, 0u, nullptr);
              traceIndirect(cmd, &g_k2locNeeRaygenRegion, &g_k2locNeeMissRegion,
                            &g_k2locNeeHitRegion, &g_k2locNeeCallableRegion,
                            g_k2iCompactBufferAddress +
                                2ull * sizeof(CompactSlotHeaderHost));
            }
          }
          if (!kK2_GLOSSY_SUNB_OVERLAP) {
            recordK2LocGlossy();
          }
          writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2LOC);
          rtCheckpoint(cmd, "k1k2:post-k2loc");
          if (logTrace)
            RTLog("[K1/K2] post superwave12-phaseB");
        } else {
          // Wave 1: SHaRC-Update || K2-SunB || K2-Loc-Glossy || Caustic-Mode5
          // || Clouds-March || Fog-Density || VolReSTIR-Spatial
          const bool volRestirStage2Ran = recordVolumeRestirWaveStage(cmd, 2u);
          if (cloudFogWaveActive) {
            recordCloudFogWave1(cmd, g_cloudFogWaveCtx);
          }
          if (tcWave.active) {
            recordTcHardcoreMode5(cmd, tcWave);
          }
          if (sharcActive) {
            ScopedVkDebugLabel sharcUpLabel(cmd, "SHaRC-Update");
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                              g_sharcUpdatePipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                    g_rayTracingPipelineLayout, 0u, 1u,
                                    &g_rayTracingDescriptorSet, 0u, nullptr);
            traceIndirect(cmd, &g_sharcUpdateRaygenRegion,
                          &g_sharcUpdateMissRegion, &g_sharcUpdateHitRegion,
                          &g_sharcUpdateCallableRegion,
                          g_k2iCompactBufferAddress +
                              5ull * sizeof(CompactSlotHeaderHost));
          }

          if (sunBInlineComputeActive) {
            // Launch K2-Loc-Glossy BEFORE the compute->RT fallback barrier so
            // it overlaps both K2-SunB-Inline (Compute) and the tiny
            // stained-glass/cutout RT fallback.
            if (kK2_GLOSSY_SUNB_OVERLAP) {
              recordK2LocGlossy();
            }
            {
              ScopedVkDebugLabel sunBCompLabel(cmd, "K2-SunB-Inline-Comp");
              vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                s_k2sunBInlinePipeline);
              vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                      s_k2iCompactPipelineLayout, 0u, 1u,
                                      &g_rayTracingDescriptorSet, 0u, nullptr);
              const uint32_t sunBPush[8] = {
                  static_cast<uint32_t>(s_sunBInputAddress & 0xFFFFFFFFull),
                  static_cast<uint32_t>(s_sunBInputAddress >> 32u),
                  0u,
                  0u,
                  static_cast<uint32_t>(g_vliSolidBitmaskAddress & 0xFFFFFFFFull),
                  static_cast<uint32_t>(g_vliSolidBitmaskAddress >> 32u),
                  (g_vliSolidBitmaskAddress != 0ull) ? g_vliPageCapacity : 0u,
                  0u};
              vkCmdPushConstants(cmd, s_k2iCompactPipelineLayout,
                                 VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                                 sizeof(sunBPush), sunBPush);
              rtCheckpoint(cmd, "k1k2:trace-k2sunb");
              vkCmdDispatchIndirect(cmd, s_sunBInputBuffer, 0ull);
            }
            VkMemoryBarrier sunBCompToFb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            sunBCompToFb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            sunBCompToFb.dstAccessMask =
                VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                (doVisCopy ? VK_ACCESS_TRANSFER_READ_BIT : 0u);
            vkCmdPipelineBarrier(
                cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                    VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                    (doVisCopy ? VK_PIPELINE_STAGE_TRANSFER_BIT : 0u),
                0u, 1u, &sunBCompToFb, 0u, nullptr, 0u, nullptr);
            if (doVisCopy) {
              VkBufferCopy fbCopy{};
              fbCopy.srcOffset = sizeof(CompactSlotHeaderHost);
              fbCopy.dstOffset =
                  static_cast<VkDeviceSize>(rbSlot) * VIS_READBACK_SLOT_BYTES +
                  VIS_READBACK_HDR_BYTES + 32ull;
              fbCopy.size = sizeof(CompactSlotHeaderHost);
              vkCmdCopyBuffer(cmd, g_k2iCompactBuffer, s_visReadbackBuffer, 1u,
                              &fbCopy);
            }
            {
              ScopedVkDebugLabel sunBFbLabel(cmd, "K2-SunB-RT-Fallback");
              vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                g_k2sunBPipeline);
              vkCmdBindDescriptorSets(cmd,
                                      VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                      g_rayTracingPipelineLayout, 0u, 1u,
                                      &g_rayTracingDescriptorSet, 0u, nullptr);
              traceIndirect(cmd, &g_k2sunBRaygenRegion, &g_k2sunBMissRegion,
                            &g_k2sunBHitRegion, &g_k2sunBCallableRegion,
                            g_k2iCompactBufferAddress +
                                1ull * sizeof(CompactSlotHeaderHost));
            }
          } else {
            {
              ScopedVkDebugLabel sunBLabel(cmd, "K2-SunB");
              vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                g_k2sunBPipeline);
              vkCmdBindDescriptorSets(cmd,
                                      VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                      g_rayTracingPipelineLayout, 0u, 1u,
                                      &g_rayTracingDescriptorSet, 0u, nullptr);
              rtCheckpoint(cmd, "k1k2:trace-k2sunb");
              traceIndirect(cmd, &g_k2sunBRaygenRegion, &g_k2sunBMissRegion,
                            &g_k2sunBHitRegion, &g_k2sunBCallableRegion,
                            g_k2iCompactBufferAddress +
                                1ull * sizeof(CompactSlotHeaderHost));
            }
            if (kK2_GLOSSY_SUNB_OVERLAP) {
              recordK2LocGlossy();
            }
          }
          writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2SUNB);
          rtCheckpoint(cmd, "k1k2:post-k2sunb");
          if (logTrace)
            RTLog("[K1/K2] post trace-k2sunb");

          if (cloudFogWaveActive && !kCLOUD_FOG_SHIFT_WAVE2_TO_WAVE3_OPT) {
            recordCloudFogWave1To2Barrier(cmd, g_cloudFogWaveCtx);
          }
          if (!kK2_GLOSSY_SUNB_OVERLAP || !zeroSceneLights || tcWave.active ||
              sharcWave2Resolve || sunBInlineComputeActive ||
              volRestirStage2Ran) {
            vkCmdPipelineBarrier(
                cmd,
                VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                    ((tcWave.active || sunBInlineComputeActive ||
                      volRestirStage2Ran)
                         ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                         : 0u),
                VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                0u, 1u, &k1k2Barrier, 0u, nullptr, 0u, nullptr);
          }

          // Wave 2: K2-Loc-NEE (30% active) || ReSTIR-InactiveCarry ||
          // SHaRC-Resolve || Caustic-Mode2 || VolReSTIR-Vis
          rtCheckpoint(cmd, "k1k2:trace-k2loc");
          volRestirStage3Ran = recordVolumeRestirWaveStage(cmd, 3u);
          if (cloudFogWaveActive && !kCLOUD_FOG_SHIFT_WAVE2_TO_WAVE3_OPT) {
            recordCloudFogWave2(cmd, g_cloudFogWaveCtx);
          }
          if (tcWave.active) {
            recordTcHardcoreMode2(cmd, tcWave);
          }
          if (sharcWave2Resolve) {
            recordSharcResolveImpl(cmd, /*skipLeadingBarrier=*/true,
                                   /*skipTrailingBarrier=*/true);
          }
          if (restirInactiveCarryCompute) {
            recordVPTRestirInactiveCarryPass(cmd, width, height);
          }
          if (!zeroSceneLights) {
            if (neeInlineComputeActive) {
              {
                ScopedVkDebugLabel neeCompLabel(cmd, "K2-Loc-NEE-Inline-Comp");
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                  s_k2locNeeInlinePipeline);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                        s_k2iCompactPipelineLayout, 0u, 1u,
                                        &g_rayTracingDescriptorSet, 0u,
                                        nullptr);
                const uint32_t neePush[8] = {
                    static_cast<uint32_t>(s_neeInputAddress & 0xFFFFFFFFull),
                    static_cast<uint32_t>(s_neeInputAddress >> 32u),
                    0u,
                    0u,
                    static_cast<uint32_t>(g_vliSolidBitmaskAddress &
                                          0xFFFFFFFFull),
                    static_cast<uint32_t>(g_vliSolidBitmaskAddress >> 32u),
                    (g_vliSolidBitmaskAddress != 0ull) ? g_vliPageCapacity : 0u,
                    0u};
                vkCmdPushConstants(cmd, s_k2iCompactPipelineLayout,
                                   VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                                   sizeof(neePush), neePush);
                vkCmdDispatchIndirect(cmd, s_neeInputBuffer, 0ull);
              }
              VkMemoryBarrier neeCompToFb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
              neeCompToFb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
              neeCompToFb.dstAccessMask =
                  VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                  (doVisCopy ? VK_ACCESS_TRANSFER_READ_BIT : 0u);
              vkCmdPipelineBarrier(
                  cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                      VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                      (doVisCopy ? VK_PIPELINE_STAGE_TRANSFER_BIT : 0u),
                  0u, 1u, &neeCompToFb, 0u, nullptr, 0u, nullptr);
              if (doVisCopy) {
                VkBufferCopy neeFbCopy{};
                neeFbCopy.srcOffset = 2ull * sizeof(CompactSlotHeaderHost);
                neeFbCopy.dstOffset = static_cast<VkDeviceSize>(rbSlot) *
                                          VIS_READBACK_SLOT_BYTES +
                                      VIS_READBACK_HDR_BYTES + 80ull;
                neeFbCopy.size = sizeof(CompactSlotHeaderHost);
                vkCmdCopyBuffer(cmd, g_k2iCompactBuffer, s_visReadbackBuffer,
                                1u, &neeFbCopy);
              }
              {
                ScopedVkDebugLabel neeFbLabel(cmd, "K2-Loc-NEE-RT-Fallback");
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                  g_k2locNeePipeline);
                vkCmdBindDescriptorSets(
                    cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                    g_rayTracingPipelineLayout, 0u, 1u,
                    &g_rayTracingDescriptorSet, 0u, nullptr);
                traceIndirect(cmd, &g_k2locNeeRaygenRegion,
                              &g_k2locNeeMissRegion, &g_k2locNeeHitRegion,
                              &g_k2locNeeCallableRegion,
                              g_k2iCompactBufferAddress +
                                  2ull * sizeof(CompactSlotHeaderHost));
              }
            } else {
              ScopedVkDebugLabel neeLabel(cmd, "K2-Loc-NEE");
              vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                g_k2locNeePipeline);
              vkCmdBindDescriptorSets(cmd,
                                      VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                      g_rayTracingPipelineLayout, 0u, 1u,
                                      &g_rayTracingDescriptorSet, 0u, nullptr);
              traceIndirect(cmd, &g_k2locNeeRaygenRegion, &g_k2locNeeMissRegion,
                            &g_k2locNeeHitRegion, &g_k2locNeeCallableRegion,
                            g_k2iCompactBufferAddress +
                                2ull * sizeof(CompactSlotHeaderHost));
            }
          }

          if (!kK2_GLOSSY_SUNB_OVERLAP) {
            recordK2LocGlossy();
          }
          writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2LOC);
          rtCheckpoint(cmd, "k1k2:post-k2loc");
          if (logTrace)
            RTLog("[K1/K2] post trace-k2loc");
        }

        bool k1k2BarrierDone = false;
        if (g_vptRestirSpatialActiveFrame &&
            g_vptRestirSpatialPipeline != VK_NULL_HANDLE &&
            !restirWave3Overlap) {
          if (restirInactiveCarryCompute || neeInlineComputeActive ||
              volRestirStage3Ran) {
            VkMemoryBarrier carryToSpatial{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            carryToSpatial.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            carryToSpatial.dstAccessMask =
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                                 &carryToSpatial, 0u, nullptr, 0u, nullptr);
          }
          recordVPTRestirSpatialPass(cmd, width, height);
        } else {
          VkMemoryBarrier wave2To3{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
          wave2To3.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
          wave2To3.dstAccessMask =
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
              (tcWave.active ? VK_ACCESS_INDIRECT_COMMAND_READ_BIT : 0u);
          vkCmdPipelineBarrier(
              cmd,
              VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                  ((tcWave.active || sharcWave2Resolve ||
                    restirInactiveCarryCompute || neeInlineComputeActive ||
                    volRestirStage3Ran)
                       ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                       : 0u),
              VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                  (tcWave.active ? VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT : 0u),
              0u, 1u, &wave2To3, 0u, nullptr, 0u, nullptr);
          k1k2BarrierDone = true;
        }

        if (cloudFogWaveActive) {
          if (kCLOUD_FOG_SHIFT_WAVE2_TO_WAVE3_OPT) {
            recordCloudFogWave1To2Barrier(cmd, g_cloudFogWaveCtx);
          } else {
            recordCloudFogWave2To3Barrier(cmd, g_cloudFogWaveCtx);
          }
        }
        // Wave 3:
        //   RT track:      K2-I-Trace (writes k2GiTraceImage ONLY)
        //   Compute track: [ReSTIR Spatial -> Comp->Comp ->] Caustic-Mode0 ||
        //   (Clouds-Resolve + Fog-Light) || VolReSTIR-Integrate
        const bool volRestirStage4Ran = recordVolumeRestirWaveStage(cmd, 4u);
        if (cloudFogWaveActive) {
          if (kCLOUD_FOG_SHIFT_WAVE2_TO_WAVE3_OPT) {
            recordCloudFogWave2(cmd, g_cloudFogWaveCtx);
          } else {
            recordCloudFogWave3(cmd, g_cloudFogWaveCtx);
          }
        }
        auto recordVoxelSharcGi = [&]() {
          if (!voxelSharcGiActive) {
            return;
          }
          ScopedVkDebugLabel vsLabel(cmd, "K2I-Voxel-SHaRC");
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            s_k2iVoxelSharcPipeline);
          vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                  s_k2iCompactPipelineLayout, 0u, 1u,
                                  &g_rayTracingDescriptorSet, 0u, nullptr);
          vkCmdPushConstants(cmd, s_k2iCompactPipelineLayout,
                             VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(megaPush),
                             megaPush);
          vkCmdDispatchIndirect(cmd, s_voxelSharcCompactBuffer, 0ull);
        };

        if (restirWave3Overlap) {
          rtCheckpoint(cmd, "k1k2:trace-k2i");
          if (giBounces > 0u) {
            ScopedVkDebugLabel k2iTraceLabel(cmd, "K2-I-Trace");
            preparePathGuide(cmd);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                              g_k2iPipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                    g_rayTracingPipelineLayout, 0u, 1u,
                                    &g_rayTracingDescriptorSet, 0u, nullptr);
            traceIndirect(cmd, &g_k2iRaygenRegion, &g_k2iMissRegion,
                          &g_k2iHitRegion, &g_k2iCallableRegion,
                          g_k2iCompactBufferAddress +
                              4ull * sizeof(CompactSlotHeaderHost));
          }
          recordVoxelSharcGi();
          recordVPTRestirSpatialPass(
              cmd, width, height,
              /*skipLeadingBarrier=*/true,
              /*skipTrailingBarrier=*/true,
              (neeInlineComputeActive && !zeroSceneLights) ? s_neeInputBuffer
                                                           : VK_NULL_HANDLE,
              (neeInlineComputeActive && !zeroSceneLights) ? s_neeInputAddress
                                                           : 0ull,
              g_vliSolidBitmaskAddress, g_vliPageCapacity,
              restirActiveSnapNoCarry);
          if (tcWave.active) {
            VkMemoryBarrier spatialToCaustic{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            spatialToCaustic.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            spatialToCaustic.dstAccessMask =
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                                 &spatialToCaustic, 0u, nullptr, 0u, nullptr);
            recordTcHardcoreMode0(cmd, tcWave);
          } else {
            VkMemoryBarrier spatialToCaustic{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            spatialToCaustic.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            spatialToCaustic.dstAccessMask =
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                                 &spatialToCaustic, 0u, nullptr, 0u, nullptr);
            recordTranslucentCausticPass(cmd, width, height, false);
          }
        } else {
          if (tcWave.active) {
            recordTcHardcoreMode0(cmd, tcWave);
          } else {
            const bool sharcResolvedInCaustic = recordTranslucentCausticPass(
                cmd, width, height,
                kSHARC_RESOLVE_CAUSTIC_OVERLAP && sharcActive &&
                    !sharcWave2Resolve);
            if (sharcActive && !sharcWave2Resolve && !sharcResolvedInCaustic) {
              recordSharcResolveImpl(cmd, k1k2BarrierDone, false);
            }
          }
          rtCheckpoint(cmd, "k1k2:trace-k2i");
          if (giBounces > 0u) {
            ScopedVkDebugLabel k2iTraceLabel(cmd, "K2-I-Trace");
            preparePathGuide(cmd);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                              g_k2iPipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                    g_rayTracingPipelineLayout, 0u, 1u,
                                    &g_rayTracingDescriptorSet, 0u, nullptr);
            traceIndirect(cmd, &g_k2iRaygenRegion, &g_k2iMissRegion,
                          &g_k2iHitRegion, &g_k2iCallableRegion,
                          g_k2iCompactBufferAddress +
                              4ull * sizeof(CompactSlotHeaderHost));
          }
          recordVoxelSharcGi();
        }
        if (tcWave.active || restirWave3Overlap || giBounces > 0u ||
            voxelSharcGiActive || volRestirStage4Ran) {
          VkMemoryBarrier wave3ToCompose{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
          wave3ToCompose.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
          wave3ToCompose.dstAccessMask =
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
          vkCmdPipelineBarrier(
              cmd,
              (giBounces > 0u ? VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR
                              : 0u) |
                  ((tcWave.active || restirWave3Overlap || voxelSharcGiActive ||
                    volRestirStage4Ran)
                       ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                       : 0u),
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u, &wave3ToCompose, 0u,
              nullptr, 0u, nullptr);
        }
        if (stgiResampleActive) {
          ScopedVkDebugLabel stgiLabel(cmd, "K2I-STGI-Resolve");
          const uint32_t prevSlot = g_cameraUboHost.historyReadIndex & 1u;
          const uint32_t currSlot = 1u - prevSlot;
          const uint32_t stgiPush[8] = {
              static_cast<uint32_t>(s_stgiMetaAddresses[prevSlot] &
                                    0xFFFFFFFFull),
              static_cast<uint32_t>(s_stgiMetaAddresses[prevSlot] >> 32u),
              width,
              height,
              static_cast<uint32_t>(s_stgiMetaAddresses[currSlot] &
                                    0xFFFFFFFFull),
              static_cast<uint32_t>(s_stgiMetaAddresses[currSlot] >> 32u),
              0u,
              0u};
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            s_k2iStgiResolvePipeline);
          vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                  s_k2iCompactPipelineLayout, 0u, 1u,
                                  &g_rayTracingDescriptorSet, 0u, nullptr);
          vkCmdPushConstants(cmd, s_k2iCompactPipelineLayout,
                             VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(stgiPush),
                             stgiPush);
          vkCmdDispatch(cmd, (width + 7u) / 8u, (height + 7u) / 8u, 1u);

          VkMemoryBarrier stgiToCompose{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
          stgiToCompose.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
          stgiToCompose.dstAccessMask =
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
          vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                               &stgiToCompose, 0u, nullptr, 0u, nullptr);
        } else if (restirPtActive) {
          ScopedVkDebugLabel rptLabel(cmd, "K2I-ReSTIR-PT-Enhanced");
          const uint64_t prevBda = s_restirPtResAddresses[restirPrevSlot];
          const uint64_t currBda = s_restirPtResAddresses[restirCurrSlot];
          const uint64_t dupBda = s_restirPtDupAddress;
          const bool hasPrev = (s_restirPtConsecutiveFrames > 0u) &&
                               (g_cameraUboHost.historyValid != 0u);
          const float fovFactor =
              2.0f * std::fabs(g_cameraUboHost.projInverse[5]) /
              std::max(1.0f, static_cast<float>(height));
          const uint32_t fc = g_cameraUboHost.frameCount;

          RestirPtPushHost rptPush{};
          rptPush.resPrevBda[0] = static_cast<uint32_t>(prevBda & 0xFFFFFFFFull);
          rptPush.resPrevBda[1] = static_cast<uint32_t>(prevBda >> 32u);
          rptPush.resCurrBda[0] = static_cast<uint32_t>(currBda & 0xFFFFFFFFull);
          rptPush.resCurrBda[1] = static_cast<uint32_t>(currBda >> 32u);
          rptPush.dupBufBda[0] = static_cast<uint32_t>(dupBda & 0xFFFFFFFFull);
          rptPush.dupBufBda[1] = static_cast<uint32_t>(dupBda >> 32u);
          rptPush.dimsAndFlags[0] = width;
          rptPush.dimsAndFlags[1] = height;
          rptPush.dimsAndFlags[2] = hasPrev ? 1u : 0u;
          rptPush.dimsAndFlags[3] = fc;
          rptPush.deltaCamAndFov[0] = g_restirPtDeltaCamPos[0];
          rptPush.deltaCamAndFov[1] = g_restirPtDeltaCamPos[1];
          rptPush.deltaCamAndFov[2] = g_restirPtDeltaCamPos[2];
          rptPush.deltaCamAndFov[3] = fovFactor;
          rptPush.extraParams[0] = 0.0f;
          rptPush.extraParams[1] = 24.0f;
          rptPush.extraParams[2] = 256.0f;
          rptPush.extraParams[3] = 0.0f;

          VkMemoryBarrier c2c{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
          c2c.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
          c2c.dstAccessMask =
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

          // Pass 2a: Shared-memory 5x5 Duplication Map on ResPrev
          if (hasPrev) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                              s_restirPtDupMapPipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                    s_restirPtPipelineLayout, 0u, 1u,
                                    &g_rayTracingDescriptorSet, 0u, nullptr);
            vkCmdPushConstants(cmd, s_restirPtPipelineLayout,
                               VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(rptPush),
                               &rptPush);
            vkCmdDispatch(cmd, (width + 7u) / 8u, (height + 7u) / 8u, 1u);
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                                 &c2c, 0u, nullptr, 0u, nullptr);
          }

          // Pass 2b: Temporal Reconnection + DupMap M_cap throttling
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            s_restirPtTemporalPipeline);
          vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                  s_restirPtPipelineLayout, 0u, 1u,
                                  &g_rayTracingDescriptorSet, 0u, nullptr);
          vkCmdPushConstants(cmd, s_restirPtPipelineLayout,
                             VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(rptPush),
                             &rptPush);
          vkCmdDispatch(cmd, (width + 7u) / 8u, (height + 7u) / 8u, 1u);
          vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                               &c2c, 0u, nullptr, 0u, nullptr);

          // Helper for 1-Thread-Per-Pair bijective involution spatial pass
          auto dispatchReciprocalSpatial = [&](float angleRad, float radiusPx,
                                               bool forceOddParity,
                                               uint32_t phaseSalt,
                                               bool isFinalShade) {
            int32_t dx = static_cast<int32_t>(
                std::lround(std::cos(angleRad) * radiusPx));
            int32_t dy = static_cast<int32_t>(
                std::lround(std::sin(angleRad) * radiusPx));
            if (dx == 0 && dy == 0) {
              dx = 1;
            }
            if (forceOddParity && (((std::abs(dx) + std::abs(dy)) & 1) == 0)) {
              if (std::abs(dx) >= std::abs(dy)) {
                dy += (dy >= 0) ? 1 : -1;
              } else {
                dx += (dx >= 0) ? 1 : -1;
              }
            }
            bool swapXY = (std::abs(dy) > std::abs(dx));
            int32_t sx = swapXY ? dy : dx;
            int32_t sy = swapXY ? dx : dy;
            if (sx < 0) {
              sx = -sx;
              sy = -sy;
            }
            if (sx <= 0) {
              sx = 1;
            }
            uint32_t h = (fc * 747796405u + phaseSalt) ^ 0x9E3779B9u;
            h = ((h >> ((h >> 28u) + 4u)) ^ h) * 277803737u;
            h = (h >> 22u) ^ h;
            const int32_t ox = static_cast<int32_t>(h % static_cast<uint32_t>(2 * sx));
            const int32_t yStart = (sy > 0) ? -sy : 0;
            const int32_t wEff =
                static_cast<int32_t>(swapXY ? height : width);
            const int32_t hEff =
                static_cast<int32_t>(swapXY ? width : height);
            const int32_t numBlocks =
                (wEff + ox + 2 * sx - 1) / (2 * sx);
            const uint32_t totalTx =
                static_cast<uint32_t>(std::max(1, numBlocks * sx));
            const uint32_t totalTy =
                static_cast<uint32_t>(std::max(1, hEff + std::abs(sy)));

            rptPush.pairParams[0] = sx;
            rptPush.pairParams[1] = sy;
            rptPush.pairParams[2] = ox;
            rptPush.pairParams[3] = yStart;
            rptPush.extraParams[0] = swapXY ? 1.0f : 0.0f;
            rptPush.extraParams[1] = 10.0f;
            rptPush.extraParams[2] = 256.0f;
            rptPush.extraParams[3] = isFinalShade ? 1.0f : 0.0f;

            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                              s_restirPtSpatialPipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                    s_restirPtPipelineLayout, 0u, 1u,
                                    &g_rayTracingDescriptorSet, 0u, nullptr);
            vkCmdPushConstants(cmd, s_restirPtPipelineLayout,
                               VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(rptPush),
                               &rptPush);
            vkCmdDispatch(cmd, (totalTx + 7u) / 8u, (totalTy + 7u) / 8u, 1u);
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                                 &c2c, 0u, nullptr, 0u, nullptr);
          };

          const float fPhase = static_cast<float>(fc & 1023u);
          const float fracA = std::fmod(fPhase * 0.61803398875f, 1.0f);
          const float fracR1 = std::fmod(fPhase * 0.75487766625f, 1.0f);
          const float theta1 = fracA * 6.2831853f;
          const float r1 = 4.0f + 7.5f * fracR1; // [4.0, 11.5] px

          // 2026-12-29 Perf & Anti-Ghosting Opt:
          // Balanced uses 1-pass odd-parity reciprocal spatial (1.0 ray/px total,
          // -66% rays vs 3.0 rays/px, ~+0.6ms at 1231x696, eliminates 2-hop smear).
          // Ultra uses 2 orthogonal reciprocal passes for maximum dark-room reach.
          if (restirPtModeReq == RESTIR_PT_GI_BALANCED) {
            dispatchReciprocalSpatial(theta1, r1, true, 0x13579BDFu, true);
          } else {
            const float fracR2 = std::fmod(fPhase * 0.56984029099f, 1.0f);
            const float theta2 = theta1 + 1.5707963f;
            const float r2 = 9.0f + 7.0f * fracR2;
            dispatchReciprocalSpatial(theta1, r1, true, 0x13579BDFu, false);
            dispatchReciprocalSpatial(theta2, r2, false, 0x2468ACE1u, true);
          }

          ++s_restirPtConsecutiveFrames;
        }
        writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2IT);
        if (cloudFogWaveActive && kCLOUD_FOG_SHIFT_WAVE2_TO_WAVE3_OPT) {
          recordCloudFogWave2To3Barrier(cmd, g_cloudFogWaveCtx);
          recordCloudFogWave3(cmd, g_cloudFogWaveCtx);
        }
        recordK2iComposePass(cmd, width, height);
        (void)recordVolumeRestirWaveStage(cmd, 5u);
        writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2I);
        rtCheckpoint(cmd, "k1k2:post-k2i");
        if (logTrace)
          RTLog("[K1/K2] post trace-k2i");
      } else {
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, 0u,
                             1u, &k1k2Barrier, 0u, nullptr, 0u, nullptr);

        recordCompactBufferDisabledFallback(cmd, height, 1u);
        {
          ScopedVkDebugLabel sunBLabel(cmd, "K2-SunB");
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                            g_k2sunBPipeline);
          vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                  g_rayTracingPipelineLayout, 0u, 1u,
                                  &g_rayTracingDescriptorSet, 0u, nullptr);
          rtCheckpoint(cmd, "k1k2:trace-k2sunb");
          trace(cmd, &g_k2sunBRaygenRegion, &g_k2sunBMissRegion,
                &g_k2sunBHitRegion, &g_k2sunBCallableRegion, width, height, 1u);
        }
        writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2SUNB);
        rtCheckpoint(cmd, "k1k2:post-k2sunb");
        if (logTrace)
          RTLog("[K1/K2] post trace-k2sunb");

        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0u, 1u, &k1k2Barrier, 0u, nullptr, 0u, nullptr);

        rtCheckpoint(cmd, "k1k2:trace-k2loc");
        recordK2locSplitDispatch(cmd, width, height, slots, trace);
        writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2LOC);
        rtCheckpoint(cmd, "k1k2:post-k2loc");
        if (logTrace)
          RTLog("[K1/K2] post trace-k2loc");

        if (g_vptRestirSpatialActiveFrame) {
          recordVPTRestirSpatialPass(cmd, width, height);
        } else {
          vkCmdPipelineBarrier(cmd,
                               VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                               VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0u, 1u, &k1k2Barrier, 0u, nullptr, 0u, nullptr);
        }

        recordTranslucentCausticPass(cmd, width, height);
        rtCheckpoint(cmd, "k1k2:trace-k2i");
        if (giBounces > 0u) {
          if (g_sharcZeroed && g_sharcBuffersReady) {
            const bool skipBarrier = sharcResolveDueThisFrame() &&
                                     g_sharcResolvePipeline != VK_NULL_HANDLE;
            recordSharcUpdateImpl(cmd, width, height, skipBarrier);
            recordSharcResolve(cmd);
          }
        }
        recordK2iDispatch(cmd, width, height, slots, trace, giBounces == 0u);
        writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2IT);
        writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2I);
        rtCheckpoint(cmd, "k1k2:post-k2i");
        if (logTrace)
          RTLog("[K1/K2] post trace-k2i");
      }

      // (Removed redundant g_rayTracingPipeline bind after traceK1K2.)
      return true;
    }

    if (k2ThreeSplitEnabled()) {
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, 0u, 1u,
                           &k1k2Barrier, 0u, nullptr, 0u, nullptr);

      if (g_k2sunPipeline == VK_NULL_HANDLE ||
          g_k2locPipeline == VK_NULL_HANDLE ||
          g_k2iPipeline == VK_NULL_HANDLE) {
        return false;
      }
      createK2DirectImage(width, height);

      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                        g_k2sunPipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                              g_rayTracingPipelineLayout, 0u, 1u,
                              &g_rayTracingDescriptorSet, 0u, nullptr);
      rtCheckpoint(cmd, "k1k2:trace-k2sun");
      trace(cmd, &g_k2sunRaygenRegion, &g_k2sunMissRegion, &g_k2sunHitRegion,
            &g_k2sunCallableRegion, width, height, 1u);
      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2SUN);
      rtCheckpoint(cmd, "k1k2:post-k2sun");
      if (logTrace)
        RTLog("[K1/K2] post trace-k2sun");

      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, 0u, 1u,
                           &k1k2Barrier, 0u, nullptr, 0u, nullptr);

      rtCheckpoint(cmd, "k1k2:trace-k2loc");
      recordK2locDispatch(cmd, width, height, slots, trace);
      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2LOC);
      rtCheckpoint(cmd, "k1k2:post-k2loc");
      if (logTrace)
        RTLog("[K1/K2] post trace-k2loc");

      if (g_vptRestirSpatialActiveFrame) {
        recordVPTRestirSpatialPass(cmd, width, height);
      } else {
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, 0u,
                             1u, &k1k2Barrier, 0u, nullptr, 0u, nullptr);
      }

      // 2026-11-18：GI 跳数为 0 时这条间接腿**整条跳过**。
      // 三腿模式里 K2-I 只负责间接（SUN 写直射、LOC 追加局部光），bounces=0
      // 时它写的是恒零增量；而 createK2DirectImage 每帧新建，SUN 已经写过
      // 全屏直射 ⇒ 不跑等价。用户把"GI 跳数"拉到 0 时，这里本来白付
      // 1.8~2.2 ms（实测占全帧 26%）。
      rtCheckpoint(cmd, "k1k2:trace-k2i");
      const uint32_t giBounces3 =
          g_perfGiBounces.load(std::memory_order_relaxed);
      if (giBounces3 > 0u) {
        if (g_sharcZeroed && g_sharcBuffersReady) {
          const bool skipBarrier = sharcResolveDueThisFrame() &&
                                   g_sharcResolvePipeline != VK_NULL_HANDLE;
          recordSharcUpdateImpl(cmd, width, height, skipBarrier);
          recordSharcResolve(cmd);
        }
      }
      recordK2iDispatch(cmd, width, height, slots, trace, giBounces3 == 0u);
      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2IT);
      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_K2I);
      rtCheckpoint(cmd, "k1k2:post-k2i");
      if (logTrace)
        RTLog("[K1/K2] post trace-k2i");

      if (g_rayTracingPipeline != VK_NULL_HANDLE) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                          g_rayTracingPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                g_rayTracingPipelineLayout, 0u, 1u,
                                &g_rayTracingDescriptorSet, 0u, nullptr);
      }
      return true;
    }

    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, 0u, 1u,
                         &k1k2Barrier, 0u, nullptr, 0u, nullptr);

    if (g_k2dPipeline == VK_NULL_HANDLE || g_k2iPipeline == VK_NULL_HANDLE) {
      return false;
    }
    createK2DirectImage(width, height);

    if (logTrace)
      RTLog("[K1/K2] pre bind-k2d");
    rtCheckpoint(cmd, "k1k2:trace-k2d");
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                      g_k2dPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                            g_rayTracingPipelineLayout, 0u, 1u,
                            &g_rayTracingDescriptorSet, 0u, nullptr);
    trace(cmd, &g_k2dRaygenRegion, &g_k2dMissRegion, &g_k2dHitRegion,
          &g_k2dCallableRegion, width, height, 1u);
    rtCheckpoint(cmd, "k1k2:post-k2d");
    if (logTrace)
      RTLog("[K1/K2] post trace-k2d");

    if (g_vptRestirSpatialActiveFrame) {
      recordVPTRestirSpatialPass(cmd, width, height);
    } else {
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, 0u, 1u,
                           &k1k2Barrier, 0u, nullptr, 0u, nullptr);
    }

    if (logTrace)
      RTLog("[K1/K2] pre bind-k2i");
    if (g_perfGiBounces.load(std::memory_order_relaxed) > 0u && g_sharcZeroed &&
        g_sharcBuffersReady) {
      const bool skipBarrier = sharcResolveDueThisFrame() &&
                               g_sharcResolvePipeline != VK_NULL_HANDLE;
      recordSharcUpdateImpl(cmd, width, height, skipBarrier);
      recordSharcResolve(cmd);
    }
    rtCheckpoint(cmd, "k1k2:trace-k2i-2leg");
    recordK2iDispatch(cmd, width, height, slots, trace);
    rtCheckpoint(cmd, "k1k2:post-k2i-2leg");
    if (logTrace)
      RTLog("[K1/K2] post trace-k2i");

    // 后续 Frame 代码假设主管线在绑；懒编局 main 不存在，跳过绑回
    if (g_rayTracingPipeline != VK_NULL_HANDLE) {
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                        g_rayTracingPipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                              g_rayTracingPipelineLayout, 0u, 1u,
                              &g_rayTracingDescriptorSet, 0u, nullptr);
    }
    return true;
  }

  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, 0u, 1u,
                       &k1k2Barrier, 0u, nullptr, 0u, nullptr);

  if (logTrace)
    RTLog("[K1/K2] pre bind-k2");

  rtCheckpoint(cmd, "k1k2:trace-k2");

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, g_k2Pipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                          g_rayTracingPipelineLayout, 0u, 1u,
                          &g_rayTracingDescriptorSet, 0u, nullptr);
  if (logTrace)
    RTLog("[K1/K2] pre trace-k2");
  trace(cmd, &g_k2RaygenRegion, &g_k2MissRegion, &g_k2HitRegion,
        &g_k2CallableRegion, width, height, 1u);
  rtCheckpoint(cmd, "k1k2:post-k2");
  if (logTrace)
    RTLog("[K1/K2] post trace-k2");

  // K1/K2 两发录完，把主管线绑回去——后续 Frame 代码假设主管线在绑
  if (g_rayTracingPipeline != VK_NULL_HANDLE) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                      g_rayTracingPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                            g_rayTracingPipelineLayout, 0u, 1u,
                            &g_rayTracingDescriptorSet, 0u, nullptr);
  }
  return true;
}
void sharcStatsRecordReadBack(VkCommandBuffer commandBuffer) {
  VkBufferMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.buffer = g_sharcLockBuffer;
  barrier.offset = 0u;
  barrier.size = 128u;
  vkCmdPipelineBarrier(commandBuffer,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 1u,
                       &barrier, 0u, nullptr);

  VkBufferCopy copy{};
  copy.srcOffset = 0u;
  copy.dstOffset = 0u;
  copy.size = 128u;

  vkCmdCopyBuffer(commandBuffer, g_sharcLockBuffer, g_sharcProbeStagingBuffer,
                  1u, &copy);
}
void sharcStatsTick() {
  if (g_sharcStatsDone || !g_sharcZeroed || !g_sharcBuffersReady) {
    return;
  }

  ++g_sharcStatsFrameTick;

  if (g_sharcStatsFrameTick < SHARC_STATS_FRAMES) {
    return;
  }

  ensureSharcStaging();

  if (g_sharcProbeStagingBuffer == VK_NULL_HANDLE) {
    g_sharcStatsDone = true;
    return;
  }

  sharcProbeOneShotSubmit(sharcStatsRecordReadBack,
                          "SHaRC stats read-back submit failed");

  uint32_t words[32] = {0u};

  void *mapped = nullptr;
  check(vkMapMemory(g_device, g_sharcProbeStagingMemory, 0u, 128u, 0u, &mapped),
        "map SHaRC stats staging failed");

  std::memcpy(words, mapped, 128u);
  vkUnmapMemory(g_device, g_sharcProbeStagingMemory);

  const auto sharcSampledPerFrame = [](uint32_t value,
                                       uint32_t frames) -> double {
    return frames != 0u ? 256.0 * static_cast<double>(value) /
                              static_cast<double>(frames)
                        : 0.0;
  };

  const double sharcUpdatesPerFrame =
      sharcSampledPerFrame(words[8], g_sharcStatsFrameTick);
  const double sharcFailsPerFrame =
      sharcSampledPerFrame(words[10], g_sharcStatsFrameTick);
  const double sharcHitsPerFrame =
      sharcSampledPerFrame(words[11], g_sharcStatsFrameTick);

  const double sharcReachedPerFrame =
      sharcSampledPerFrame(words[12], g_sharcStatsFrameTick);
  const double sharcEligiblePerFrame =
      sharcSampledPerFrame(words[13], g_sharcStatsFrameTick);
  const double sharcHitRateRaw =
      sharcReachedPerFrame > 0.0
          ? (sharcHitsPerFrame * 100.0 / sharcReachedPerFrame)
          : 0.0;
  const double sharcHitRateElig =
      sharcEligiblePerFrame > 0.0
          ? (sharcHitsPerFrame * 100.0 / sharcEligiblePerFrame)
          : 0.0;

  char line[1400];
  _snprintf_s(line, sizeof(line), _TRUNCATE,
              "[SHARC STATS] frames=%u | GI跳数=%u | block=%ux%u | "
              "update=%.0f/frame fails=%.0f/frame | "
              "queryHits=%.0f/frame | queryEligible=%.0f/frame | "
              "query到达=%.0f/frame | "
              "hitRateRaw=%.1f%% hitRateElig=%.1f%% | lock0=%08X",
              g_sharcStatsFrameTick, g_perfGiBounces.load(),
              sharcFrameBlock(g_rtOutputWidth, g_rtOutputHeight),
              sharcFrameBlock(g_rtOutputWidth, g_rtOutputHeight),
              sharcUpdatesPerFrame, sharcFailsPerFrame, sharcHitsPerFrame,
              sharcEligiblePerFrame, sharcReachedPerFrame, sharcHitRateRaw,
              sharcHitRateElig, words[0]);

  RTLogFlushed(line);

  g_sharcStatsDone = true;
}
