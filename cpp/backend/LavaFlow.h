// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <vulkan/vulkan.h>

namespace LavaFlow {
constexpr uint32_t binding = 111;
void create();
void record(VkCommandBuffer cmd);
void destroy();
}
