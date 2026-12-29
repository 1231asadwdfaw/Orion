// Linux adapter to the Fsr411 Vulkan runtime from the local RTest package.
#include "Fsr4Pass.h"
#include "OrionInternal.h"
#include <chrono>
#include <cstdlib>
#include <memory>
#ifdef ORION_FSR411
#include "fsr411.h"
#endif

namespace {
std::atomic<VkPhysicalDevice> negotiated{};
std::atomic<int> mode{3};
#ifdef ORION_FSR411
using Clock = std::chrono::steady_clock;
struct State {
  std::unique_ptr<Fsr411::Upscaler> upscaler;
  // The runtime maps and rewrites an eight-slot host constant ring. Never
  // overwrite an outstanding slot, even if the game queues extra frames.
  std::array<VkEvent, Fsr411::kFramesInFlight> done{};
  uint64_t submissions{}, generation{};
  uint32_t ow{}, oh{}, rw{}, rh{}, camera{};
  bool ultra{}, previousNrd{}, skipped{true};
  int failedMode{-1};
  Clock::time_point last{};
};
State state;
void release() {
  for (auto event : state.done)
    if (event)
      vkDestroyEvent(g_device, event, nullptr);
  state = {};
}
void sync(VkCommandBuffer cmd, VkPipelineStageFlags src,
          VkPipelineStageFlags dst, VkAccessFlags from, VkAccessFlags to) {
  VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  barrier.srcAccessMask = from;
  barrier.dstAccessMask = to;
  vkCmdPipelineBarrier(cmd, src, dst, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}

// The 4.1.1 INT8 postpass writes complete 2x2 tiles. Extend the last
// reconstructed texel into any unpaired row/column. All sources are inside
// the even rectangle; the three destinations are disjoint, including corner.
void extendEdge(VkCommandBuffer cmd, uint32_t w, uint32_t h) {
  if (!((w | h) & 1u))
    return;
  const uint32_t x = w & ~1u, y = h & ~1u;
  VkImageCopy regions[3]{};
  unsigned count = 0;
  auto region = [&](uint32_t left, uint32_t top, uint32_t width,
                    uint32_t height) {
    auto &r = regions[count++];
    r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.srcOffset = {int32_t(left ? left - 1 : 0), int32_t(top ? top - 1 : 0), 0};
    r.dstOffset = {int32_t(left), int32_t(top), 0};
    r.extent = {width, height, 1};
  };
  if (x != w)
    region(x, 0, 1, y);
  if (y != h)
    region(0, y, x, 1);
  if (x != w && y != h)
    region(x, y, 1, 1);
  vkCmdCopyImage(cmd, g_dlssOutputImage, VK_IMAGE_LAYOUT_GENERAL,
                 g_dlssOutputImage, VK_IMAGE_LAYOUT_GENERAL, count, regions);
  sync(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
       VK_ACCESS_TRANSFER_WRITE_BIT,
       VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}
#endif
} // namespace

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_setFsr4Device(JNIEnv *, jclass,
                                                   jlong physical) {
#ifdef ORION_FSR411
  negotiated = reinterpret_cast<VkPhysicalDevice>(physical);
  RTLog(physical ? "[FSR4] requested portable INT8 device features"
                 : "[FSR4] disabled or required device features unavailable");
#else
  RTLog("[FSR4] runtime not built, using native/linear output");
#endif
}
extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_setFsr4Mode(JNIEnv *, jclass, jint value) {
  mode = value >= 0 && value <= 6 ? value : 0;
}

bool linuxFsr4Requested() {
  return mode.load() != 0 && g_physicalDevice &&
         negotiated.load() == g_physicalDevice;
}

Fsr4Plan planLinuxFsr4(uint32_t ow, uint32_t oh, int percent,
                       VkExtent2D overrideSize) {
  const int preset = mode.load();
  bool enabled = preset && g_physicalDevice &&
                 negotiated.load() == g_physicalDevice && ow >= 64 &&
                 oh >= 64 && ow <= 3840 && oh <= 2160;
#ifdef ORION_FSR411
  if (state.failedMode == preset)
    enabled = false;
  else
    state.failedMode = -1;
#endif
  // Match RTest's source-pixel rounding for presets. Retain Orion custom
  // percentage rounding and the exact-size diagnostic override.
  constexpr float ratios[]{1.f, 1.f, 4.f / 3.f, 1.5f, 1.7f, 2.f, 3.f};
  auto scale = [&](uint32_t n) {
    if (n < 64 || percent == 100)
      return n;
    if (percent >= 33 && percent < 100)
      return std::max(64u, ((n * percent + 50u) / 100u) & ~1u);
    return enabled ? std::max(64u, uint32_t(n / ratios[preset])) : n;
  };
  uint32_t rw = scale(ow), rh = scale(oh);
  if (overrideSize.width >= 64 && overrideSize.height >= 64 &&
      overrideSize.width <= ow && overrideSize.height <= oh) {
    rw = overrideSize.width;
    rh = overrideSize.height;
  }
  return {rw, rh, enabled,
          enabled && rw * 100u <= ow * 34u && rh * 100u <= oh * 34u};
}

void destroyLinuxFsr4() {
#ifdef ORION_FSR411
  // Cleanup.cpp has already completed all submissions.
  release();
#endif
  negotiated = nullptr;
}

bool recordLinuxFsr4(VkCommandBuffer cmd, Fsr4Plan plan, bool nrd) {
#ifndef ORION_FSR411
  return false;
#else
  auto &s = state;
  const auto ow = g_dlssOutputWidth, oh = g_dlssOutputHeight;
  const auto rw = g_rtOutputWidth, rh = g_rtOutputHeight;
  if (s.upscaler &&
      (!plan.enabled || s.ow != ow || s.oh != oh || s.ultra != plan.ultra)) {
    // Record() destroys its internal images on an output/model switch.
    // Drain only on replacement, never on ordinary frames.
    if (vkDeviceWaitIdle(g_device) != VK_SUCCESS)
      throw std::runtime_error("FSR4 device lost on reconfiguration");
    const int failed = s.failedMode;
    release();
    s.failedMode = failed;
  }
  if (!plan.enabled)
    return false;
  auto fail = [&](const std::string &reason) {
    s.skipped = true;
    s.failedMode = mode.load();
    RTLog("[FSR4] linear fallback: " + reason);
    return false;
  };
  const auto &cam = g_cameraUboHost;
  if (!cmd || !g_rtOutputImage || !g_rtOutputView || !g_motionImage ||
      !g_motionView || !g_dlssDepthImage || !g_dlssDepthView ||
      !g_dlssOutputImage || !g_dlssOutputView ||
      g_rtOutputLayout != VK_IMAGE_LAYOUT_GENERAL ||
      g_motionLayout != VK_IMAGE_LAYOUT_GENERAL ||
      g_dlssDepthLayout != VK_IMAGE_LAYOUT_GENERAL ||
      g_dlssOutputLayout != VK_IMAGE_LAYOUT_GENERAL || rw != plan.width ||
      rh != plan.height || !ow || !oh)
    return fail("missing or mismatched frame targets");
  if (!std::isfinite(cam.cloudLightParams[0]) ||
      !std::isfinite(cam.cloudLightParams[1])) {
    s.skipped = true;
    return false;
  }
  try {
    if (!s.upscaler) {
      auto assets = ResolveRTXRuntimePath("shaders/fsr411");
      s.upscaler = std::make_unique<Fsr411::Upscaler>(g_physicalDevice,
                                                      g_device, assets, false);
      s.ow = ow;
      s.oh = oh;
      s.ultra = plan.ultra;
    }
    auto &done = s.done[s.submissions % s.done.size()];
    if (!done) {
      VkEventCreateInfo e{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
      if (vkCreateEvent(g_device, &e, nullptr, &done) != VK_SUCCESS)
        return fail("cannot track constant buffer usage");
    } else {
      if (vkGetEventStatus(g_device, done) != VK_EVENT_SET) {
        if (!s.skipped)
          RTLog("[FSR4] constant ring busy, linear fallback for this frame");
        s.skipped = true;
        return false;
      }
      if (vkResetEvent(g_device, done) != VK_SUCCESS)
        return fail("event reset failed");
    }
    const auto now = Clock::now();
    Fsr411::Frame f{};
    f.cmdbuf = cmd;
    f.color = {g_rtOutputImage, g_rtOutputView, rw, rh};
    f.depth = {g_dlssDepthImage, g_dlssDepthView, rw, rh};
    f.motion = {g_motionImage, g_motionView, rw, rh};
    f.output = {g_dlssOutputImage, g_dlssOutputView, ow, oh};
    f.render_width = rw;
    f.render_height = rh;
    // Orion writes previous UV - current UV, without projection jitter.
    f.motion_scale[0] = float(rw);
    f.motion_scale[1] = float(rh);
    // Ray generation samples pixelCenter + jitter, just like RTest.
    f.jitter[0] = -cam.cloudLightParams[0];
    f.jitter[1] = -cam.cloudLightParams[1];
    f.ultra_performance = plan.ultra;
    const bool changed = s.generation != g_frameTargetGeneration ||
                         s.rw != rw || s.rh != rh || s.previousNrd != nrd;
    f.reset = changed || s.skipped || !cam.historyValid ||
              cam.frameCount != s.camera + 1u ||
              now - s.last > std::chrono::milliseconds(500);
    constexpr auto cs = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    constexpr auto all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    // Include the internal history and output reuse, plus RAW/NRD writes.
    sync(cmd, all, cs | VK_PIPELINE_STAGE_TRANSFER_BIT,
         VK_ACCESS_MEMORY_WRITE_BIT,
         VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
             VK_ACCESS_TRANSFER_WRITE_BIT);
    const bool ok = s.upscaler->Record(f);
    sync(cmd, cs | VK_PIPELINE_STAGE_TRANSFER_BIT, all,
         VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
         VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    if (!ok)
      return fail(s.upscaler->Error());
    extendEdge(cmd, ow, oh);
    vkCmdSetEvent(cmd, done, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    if (changed || s.skipped || s.submissions % 600 == 0)
      RTLog("[FSR4] recorded render=" + std::to_string(rw) + "x" +
            std::to_string(rh) + " -> output=" + std::to_string(ow) + "x" +
            std::to_string(oh) + " " + s.upscaler->Describe() +
            (nrd ? " input=REBLUR" : " input=RAW") +
            " reset=" + std::to_string(f.reset) +
            " cameraFrame=" + std::to_string(cam.frameCount));
    ++s.submissions;
    s.rw = rw;
    s.rh = rh;
    s.camera = cam.frameCount;
    s.last = now;
    s.skipped = false;
    s.previousNrd = nrd;
    s.generation = g_frameTargetGeneration;
    return true;
  } catch (const std::exception &e) {
    sync(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
         VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    return fail(e.what());
  }
#endif
}
