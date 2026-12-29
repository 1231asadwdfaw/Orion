// Small synthetic producer. Bind the same storage image/slot as the night pass
// without requiring a Minecraft world, a TLAS or a populated brick cache.
struct NightFixture {
  VkDescriptorSetLayout layout{};
  VkDescriptorPool pool{};
  VkDescriptorSet set{};
  VkPipelineLayout pipelineLayout{};
  VkPipeline pipeline{};

  void init(const char *path="shaders/night-test.comp.spv", VkImageView target=g_nrdDiffuseColorView) {
    auto code = loadSpv(path);
    VkDescriptorSetLayoutBinding binding{24, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                         1, VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo dl{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = 1;
    dl.pBindings = &binding;
    verify(vkCreateDescriptorSetLayout(g_device, &dl, nullptr, &layout),
           "night layout");
    VkDescriptorPoolSize size{binding.descriptorType, 1};
    VkDescriptorPoolCreateInfo dp{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = dp.poolSizeCount = 1;
    dp.pPoolSizes = &size;
    verify(vkCreateDescriptorPool(g_device, &dp, nullptr, &pool), "night pool");
    VkDescriptorSetAllocateInfo alloc{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = pool;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &layout;
    verify(vkAllocateDescriptorSets(g_device, &alloc, &set),
           "night descriptor");
    VkDescriptorImageInfo image{VK_NULL_HANDLE, target,
                                VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                               nullptr,
                               set,
                               binding.binding,
                               0,
                               1,
                               binding.descriptorType,
                               &image};
    vkUpdateDescriptorSets(g_device, 1, &write, 0, nullptr);
    VkPipelineLayoutCreateInfo pl{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &layout;
    verify(vkCreatePipelineLayout(g_device, &pl, nullptr, &pipelineLayout),
           "night pipeline layout");
    VkShaderModuleCreateInfo shader{
        VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    shader.codeSize = code.size();
    shader.pCode = reinterpret_cast<const uint32_t *>(code.data());
    VkComputePipelineCreateInfo ci{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.layout = pipelineLayout;
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.pName = "main";
    verify(vkCreateShaderModule(g_device, &shader, nullptr, &ci.stage.module),
           "night shader");
    auto status = vkCreateComputePipelines(g_device, VK_NULL_HANDLE, 1, &ci,
                                           nullptr, &pipeline);
    vkDestroyShaderModule(g_device, ci.stage.module, nullptr);
    verify(status, "night pipeline");
  }

  void record(VkCommandBuffer cmd, unsigned w, unsigned h) {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b, 0,
                         nullptr, 0, nullptr);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout,
                            0, 1, &set, 0, nullptr);
    vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);
  }

  ~NightFixture() {
    vkDestroyPipeline(g_device, pipeline, nullptr);
    vkDestroyPipelineLayout(g_device, pipelineLayout, nullptr);
    vkDestroyDescriptorPool(g_device, pool, nullptr);
    vkDestroyDescriptorSetLayout(g_device, layout, nullptr);
  }
};
