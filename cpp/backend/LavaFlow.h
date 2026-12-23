#pragma once
#include <vulkan/vulkan.h>

namespace LavaFlow {
constexpr uint32_t binding = 111;
void create();
void record(VkCommandBuffer cmd);
void destroy();
}
