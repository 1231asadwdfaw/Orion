// Drive the actual Orion pass and RT's NRD adapter without a game or a TLAS.
#include "../../cpp/linux/fsr4/Fsr4Pass.h"
extern "C" void
Java_com_example_vulkan_NativeVulkan_setFsr4Device(JNIEnv *, jclass, jlong);
extern "C" void Java_com_example_vulkan_NativeVulkan_setFsr4Mode(JNIEnv *,
                                                                 jclass, jint);
unsigned fsrErrors = 0;
bool fsrTest = false, missingAssets = false;
Fsr4Plan testPlan;

void testFsr4Modes() {
  auto set = [](int mode) {
    Java_com_example_vulkan_NativeVulkan_setFsr4Mode(nullptr, nullptr, mode);
  };
  auto expect = [](bool ok) {
    if (!ok)
      throw std::runtime_error("FSR4 plan mismatch");
  };
  auto native = planLinuxFsr4(960, 540, 0, {});
  expect(!native.enabled && native.width == 960);
  Java_com_example_vulkan_NativeVulkan_setFsr4Device(
      nullptr, nullptr, reinterpret_cast<jlong>(g_physicalDevice));
  set(0);
  expect(!planLinuxFsr4(960, 540, 0, {}).enabled);
  set(3);
  expect(!planLinuxFsr4(3841, 2160, 0, {}).enabled);
  expect(planLinuxFsr4(960, 540, 50, {}).width == 480);
  auto render = [&](int preset, unsigned w, unsigned h, VkExtent2D exact,
                    unsigned rw, unsigned rh, bool ultra) {
    set(preset);
    testPlan = planLinuxFsr4(w, h, 0, exact);
    expect(testPlan.enabled && testPlan.width == rw && testPlan.height == rh &&
           testPlan.ultra == ultra);
    g_dlssOutputWidth = w;
    g_dlssOutputHeight = h;
    run(rw, rh);
  };
  render(3, 960, 540, {}, 640, 360, false);
  if (missingAssets) {
    destroyLinuxFsr4();
    return;
  }
  render(4, 961, 540, {}, 565, 317, false);
  render(5, 961, 541, {}, 480, 270, false);
  render(2, 960, 541, {}, 720, 405, false);
  render(6, 2122, 1129, {707, 376}, 707, 376, true);
  render(3, 2560, 1408, {}, 1706, 938, false);
  render(1, 960, 540, {}, 960, 540, false);
  render(3, 960, 540, {}, 640, 360, false);
  destroyLinuxFsr4();
  if (fsrErrors)
    throw std::runtime_error("invalid FSR4 output");
}

struct FsrOutput {
  VkDeviceMemory memory{};
  void init(const VkImage *src) {
    g_rtOutputImage = src[0];
    g_dlssDepthImage = src[1];
    g_motionImage = src[7];
    g_rtOutputWidth = testPlan.width;
    g_rtOutputHeight = testPlan.height;
    g_dlssOutputLayout = g_dlssDepthLayout = g_motionLayout = g_rtOutputLayout =
        VK_IMAGE_LAYOUT_GENERAL;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    ci.extent = {g_dlssOutputWidth, g_dlssOutputHeight, 1};
    ci.arrayLayers = ci.mipLevels = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    verify(vkCreateImage(g_device, &ci, nullptr, &g_dlssOutputImage),
           "fsr image");
    VkMemoryRequirements r{};
    vkGetImageMemoryRequirements(g_device, g_dlssOutputImage, &r);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.memoryTypeIndex = findMemoryType(g_physicalDevice, r.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    ai.allocationSize = r.size;
    verify(vkAllocateMemory(g_device, &ai, nullptr, &memory),
           "fsr output memory");
    verify(vkBindImageMemory(g_device, g_dlssOutputImage, memory, 0),
           "fsr output bind");
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = g_dlssOutputImage;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = ci.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    verify(vkCreateImageView(g_device, &vi, nullptr, &g_dlssOutputView),
           "fsr output view");
  }
  void dispatch(VkCommandBuffer cmd, bool nrd, unsigned frame) {
    if (frame == 0) {
      VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      b.image = g_dlssOutputImage;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &b);
      VkClearColorValue sentinel{{-99, -99, -99, -99}};
      vkCmdClearColorImage(cmd, g_dlssOutputImage, VK_IMAGE_LAYOUT_GENERAL,
                           &sentinel, 1, &b.subresourceRange);
    }
    const bool ok = recordLinuxFsr4(cmd, testPlan, nrd);
    if (missingAssets) {
      auto next = planLinuxFsr4(g_dlssOutputWidth, g_dlssOutputHeight, 0, {});
      if (ok || next.enabled || next.width != g_dlssOutputWidth ||
          next.height != g_dlssOutputHeight)
        throw std::runtime_error("FSR4 native fallback failed");
      return;
    }
    if (!ok)
      throw std::runtime_error("FSR4 did not record");
  }
  void check(const _Float16 *out, unsigned frame) {
    unsigned bad = 0, first = 0, last = 0;
    float lo = 1e6f, hi = -1e6f;
    for (unsigned i = 0; i < g_dlssOutputWidth * g_dlssOutputHeight; i++)
      for (unsigned k = 0; k < 3; k++) {
        float v = out[i * 4 + k];
        const auto x = i % g_dlssOutputWidth, y = i / g_dlssOutputWidth;
        if (((g_dlssOutputWidth & 1) && x + 1 == g_dlssOutputWidth &&
             v != out[4 * (i - 1) + k]) ||
            ((g_dlssOutputHeight & 1) && y + 1 == g_dlssOutputHeight &&
             v != out[4 * (i - g_dlssOutputWidth) + k]))
          throw std::runtime_error("FSR4 edge mismatch");
        if (!std::isfinite(v) || v == -99) {
          if (!bad)
            first = i;
          last = i;
          ++bad;
          continue;
        }
        lo = std::min(lo, v);
        hi = std::max(hi, v);
      }
    if (bad) {
      std::cerr << "invalid=" << bad << " first=" << first % g_dlssOutputWidth
                << "," << first / g_dlssOutputWidth
                << " last=" << last % g_dlssOutputWidth << ","
                << last / g_dlssOutputWidth << " rgb=" << float(out[4 * first])
                << " frame=" << frame << "\n";
      ++fsrErrors;
    }
    if (hi - lo < .2f)
      throw std::runtime_error("FSR4 output lost contrast");
    if (frame == 0 || frame == 15)
      std::cout << "FSR4 output " << g_dlssOutputWidth << "x"
                << g_dlssOutputHeight << " frame=" << frame << " RGB=" << lo
                << ".." << hi << std::endl;
  }
  ~FsrOutput() {
    if (!memory)
      return;
    vkDestroyImageView(g_device, g_dlssOutputView, nullptr);
    vkDestroyImage(g_device, g_dlssOutputImage, nullptr);
    vkFreeMemory(g_device, memory, nullptr);
  }
};
