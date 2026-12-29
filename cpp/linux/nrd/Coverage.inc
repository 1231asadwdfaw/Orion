// Included inside NrdPass.cpp's private namespace. A single optional sample
// can be in flight. The host never blocks the render thread for diagnostics.
struct Coverage {
  static constexpr unsigned binCount = 11; // PRIME_BIN_COUNT in nrd_prepare.comp
  static constexpr VkDeviceSize bytes = binCount * sizeof(uint32_t);
  VkBuffer counters{}, readback{};
  VkDeviceMemory deviceMemory{}, hostMemory{};
  VkEvent ready{};
  void *mapped{};
  unsigned cameraFrame{}, width{}, height{}, interval{};
  bool pending{};

  void init(unsigned w, unsigned h) {
    const char *value = std::getenv("ORION_NRD_COVERAGE");
    if (!value || !*value)
      return;
    char *end{};
    long period = std::strtol(value, &end, 10);
    if (*end || period < 1 || period > 1000000)
      return;
    interval = unsigned(period);
    width = w;
    height = h;
    VkBufferCreateInfo b{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    b.size = bytes;
    b.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT |
              VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    vkOk(vkCreateBuffer(g_device, &b, nullptr, &counters), "coverage counters");
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(g_device, counters, &req);
    deviceMemory = allocate(req);
    vkOk(vkBindBufferMemory(g_device, counters, deviceMemory, 0),
         "bind counters");
    b.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    vkOk(vkCreateBuffer(g_device, &b, nullptr, &readback), "coverage readback");
    vkGetBufferMemoryRequirements(g_device, readback, &req);
    hostMemory = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    vkOk(vkBindBufferMemory(g_device, readback, hostMemory, 0),
         "bind readback");
    vkOk(vkMapMemory(g_device, hostMemory, 0, bytes, 0, &mapped),
         "map coverage");
    VkEventCreateInfo e{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    vkOk(vkCreateEvent(g_device, &e, nullptr, &ready), "coverage event");
  }

  void poll() {
    if (!pending || vkGetEventStatus(g_device, ready) != VK_EVENT_SET)
      return;
    uint32_t n[binCount];
    std::memcpy(n, mapped, bytes);
    std::fprintf(
        stderr,
        "[NRD-COVERAGE] cameraFrame=%u width=%u height=%u split=%u skyRange=%u "
        "unsplit=%u badGuide=%u diffuseHit=%u moving=%u residual10=%u "
        "softLimit=%u lod=%u lodSplit=%u lodNightCache=%u\n",
        cameraFrame, width, height, n[0], n[1], n[2], n[3], n[4], n[5], n[6],
        n[7], n[8], n[9], n[10]);
    pending = false;
  }

  bool begin(VkCommandBuffer cmd, unsigned frame, unsigned camera) {
    if (!interval)
      return false;
    poll();
    if (pending || frame % interval)
      return false;
    vkOk(vkResetEvent(g_device, ready), "reset coverage");
    cameraFrame = camera;
    vkCmdFillBuffer(cmd, counters, 0, bytes, 0);
    sync(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
         VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    return true;
  }

  void finish(VkCommandBuffer cmd) {
    sync(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
         VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferCopy region{0, 0, bytes};
    vkCmdCopyBuffer(cmd, counters, readback, 1, &region);
    sync(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
         VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
    vkCmdSetEvent(cmd, ready, VK_PIPELINE_STAGE_TRANSFER_BIT);
    pending = true;
  }

  ~Coverage() {
    poll();
    if (mapped)
      vkUnmapMemory(g_device, hostMemory);
    vkDestroyEvent(g_device, ready, nullptr);
    vkDestroyBuffer(g_device, counters, nullptr);
    vkDestroyBuffer(g_device, readback, nullptr);
    vkFreeMemory(g_device, hostMemory, nullptr);
    vkFreeMemory(g_device, deviceMemory, nullptr);
  }
};

float debugView() {
  const char *name = std::getenv("ORION_NRD_VIEW");
  if (!name)
    return 0;
  if (!std::strcmp(name, "coverage"))
    return 1;
  if (!std::strcmp(name, "residual"))
    return 2;
  if (!std::strcmp(name, "hit"))
    return 3;
  if (!std::strcmp(name, "motion"))
    return 4;
  return 0;
}
