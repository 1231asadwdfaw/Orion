#pragma once
#include <vulkan/vulkan.h>

// Mode order matches RTXSettingsScreen. Snapshot the mode before sizing, so
// changing a setting cannot switch the model halfway through a frame.
struct Fsr4Plan {
  uint32_t width, height;
  bool enabled, ultra;
};
Fsr4Plan planLinuxFsr4(uint32_t ow, uint32_t oh, int percent,
                       VkExtent2D overrideSize);
bool linuxFsr4Requested();
bool recordLinuxFsr4(VkCommandBuffer cmd, Fsr4Plan plan, bool nrd);
void destroyLinuxFsr4();
