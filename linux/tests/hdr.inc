extern "C" {
jboolean Java_com_example_vulkan_NativeVulkan_prepareHdr10(JNIEnv *, jclass,
                                                           jlong, jlong, jint,
                                                           jint);
void Java_com_example_vulkan_NativeVulkan_commitHdr10(JNIEnv *, jclass, jlong,
                                                      jboolean);
jlong Java_com_example_vulkan_NativeVulkan_encodeHdr10(JNIEnv *, jclass, jlong,
                                                       jlong, jlong, jint);
}
struct HdrImage {
  VkImage image{};
  VkImageView view{};
  VkDeviceMemory mem{};
  HdrImage(unsigned w, unsigned h, VkFormat format) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage =
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (format == VK_FORMAT_R16G16B16A16_SFLOAT)
      ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    verify(vkCreateImage(g_device, &ci, nullptr, &image), "image");
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(g_device, image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = findMemoryType(g_physicalDevice, req.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    verify(vkAllocateMemory(g_device, &ai, nullptr, &mem), "memory");
    verify(vkBindImageMemory(g_device, image, mem, 0), "bind");
    if (ci.usage & VK_IMAGE_USAGE_STORAGE_BIT) {
      VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vi.image = image;
      vi.format = format;
      vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      verify(vkCreateImageView(g_device, &vi, nullptr, &view), "view");
    }
  }
  ~HdrImage() {
    vkDestroyImageView(g_device, view, nullptr);
    vkDestroyImage(g_device, image, nullptr);
    vkFreeMemory(g_device, mem, nullptr);
  }
};

void hdrReadback(unsigned w, unsigned h) {
  const jlong d = reinterpret_cast<jlong>(g_device);
  if (!Java_com_example_vulkan_NativeVulkan_prepareHdr10(
          nullptr, nullptr, reinterpret_cast<jlong>(g_physicalDevice), d, w, h))
    throw std::runtime_error("HDR presenter init");
  Java_com_example_vulkan_NativeVulkan_commitHdr10(nullptr, nullptr, d, true);
  if (!hdrOutputActive())
    throw std::runtime_error("HDR gate");
  HdrImage main(w, h, VK_FORMAT_R16G16B16A16_SFLOAT);
  HdrImage out(w, h, VK_FORMAT_A2B10G10R10_UNORM_PACK32);
  Buffer readback(w * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  NightFixture producer;
  producer.init("shaders/hdr-test.comp.spv", main.view);
  VkCommandBufferAllocateInfo ai{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = pool;
  ai.commandBufferCount = 1;
  VkCommandBuffer cmd;
  verify(vkAllocateCommandBuffers(g_device, &ai, &cmd), "cmd");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  verify(vkBeginCommandBuffer(cmd, &bi), "begin");
  auto barrier = [&](VkImage image, VkImageLayout old, VkImageLayout next) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.image = image;
    b.oldLayout = old;
    b.newLayout = next;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.srcAccessMask = b.dstAccessMask =
        VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
  };
  constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
  constexpr auto dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier(main.image, VK_IMAGE_LAYOUT_UNDEFINED, general);
  barrier(out.image, VK_IMAGE_LAYOUT_UNDEFINED, dst);
  producer.record(cmd, w, h);
  barrier(main.image, general, general);
  for (int i = 0; i < 3; i++) {
    if (i)
      barrier(out.image, dst, dst);
    VkImageBlit blit{};
    blit.srcSubresource =
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[0] = {0, int(h), 0};
    blit.srcOffsets[1] = {int(w), 0, 1};
    blit.dstOffsets[1] = {int(w), int(h), 1};
    auto src = reinterpret_cast<VkImage>(
        Java_com_example_vulkan_NativeVulkan_encodeHdr10(
            nullptr, nullptr, reinterpret_cast<jlong>(cmd),
            reinterpret_cast<jlong>(main.image), reinterpret_cast<jlong>(&blit),
            VK_FILTER_NEAREST));
    vkCmdBlitImage(cmd, src, general, out.image, dst, 1, &blit,
                   VK_FILTER_NEAREST);
  }
  barrier(out.image, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
  VkBufferImageCopy copy{};
  copy.imageExtent = {w, h, 1};
  copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  vkCmdCopyImageToBuffer(cmd, out.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         readback.handle, 1, &copy);
  verify(vkEndCommandBuffer(cmd), "end");
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  verify(vkQueueSubmit(work, 1, &si, VK_NULL_HANDLE), "submit");
  verify(vkQueueWaitIdle(work), "wait");
  vkFreeCommandBuffers(g_device, pool, 1, &cmd);
  auto pq = [](double nits) {
    double m = std::pow(nits / 10000., 2610. / 16384.);
    return int(std::round(1023 * std::pow((3424. / 4096. + 2413. / 128. * m) /
                                              (1. + 2392. / 128. * m),
                                          2523. / 32.)));
  };
  int worst = 0;
  const auto *data = reinterpret_cast<uint32_t *>(readback.data);
  for (unsigned x = 0; x < w; x++) {
    int expected[5][3]{};
    for (int k = 0; k < 3; k++) {
      expected[0][k] = pq(306);
      expected[1][k] = pq(306 * (k == 0   ? .627404
                                 : k == 1 ? .069097
                                          : .0163916));
      expected[2][k] = pq(306 * std::pow(.555 / 1.055, 2.4));
      expected[3][k] = 0;
      expected[4][k] = pq(1000. * x / (w - 1));
    }
    for (unsigned y = 0; y < h; y++) {
      auto packed = data[(h - y - 1) * w + x];
      if ((packed >> 30) != 3)
        throw std::runtime_error("wrong alpha");
      for (int k = 0; k < 3; k++)
        worst = std::max(worst, std::abs(int((packed >> (10 * k)) & 1023) -
                                         expected[std::min(y, 4u)][k]));
    }
  }
  std::cout << "HDR10 " << w << "x" << h
            << " white=" << (data[(h - 1) * w] & 1023)
            << " peak=" << (data[w - 1] & 1023) << " maxCodeError=" << worst
            << "\n";
  if (worst > 1)
    throw std::runtime_error("HDR10 code mismatch");
}
void testHdr10() {
  g_hdrRequested = g_hdrSurfaceSupported = true;
  g_hdrReferenceWhiteNits = 306.f;
  if (hdrOutputActive())
    throw std::runtime_error("premature HDR");
  hdrReadback(960, 540);
  hdrReadback(2122, 1129);
  hdrReadback(2560, 1408);
  hdrReadback(961, 541);
  Java_com_example_vulkan_NativeVulkan_commitHdr10(
      nullptr, nullptr, reinterpret_cast<jlong>(g_device), false);
  if (hdrOutputActive())
    throw std::runtime_error("HDR stuck active");
}
