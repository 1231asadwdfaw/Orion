// SPDX-License-Identifier: Apache-2.0
#include "OrionInternal.h"
#include <fstream>

// Surface creation can precede RT initialization. Own all presentation
// resources on the actual RenderPearl device, including for menu-only frames.
// Commit only after vkCreateSwapchainKHR has succeeded.
static std::atomic<bool> linuxHdr10Active{false};
bool linuxHdr10Committed() { return linuxHdr10Active.load(); }
namespace {
struct Presenter {
  VkDevice device{};
  VkExtent2D extent{};
  VkDescriptorSetLayout setLayout{};
  VkPipelineLayout layout{};
  VkPipeline pipeline{};
  VkDescriptorPool pool{};
  VkDescriptorSet set{};
  VkImage image{};
  VkDeviceMemory memory{};
  VkImageView view{};

  void release() {
    if (!device)
      return;
    vkDeviceWaitIdle(device);
    vkDestroyDescriptorPool(device, pool, nullptr);
    vkDestroyPipeline(device, pipeline, nullptr);
    vkDestroyPipelineLayout(device, layout, nullptr);
    vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
    vkDestroyImageView(device, view, nullptr);
    vkDestroyImage(device, image, nullptr);
    vkFreeMemory(device, memory, nullptr);
    *this = {};
  }
  bool prepare(VkPhysicalDevice physical, VkDevice d, VkExtent2D size) {
    if (!physical || !d || !size.width || !size.height)
      return false;
    if (device && device != d)
      return false;
    if (device && extent.width == size.width && extent.height == size.height &&
        pipeline)
      return true;
    release();
    device = d;
    extent = size;
    VkFormatProperties props{};
    vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_R16G16B16A16_SFLOAT,
                                        &props);
    constexpr auto required = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
                              VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                              VK_FORMAT_FEATURE_BLIT_DST_BIT |
                              VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
    if ((props.optimalTilingFeatures & required) != required)
      return false;
    vkGetPhysicalDeviceFormatProperties(
        physical, VK_FORMAT_A2B10G10R10_UNORM_PACK32, &props);
    if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))
      return false;
    std::ifstream input(
        ResolveRTXRuntimePath("shaders/orion_hdr_present.comp.spv"),
        std::ios::binary | std::ios::ate);
    const auto bytes = input.tellg();
    if (bytes < 20 || bytes > 1048576 || bytes % 4)
      return false;
    std::vector<uint32_t> code(size_t(bytes) / 4);
    if (!input.seekg(0).read(reinterpret_cast<char *>(code.data()), bytes) ||
        code[0] != 0x07230203)
      return false;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    ci.extent = {size.width, size.height, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    if (vkCreateImage(d, &ci, nullptr, &image) != VK_SUCCESS)
      return false;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(d, image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = findMemoryType(physical, req.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(d, &ai, nullptr, &memory) != VK_SUCCESS ||
        vkBindImageMemory(d, image, memory, 0) != VK_SUCCESS)
      return false;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = ci.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(d, &vi, nullptr, &view) != VK_SUCCESS)
      return false;
    VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
                                         VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo si{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    si.bindingCount = 1;
    si.pBindings = &binding;
    if (vkCreateDescriptorSetLayout(d, &si, nullptr, &setLayout) != VK_SUCCESS)
      return false;
    VkDescriptorPoolSize ps{binding.descriptorType, 1};
    VkDescriptorPoolCreateInfo pi{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.poolSizeCount = pi.maxSets = 1;
    pi.pPoolSizes = &ps;
    if (vkCreateDescriptorPool(d, &pi, nullptr, &pool) != VK_SUCCESS)
      return false;
    VkDescriptorSetAllocateInfo alloc{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = pool;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &setLayout;
    if (vkAllocateDescriptorSets(d, &alloc, &set) != VK_SUCCESS)
      return false;
    VkDescriptorImageInfo ii{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.descriptorType = binding.descriptorType;
    write.descriptorCount = 1;
    write.pImageInfo = &ii;
    vkUpdateDescriptorSets(d, 1, &write, 0, nullptr);
    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(float)};
    VkPipelineLayoutCreateInfo li{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    li.setLayoutCount = li.pushConstantRangeCount = 1;
    li.pSetLayouts = &setLayout;
    li.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(d, &li, nullptr, &layout) != VK_SUCCESS)
      return false;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = bytes;
    mi.pCode = code.data();
    VkShaderModule module{};
    if (vkCreateShaderModule(d, &mi, nullptr, &module) != VK_SUCCESS)
      return false;
    VkComputePipelineCreateInfo pc{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pc.layout = layout;
    pc.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pc.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pc.stage.module = module;
    pc.stage.pName = "main";
    auto result =
        vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &pc, nullptr, &pipeline);
    vkDestroyShaderModule(d, module, nullptr);
    return result == VK_SUCCESS;
  }

  // Preserve the original blit's crop, flip and scale. Its source is the
  // main target (also used for F2), never sample or overwrite the swapchain.
  VkImage record(VkCommandBuffer cmd, VkImage source, VkImageBlit &region,
                 VkFilter filter, float white) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    constexpr auto transfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
    constexpr auto compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    // The previous frame may still be reading this same intermediate.
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, transfer, 0,
                         0, nullptr, 0, nullptr, 1, &b);
    vkCmdBlitImage(cmd, source, VK_IMAGE_LAYOUT_GENERAL, image,
                   VK_IMAGE_LAYOUT_GENERAL, 1, &region, filter);
    b.oldLayout = b.newLayout;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, transfer, compute, 0, 0, nullptr, 0, nullptr, 1,
                         &b);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1,
                            &set, 0, nullptr);
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                       sizeof(float), &white);
    vkCmdDispatch(cmd, (extent.width + 15) / 16, (extent.height + 15) / 16, 1);
    b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, compute, transfer, 0, 0, nullptr, 0, nullptr, 1,
                         &b);
    region.srcSubresource = region.dstSubresource;
    region.srcOffsets[0] = region.dstOffsets[0];
    region.srcOffsets[1] = region.dstOffsets[1];
    return image;
  }
};
Presenter presenter;
} // namespace
extern "C" JNIEXPORT jboolean JNICALL
Java_com_example_vulkan_NativeVulkan_prepareHdr10(JNIEnv *, jclass,
                                                  jlong physical, jlong device,
                                                  jint width, jint height) {
  try {
    if (presenter.prepare(reinterpret_cast<VkPhysicalDevice>(physical),
                          reinterpret_cast<VkDevice>(device),
                          {uint32_t(width), uint32_t(height)}))
      return JNI_TRUE;
  } catch (const std::exception &ex) {
    RTLog(ex.what());
  }
  if (presenter.device == reinterpret_cast<VkDevice>(device))
    presenter.release();
  RTLog("[HDR10] cannot prepare presentation pass, using SDR");
  return JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_commitHdr10(JNIEnv *, jclass, jlong device,
                                                 jboolean active) {
  if (presenter.device &&
      presenter.device != reinterpret_cast<VkDevice>(device))
    return;
  linuxHdr10Active = active && presenter.pipeline;
  if (!active)
    presenter.release();
}
extern "C" JNIEXPORT jlong JNICALL
Java_com_example_vulkan_NativeVulkan_encodeHdr10(JNIEnv *, jclass, jlong cmd,
                                                 jlong source, jlong region,
                                                 jint filter) {
  if (!linuxHdr10Active || !presenter.pipeline)
    return source;
  return reinterpret_cast<jlong>(presenter.record(
      reinterpret_cast<VkCommandBuffer>(cmd), reinterpret_cast<VkImage>(source),
      *reinterpret_cast<VkImageBlit *>(region), VkFilter(filter),
      g_hdrReferenceWhiteNits.load()));
}
