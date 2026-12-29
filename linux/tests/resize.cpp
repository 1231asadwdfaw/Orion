// Replay the equal-handle depth replacements seen in RADV traces. Link against
// the real backend and intercept Vulkan calls, never submit a stale descriptor.
#include "OrionInternal.h"
#include <cassert>
#undef vkUpdateDescriptorSets

static unsigned generation, display, exposure, ray, waits, depthWrites;
static bool live;
static VkImageView depth = (VkImageView)0x100;
PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice, const char *) {
  return nullptr;
}
VkResult vkDeviceWaitIdle(VkDevice) {
  ++waits;
  return VK_SUCCESS;
}
void vkDestroyImageView(VkDevice, VkImageView view,
                        const VkAllocationCallbacks *) {
  assert(live && view == depth && waits > generation);
  live = false;
}
void vkDestroyImage(VkDevice, VkImage, const VkAllocationCallbacks *) {}
void vkFreeMemory(VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) {}
VkResult vkCreateImage(VkDevice, const VkImageCreateInfo *,
                       const VkAllocationCallbacks *, VkImage *image) {
  *image = (VkImage)0x101;
  return VK_SUCCESS;
}
void vkGetImageMemoryRequirements(VkDevice, VkImage,
                                  VkMemoryRequirements *req) {
  *req = {4096, 1, 1};
}
void vkGetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *props) {
  props->memoryTypeCount = 1;
  props->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
}
VkResult vkAllocateMemory(VkDevice, const VkMemoryAllocateInfo *,
                          const VkAllocationCallbacks *, VkDeviceMemory *mem) {
  *mem = (VkDeviceMemory)0x102;
  return VK_SUCCESS;
}
VkResult vkBindImageMemory(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) {
  return VK_SUCCESS;
}
VkResult vkCreateImageView(VkDevice, const VkImageViewCreateInfo *,
                           const VkAllocationCallbacks *, VkImageView *out) {
  assert(!live);
  live = true;
  ++generation;
  *out = depth;
  return VK_SUCCESS;
}
void vkUpdateDescriptorSets(VkDevice, uint32_t n,
                            const VkWriteDescriptorSet *writes, uint32_t,
                            const VkCopyDescriptorSet *) {
  for (unsigned i = 0; i < n; ++i) {
    const auto &w = writes[i];
    if (!w.pImageInfo || w.pImageInfo->imageView != depth)
      continue;
    assert(live);
    ++depthWrites;
    if (w.dstSet == g_displayPostDescriptorSet && w.dstBinding == 7)
      display = generation;
    if (w.dstSet == g_aeHistogramSet && w.dstBinding == 2)
      exposure = generation;
    if (w.dstSet == g_rayTracingDescriptorSet && w.dstBinding == 7)
      ray = generation;
  }
}
int main() {
  g_device = (VkDevice)1;
  g_physicalDevice = (VkPhysicalDevice)2;
  g_rayTracingDescriptorSet = (VkDescriptorSet)3;
  g_displayPostDescriptorSet = (VkDescriptorSet)4;
  g_aeHistogramSet = (VkDescriptorSet)5;
  g_volumetricCloudSampler = g_volDepthSampler = (VkSampler)6;
  g_volumetricCloudResolvedView = (VkImageView)7;
  unsigned errors = 0;
  // Include a same-size replacement and a dormant consumer that missed a
  // resize.
  for (unsigned w : {960u, 2560u, 960u, 960u, 2560u, 960u}) {
    createDLSSDepthImage(w, w == 960 ? 540 : 1408);
    if (displayPostDepthBound())
      ++errors;
    if (generation == 5)
      continue;
    refreshDisplayPostDepthBinding();
    updateAeHistogramMeteringBindings();
    const auto writes = depthWrites;
    refreshDisplayPostDepthBinding();
    updateAeHistogramMeteringBindings();
    if (writes != depthWrites)
      ++errors;
    std::printf("width=%u depth=%u RT=%u display=%u exposure=%u\n", w,
                generation, ray, display, exposure);
    if (generation != ray || generation != display || generation != exposure ||
        !displayPostDepthBound())
      ++errors;
  }
  return errors ? 1 : 0;
}
