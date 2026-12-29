// Headless test using the same entry point, shaders and libprime_nrd as the
// mod.
#include "OrionInternal.h"
#include "PrimeAbi.h"
#include <fstream>
#include <random>
bool setLinuxNrdTuning(const prime::PrimeNrdTuning &, float, float);
prime::PrimeNrdTuning defaults{};
bool tuning = false;
std::string guides;
bool lodTest = false, lodOff = false, night = false;
bool recordLinuxNrd(VkCommandBuffer, unsigned, unsigned, bool);
void verify(VkResult r, const char *tag) {
  if (r != VK_SUCCESS)
    throw std::runtime_error(std::string(tag) + std::to_string(r));
}
std::atomic<unsigned> errors{};
VKAPI_ATTR VkBool32 VKAPI_CALL
report(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
       VkDebugUtilsMessageTypeFlagsEXT,
       const VkDebugUtilsMessengerCallbackDataEXT *data, void *) {
  if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
    ++errors;
  std::cerr << data->pMessage << '\n';
  // Stop invalid calls at the validation layer instead of submitting them to
  // the driver.
  return (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) ? VK_TRUE
                                                                    : VK_FALSE;
}

VkQueue work{};
VkCommandPool pool{};
void run(unsigned w, unsigned h);
void testHdr10();
#include "fsr4.inc"
int main(int argc, char **argv) try {
  tuning = argc == 2 && std::string(argv[1]) == "--tuning";
  const std::string testMode = argc == 2 ? argv[1] : "";
  const bool hdr = testMode == "--hdr";
  lodOff = testMode == "--lod-off" || testMode == "--night-off";
  missingAssets = testMode == "--fsr4-missing";
  fsrTest = missingAssets || testMode == "--fsr4";
  night = fsrTest || testMode == "--night" || testMode == "--night-off";
  lodTest = night || lodOff || testMode == "--lod";
  if (lodTest) {
    setenv("ORION_NRD_LOD", lodOff ? "0" : "1", 1);
    setenv("ORION_NRD_COVERAGE", "4", 1);
    unsetenv("ORION_NRD_VIEW");
  } else if (argc == 3 && std::string(argv[1]) == "--guides") {
    guides = argv[2];
    setenv("ORION_NRD_VIEW", guides == "checker" ? "coverage" : argv[2], 1);
    setenv("ORION_NRD_LOD", "1", 1);
    setenv("ORION_NRD_COVERAGE", "1", 1);
  } else if (argc > 1 && !tuning && !hdr)
    throw std::runtime_error("usage: nrd-test [--hdr | --tuning | --fsr4 | --fsr4-missing | --night | --night-off | --lod | --lod-off | "
                             "--guides coverage|residual|hit|motion|checker]");
  if (tuning) {
    std::ifstream packet("build/linux/nrd-tuning.bin", std::ios::binary);
    if (!packet.read(reinterpret_cast<char *>(&defaults), sizeof(defaults)) ||
        defaults.diffusePrepassBlurRadius != 24 ||
        defaults.maxAccumulatedFrameNum != 48)
      throw std::runtime_error("build the Java tuning fixture first");
  }
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "Orion NRD test";
  app.apiVersion = VK_API_VERSION_1_4;
  const char *layer = "VK_LAYER_KHRONOS_validation";
  const char *debug = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
  VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  VkValidationFeatureEnableEXT mode =
      VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
  VkValidationFeaturesEXT sync{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT};
  sync.enabledValidationFeatureCount = 1;
  sync.pEnabledValidationFeatures = &mode;
  ic.pNext = &sync;
  ic.pApplicationInfo = &app;
  ic.enabledLayerCount = ic.enabledExtensionCount = 1;
  ic.ppEnabledLayerNames = &layer;
  ic.ppEnabledExtensionNames = &debug;
  VkInstance instance{};
  verify(vkCreateInstance(&ic, nullptr, &instance), "instance");
  auto createLog = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
      vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
  auto destroyLog = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
      vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
  if (!createLog || !destroyLog)
    throw std::runtime_error("Missing debug utils");
  VkDebugUtilsMessengerCreateInfoEXT logInfo{
      VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
  logInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
  logInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                        VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
  logInfo.pfnUserCallback = report;
  VkDebugUtilsMessengerEXT messenger{};
  verify(createLog(instance, &logInfo, nullptr, &messenger), "debug log");

  uint32_t count = 0;
  verify(vkEnumeratePhysicalDevices(instance, &count, nullptr), "enumeration");
  std::vector<VkPhysicalDevice> devices(count);
  verify(vkEnumeratePhysicalDevices(instance, &count, devices.data()),
         "device list");
  VkPhysicalDevice gpu{};
  for (auto candidate : devices) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(candidate, &props);
    if (props.vendorID == 0x1002 &&
        props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
      std::cout << props.deviceName << std::endl;
      gpu = candidate;
      break;
    }
  }
  if (!gpu)
    throw std::runtime_error("No discrete AMD GPU");
  vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, nullptr);
  std::vector<VkQueueFamilyProperties> families(count);
  vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, families.data());
  uint32_t index = 0;
  const VkQueueFlags mask = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
  while (index < count && (families[index].queueFlags & mask) != mask)
    ++index;
  if (index == count)
    throw std::runtime_error("No graphics + compute queue");

  const float priority = 1;
  VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  queue.queueFamilyIndex = index;
  queue.queueCount = 1;
  queue.pQueuePriorities = &priority;
  g_physicalDevice = gpu;
  VkPhysicalDeviceFeatures features{};
  features.shaderStorageImageReadWithoutFormat =
      features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
  features.shaderStorageImageExtendedFormats = VK_TRUE;
  VkDeviceCreateInfo d{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR linear{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
  VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  const char *extensions[] = {"VK_KHR_compute_shader_derivatives", "VK_KHR_push_descriptor"};
  if (fsrTest) {
    features.shaderInt16 = v12.shaderFloat16 = v12.shaderInt8 = VK_TRUE;
    v13.shaderIntegerDotProduct = linear.computeDerivativeGroupLinear = VK_TRUE;
    d.pNext = &v12;
    v12.pNext = &v13;
    v13.pNext = &linear;
    d.enabledExtensionCount = std::size(extensions);
    d.ppEnabledExtensionNames = extensions;
  }
  d.pEnabledFeatures = &features;
  d.pQueueCreateInfos = &queue;
  d.queueCreateInfoCount = 1;
  verify(vkCreateDevice(gpu, &d, nullptr, &g_device), "device");
  vkGetDeviceQueue(g_device, index, 0, &work);
  VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pc.queueFamilyIndex = index;
  pc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  verify(vkCreateCommandPool(g_device, &pc, nullptr, &pool), "pool");
  if (hdr) testHdr10();
  else if (fsrTest) testFsr4Modes();
  else run(257, 145);
  if (guides.empty() && !lodTest && !hdr)
    run(960, 540);
  if (!tuning && guides.empty() && !lodTest && !hdr) {
    run(2560, 1408);
    run(960, 540);
  }
  destroyNRDResources();
  vkDestroyCommandPool(g_device, pool, nullptr);
  vkDestroyDevice(g_device, nullptr);
  destroyLog(instance, messenger, nullptr);
  vkDestroyInstance(instance, nullptr);
  std::cout << "Validation errors=" << errors << "\n";
  return errors ? 1 : 0;
} catch (const std::exception &e) {
  std::cerr << e.what() << "\n";
  destroyNRDResources();
  return 1;
}

struct Buffer {
  VkBuffer handle{};
  VkDeviceMemory memory{};
  uint8_t *data{};
  Buffer(size_t size, VkBufferUsageFlags usage) {
    VkBufferCreateInfo b{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    b.size = size;
    b.usage = usage;
    verify(vkCreateBuffer(g_device, &b, nullptr, &handle), "buffer");
    VkMemoryRequirements r{};
    vkGetBufferMemoryRequirements(g_device, handle, &r);
    VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    a.allocationSize = r.size;
    a.memoryTypeIndex =
        findMemoryType(g_physicalDevice, r.memoryTypeBits,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                           VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    verify(vkAllocateMemory(g_device, &a, nullptr, &memory), "host memory");
    verify(vkBindBufferMemory(g_device, handle, memory, 0), "bind");
    verify(vkMapMemory(g_device, memory, 0, r.size, 0,
                       reinterpret_cast<void **>(&data)),
           "map");
  }
  ~Buffer() {
    vkUnmapMemory(g_device, memory);
    vkDestroyBuffer(g_device, handle, nullptr);
    vkFreeMemory(g_device, memory, nullptr);
  }
};

#include "night.inc"
#include "hdr.inc"
void run(unsigned w, unsigned h) {
  ++g_frameTargetGeneration;
  constexpr VkImageSubresourceRange color{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0,
                                          1};
  constexpr auto rgba = VK_FORMAT_R16G16B16A16_SFLOAT;
  constexpr auto f = VK_FORMAT_R32_SFLOAT;
  const VkFormat formats[] = {
      rgba, f, rgba, rgba, rgba, rgba, rgba, VK_FORMAT_R16G16_SFLOAT, f, rgba};
  VkImageView *views[] = {&g_rtOutputView,
                          &g_dlssDepthView,
                          &g_rrNormalRoughnessView,
                          &g_rrDiffuseAlbedoView,
                          &g_rrSpecularAlbedoView,
                          &g_nrdDiffuseColorView,
                          &g_nrdSpecularColorView,
                          &g_motionView,
                          &g_rrSpecularHitDistanceView,
                          &g_hitOffsetView};
  VkImage images[std::size(views)]{};
  VkDeviceMemory memory[std::size(views)]{};
  for (unsigned i = 0; i < std::size(views); ++i) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = formats[i];
    ci.extent = {w, h, 1};
    ci.arrayLayers = ci.mipLevels = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    verify(vkCreateImage(g_device, &ci, nullptr, &images[i]), "image");
    VkMemoryRequirements r{};
    vkGetImageMemoryRequirements(g_device, images[i], &r);
    VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    a.memoryTypeIndex = findMemoryType(g_physicalDevice, r.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    a.allocationSize = r.size;
    verify(vkAllocateMemory(g_device, &a, nullptr, &memory[i]), "gpu memory");
    verify(vkBindImageMemory(g_device, images[i], memory[i], 0), "bind");
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = images[i];
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = formats[i];
    vi.subresourceRange = color;
    verify(vkCreateImageView(g_device, &vi, nullptr, views[i]), "view");
  }
  FsrOutput fsr;
  if (fsrTest) fsr.init(images);
  Buffer camera(sizeof(CameraUBO), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
  g_cameraUboBuffer = camera.handle;
  CameraUBO &cam = g_cameraUboHost;
  cam = {};
  for (int i = 0; i < 16; i += 5)
    cam.viewMatrix[i] = cam.viewInverse[i] = cam.prevViewInverse[i] = 1;
  cam.rtSampleParams[0] = guides == "checker" ? 0.5f : 1.f;
  cam.projectionMatrix[0] = float(h) / w;
  cam.projectionMatrix[5] = 1;
  cam.projectionMatrix[11] = -1;
  cam.projectionMatrix[14] = 0.05f;
  mat4Invert(cam.projectionMatrix, cam.projInverse);
  std::copy_n(cam.projInverse, 16, cam.prevProjInverse);
  std::copy_n(cam.projectionMatrix, 16, cam.prevViewProj);
  VkCommandBufferAllocateInfo ai{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = pool;
  ai.commandBufferCount = 1;
  VkCommandBuffer cmd{};
  verify(vkAllocateCommandBuffers(g_device, &ai, &cmd), "cmd");
  const size_t size = w * h * 8;
  Buffer src(size * (guides.empty() ? 4 : 5), VK_BUFFER_USAGE_TRANSFER_SRC_BIT),
      dst(fsrTest ? 8ull * g_dlssOutputWidth * g_dlssOutputHeight : night ? 2 * size : size, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  NightFixture fixture;
  if (night)
    fixture.init();
  VkBufferImageCopy copy{};
  copy.imageExtent = {w, h, 1};
  copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  std::mt19937 rng(42);
  VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
  qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
  qi.queryCount = 2;
  VkQueryPool timing{};
  verify(vkCreateQueryPool(g_device, &qi, nullptr, &timing), "query pool");
  VkPhysicalDeviceProperties properties{};
  vkGetPhysicalDeviceProperties(g_physicalDevice, &properties);
  std::vector<double> samples;
  const unsigned frames = missingAssets ? 1 : fsrTest ? 16 : guides.empty() ? 32 : 3;
  auto previous = std::chrono::steady_clock::now();
  double maxHostMs = 0;
  for (unsigned k = 0; k < frames; k++) {
    cam.historyValid = k != 0 && k != 7;
    cam.frameCount = k;
    if (fsrTest) {
      cam.cloudLightParams[0] = (int(k % 4) - 1.5f) * .25f;
      cam.cloudLightParams[1] = (int(k % 3) - 1.f) * .25f;
    }
    std::memcpy(camera.data, &cam, sizeof(cam));
    auto input = reinterpret_cast<_Float16 *>(src.data);
    for (unsigned i = 0; i < w * h; i++) {
      const unsigned x = i % w;
      const float noise = guides.empty() ? ((rng() & 1) ? 0.5f : 1.5f)
                                         : (x == 21 ? 1024.f : 1.f);
      const bool bypass = i % w < 16;
      for (unsigned j = 0; j < 4; j++) {
        input[4 * i + j] = static_cast<_Float16>(j == 3 ? 1.f : noise);
        input[4 * (i + w * h) + j] =
            static_cast<_Float16>(j == 3 ? float(!bypass) : noise * .75f);
        input[4 * (i + 2 * w * h) + j] =
            static_cast<_Float16>(j == 3 ? float(!bypass) : noise * .25f);
      }
      auto offset = input + 4 * (i + 3 * w * h);
      std::fill_n(offset, 4, 0);
      if (lodTest && !bypass) {
        // Independent diffuse noise plus a constant detail layer. The unused
        // specular RGB is intentionally bright to catch a leaking channel.
        for (unsigned ch = 0; ch < 3; ++ch) {
          input[4 * i + ch] = static_cast<_Float16>(noise * .75f + .25f);
          if (night) {
            input[4 * (i + w * h) + ch] = static_cast<_Float16>(noise * .25f);
            // A pulsing window detail must be restored from this frame.
            if ((x + k) % 7 == 0)
              input[4 * i + ch] += static_cast<_Float16>(2);
          }
          input[4 * (i + 2 * w * h) + ch] = static_cast<_Float16>(8);
        }
        input[4 * (i + w * h) + 3] = static_cast<_Float16>(2);
        input[4 * (i + 2 * w * h) + 3] = 0;
      }
      if (!guides.empty()) {
        if (x == 24 || x == 25) {
          input[4 * (i + w * h) + 3] =
              static_cast<_Float16>(guides == "checker" ? 3 : 2);
          if (x == 24)
            input[4 * (i + 2 * w * h) + 3] = 0;
        }
        reinterpret_cast<float *>(src.data + 4 * size)[i] = x == 22
                                                                ? .05f / 1024
                                                            : x == 23 ? 0.f
                                                                      : .01f;
        if (x == 1)
          input[4 * (i + w * h) + 3] = static_cast<_Float16>(.25f);
        if (x == 16)
          input[4 * (i + w * h) + 3] = static_cast<_Float16>(.53125f); // 1 m
        if (x == 17 || x == 18 || x == 19) {
          offset[2] = static_cast<_Float16>(x == 19 ? 6.f : -.5f);
          offset[3] = static_cast<_Float16>(
              x == 18 ? 2.f : 1.f); // sun alias vs genuine motion
        }
        if (x == 20)
          for (int ch = 0; ch < 3; ++ch)
            input[4 * i + ch] = static_cast<_Float16>(2.f);
      }
    }
    verify(vkResetCommandBuffer(cmd, 0), "reset");
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    verify(vkBeginCommandBuffer(cmd, &begin), "begin");
    for (unsigned i = 0; i < std::size(views); i++) {
      VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      b.image = images[i];
      b.subresourceRange = color;
      b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &b);
      if (i == 0 || i == 5 || i == 6 || i == 9 || (i == 1 && !guides.empty())) {
        copy.bufferOffset = i == 1   ? 4 * size
                            : i == 9 ? 3 * size
                            : i      ? (i - 4) * size
                                     : 0;
        vkCmdCopyBufferToImage(cmd, src.handle, images[i],
                               VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
      } else {
        VkClearColorValue c{{1, 1, 1, 1}};
        if (i == 1)
          c.float32[0] = .01f;
        if (i == 2)
          c = {{0, 0, 1, .7f}};
        if (i == 4)
          c = {{.04f, .04f, .04f, 1}};
        if (i == 7)
          c = {{0, 0, 0, 0}};
        if (i == 8)
          c.float32[0] = 2.f;
        vkCmdClearColorImage(cmd, images[i], VK_IMAGE_LAYOUT_GENERAL, &c, 1,
                             &color);
      }
    }
    if (night)
      fixture.record(cmd, w, h);
    vkCmdResetQueryPool(cmd, timing, 0, 2);
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timing, 0);
    float strength = 1;
    if (tuning) {
      auto t = defaults;
      if (k == 2)
        strength = .25f;
      if (k == 3)
        strength = .5f;
      if (k == 4)
        strength = 0;
      if (k == 12) {
        t.enableAntiFirefly = 0;
        t.maxAccumulatedFrameNum = 24;
      }
      if (!setLinuxNrdTuning(t, strength, k == 14 ? 512.f : 1024.f))
        throw std::runtime_error("valid tuning rejected");
    }
    bool enabled = k != 10 && strength > 0;
    bool applied = recordLinuxNrd(cmd, w, h, k != 10);
    if (fsrTest) fsr.dispatch(cmd, applied, k);
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timing, 1);
    if (applied != enabled || errors)
      throw std::runtime_error("NRD dispatch failed");
    VkMemoryBarrier end{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    end.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    end.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &end, 0, nullptr,
                         0, nullptr);
    copy.bufferOffset = 0;
    if (fsrTest) copy.imageExtent = {g_dlssOutputWidth, g_dlssOutputHeight, 1};
    vkCmdCopyImageToBuffer(cmd, fsrTest ? g_dlssOutputImage : images[0], VK_IMAGE_LAYOUT_GENERAL, dst.handle,
                           1, &copy);
    copy.imageExtent = {w, h, 1};
    if (night && !fsrTest) {
      copy.bufferOffset = size;
      vkCmdCopyImageToBuffer(cmd, images[5], VK_IMAGE_LAYOUT_GENERAL, dst.handle,
                             1, &copy);
    }
    end.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    end.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &end, 0, nullptr, 0,
                         nullptr);
    verify(vkEndCommandBuffer(cmd), "end");
    if (errors)
      throw std::runtime_error("validation failed");
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    verify(vkQueueSubmit(work, 1, &submit, VK_NULL_HANDLE), "submit");
    verify(vkQueueWaitIdle(work), "idle");
    uint64_t stamps[2]{};
    verify(vkGetQueryPoolResults(
               g_device, timing, 0, 2, sizeof(stamps), stamps, sizeof(uint64_t),
               VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
           "GPU timestamp");
    if (k >= 16)
      samples.push_back((stamps[1] - stamps[0]) *
                        properties.limits.timestampPeriod / 1e6);
    auto result = reinterpret_cast<_Float16 *>(dst.data);
    if (fsrTest) {
      if (!missingAssets) fsr.check(result, k);
      continue;
    }
    if (!guides.empty()) {
      auto expect = [&](unsigned x, float r, float g, float b) {
        for (unsigned y = 0; y < h; ++y) {
          const auto *px = result + 4 * (x + y * w);
          if (!(std::abs(px[0] - r) < .002f && std::abs(px[1] - g) < .002f &&
                std::abs(px[2] - b) < .002f))
            throw std::runtime_error("wrong " + guides + " at column " +
                                     std::to_string(x));
        }
      };
      if (guides == "coverage") {
        expect(0, 1, .28f, 0);
        expect(1, 0, 1, 1);
        expect(24, .6f, 1, 0);
        expect(25, 0, 1, 1);
        expect(22, .02f, .12f, 1);
        expect(23, .02f, .12f, 1);
        expect(16, .02f, 1, .06f);
        if (k)
          expect(19, 1, 0, 1);
      } else if (guides == "checker") {
        for (unsigned y = 0; y < h; ++y) {
          auto px = result + 4 * (24 + y * w);
          bool fresh = ((24 + y + k) & 1u) == 0;
          if (!(std::abs(px[0] - (fresh ? .6f : 0.f)) < .002f &&
                px[2] == (fresh ? 0.f : 1.f)))
            throw std::runtime_error("wrong checkerboard history gate");
        }
      } else if (guides == "residual") {
        expect(24, .25f, .25f, .25f);
        expect(20, .5f, .5f, .5f);
        expect(16, 0, 0, 0);
      } else if (guides == "hit") {
        expect(16, 1.f / 3.5f, 1.f - 1.f / 3.5f, 0);
        expect(17, 0, 0, 1);
      } else if (guides == "motion") {
        expect(17, k ? .5f : 0, k ? 1 : 0, 0);
        expect(18, 0, 0, 0);
        expect(19, 0, 0, 0);
      } else
        throw std::runtime_error("unknown guide");
      continue;
    }
    double sum = 0, sq = 0;
    int n = 0;
    for (unsigned i = 0; i < w * h; i++)
      for (int j = 0; j < 3; j++) {
        float v = result[4 * i + j];
        if (!std::isfinite(v))
          throw std::runtime_error("nonfinite");
        if (i % w < 16 || !enabled || lodOff) {
          if (v != input[4 * i + j])
            throw std::runtime_error("bypass changed");
        }
        if (night && i % w >= 16) {
          const auto *signal = result + 4 * (w * h + i);
          if (signal[3] != 3.f || signal[j] != 3.f * input[4 * (i + w * h) + j])
            throw std::runtime_error("night cache diffuse split mismatch");
          if ((i % w + k) % 7 == 0)
            v -= 2.f;
        }
        if (i % w >= 32) {
          sum += v;
          sq += (v - 1) * (v - 1);
          n++;
        }
      }
    double rmse = std::sqrt(sq / n);
    auto now = std::chrono::steady_clock::now();
    double elapsed =
        std::chrono::duration<double, std::milli>(now - previous).count();
    previous = now;
    if (k >= 16)
      maxHostMs = std::max(maxHostMs, elapsed);
    if (tuning && (k == 2 || k == 3) &&
        std::abs(rmse - .5 * (1 - strength)) > .04)
      throw std::runtime_error("strength blend mismatch");
    if ((tuning && k >= 2 && k <= 5) || k == 0 || k == 6 || k == 7 || k == 10 ||
        k == frames - 1)
      std::cout << w << "x" << h << " frame=" << k << " mean=" << sum / n
                << " strength=" << (enabled ? strength : 0.f)
                << " host_ms=" << elapsed << " RMSE=" << rmse
                << " bypass=exact\n";
    if (lodTest && enabled && k == frames - 1 &&
        (std::abs(sum / n - 1) > .03 || (!lodOff && rmse > .08)))
      throw std::runtime_error("LOD residual or denoising error");
    if (enabled && (k == 6 || k == frames - 1) && rmse >= .4)
      throw std::runtime_error("insufficient denoising");
  }
  if (fsrTest) {
    std::cout << (missingAssets ? "FSR4 fallback verified" : "FSR4 + NRD verified") << std::endl;
  } else if (guides.empty()) {
    std::sort(samples.begin(), samples.end());
    std::cout << w << "x" << h << " GPU ms, 16 steady frames median="
              << (samples[7] + samples[8]) / 2 << " max=" << samples.back()
              << " host_max_ms=" << maxHostMs << "\n";
  } else
    std::cout << "guide verified: " << guides << "\n";
  vkDestroyQueryPool(g_device, timing, nullptr);
  // Retain the denoiser across resize, exactly as in Frame.cpp.
  vkFreeCommandBuffers(g_device, pool, 1, &cmd);
  for (int i = 0; i < std::size(views); i++) {
    vkDestroyImageView(g_device, *views[i], nullptr);
    vkDestroyImage(g_device, images[i], nullptr);
    vkFreeMemory(g_device, memory[i], nullptr);
  }
}
