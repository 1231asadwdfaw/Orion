// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#include "OrionInternal.h"
#include "LavaFlow.h"
#include "TrackingHooks.h"

namespace LavaFlow {
namespace {
constexpr uint32_t size = 512;
struct Resources {
    VkImage image{};
    VkImageView view{};
    VkDeviceMemory memory{};
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkSampler sampler{};
    VkDescriptorSetLayout setLayout{};
    VkDescriptorPool pool{};
    VkDescriptorSet set{};
    VkPipelineLayout pipelineLayout{};
    VkPipeline pipeline{};
    int64_t tick = -1;
} flow;
}

void destroy() {
    if (flow.pipeline) vkDestroyPipeline(g_device, flow.pipeline, nullptr);
    if (flow.pipelineLayout) vkDestroyPipelineLayout(g_device, flow.pipelineLayout, nullptr);
    if (flow.pool) vkDestroyDescriptorPool(g_device, flow.pool, nullptr);
    if (flow.setLayout) vkDestroyDescriptorSetLayout(g_device, flow.setLayout, nullptr);
    if (flow.sampler) vkDestroySampler(g_device, flow.sampler, nullptr);
    destroyHistoryImage(flow.image, flow.memory, flow.view, flow.layout);
    flow = {};
}

void create() {
    if (flow.pipeline) return;
    static_assert(binding < RT_DESCRIPTOR_MAX_BINDINGS);
    VkShaderModule module{};
    try {
        createRRGuideImage(size, size, VK_FORMAT_R8G8B8A8_UNORM,
            flow.image, flow.memory, flow.view, flow.layout);
        VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sampler.minFilter = sampler.magFilter = VK_FILTER_LINEAR;
        sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        check(vkCreateSampler(g_device, &sampler, nullptr, &flow.sampler), "lava sampler");

        VkDescriptorSetLayoutBinding output{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
                                            VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sets.bindingCount = 1;
        sets.pBindings = &output;
        check(vkCreateDescriptorSetLayout(g_device, &sets, nullptr, &flow.setLayout), "lava set layout");
        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.maxSets = pool.poolSizeCount = 1;
        pool.pPoolSizes = &ps;
        check(vkCreateDescriptorPool(g_device, &pool, nullptr, &flow.pool), "lava descriptor pool");
        VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        alloc.descriptorPool = flow.pool;
        alloc.descriptorSetCount = 1;
        alloc.pSetLayouts = &flow.setLayout;
        check(vkAllocateDescriptorSets(g_device, &alloc, &flow.set), "lava descriptor set");

        VkPushConstantRange time{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(float)};
        VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout.setLayoutCount = layout.pushConstantRangeCount = 1;
        layout.pSetLayouts = &flow.setLayout;
        layout.pPushConstantRanges = &time;
        check(vkCreatePipelineLayout(g_device, &layout, nullptr, &flow.pipelineLayout), "lava pipeline layout");
        module = createShaderModule(g_device, loadSpv("shaders/lava_flow.comp.spv"));
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.layout = flow.pipelineLayout;
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        check(vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1, &ci, nullptr, &flow.pipeline),
              "lava flow pipeline");
        vkDestroyShaderModule(g_device, module, nullptr);
        module = VK_NULL_HANDLE;

        VkDescriptorImageInfo image{VK_NULL_HANDLE, flow.view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = flow.set;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        write.descriptorCount = 1;
        write.pImageInfo = &image;
        vkUpdateDescriptorSets(g_device, 1, &write, 0, nullptr);
        image.sampler = flow.sampler;
        write.dstBinding = binding;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        for (auto set : g_rtDescriptorRingSets) {
            write.dstSet = set;
            vkUpdateDescriptorSets(g_device, 1, &write, 0, nullptr);
        }
        g_rtDescriptorWrittenBindingCount[binding] = 1;
        RTLog("[LAVA] 512x512 flow ready, 30 Hz");
    } catch (...) {
        if (module) vkDestroyShaderModule(g_device, module, nullptr);
        destroy();
        throw;
    }
}

void record(VkCommandBuffer cmd) {
    // Same clock as the ray shaders. Skip missed ticks rather than catching up.
    float seconds = 0.0f;
    if (g_cameraUboMapped)
        std::memcpy(&seconds, &static_cast<const CameraUBO*>(g_cameraUboMapped)->padding, sizeof(seconds));
    const int64_t tick = static_cast<int64_t>(seconds * 30.0);
    if (tick == flow.tick) return;
    const float t = float(tick / 30.0);
    const bool first = flow.layout == VK_IMAGE_LAYOUT_UNDEFINED;
    constexpr VkPipelineStageFlags readers = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.image = flow.image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.oldLayout = flow.layout;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcAccessMask = first ? 0 : VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, first ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : readers,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, flow.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, flow.pipelineLayout,
                            0, 1, &flow.set, 0, nullptr);
    vkCmdPushConstants(cmd, flow.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(t), &t);
    vkCmdDispatch(cmd, size/8, size/8, 1);
    b.oldLayout = b.newLayout;
    b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, readers,
        0, 0, nullptr, 0, nullptr, 1, &b);
    flow.layout = b.newLayout;
    flow.tick = tick;
}
}
