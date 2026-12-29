// Orion Linux adapter for RTest's REBLUR_DIFFUSE_SPECULAR bridge.
// The SDK owns CPU dispatch metadata only. Orion owns every Vulkan object.
#include "OrionInternal.h"
#include "PrimeAbi.h"
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

namespace {
using namespace prime;
struct Options {
  std::optional<PrimeNrdTuning> tuning;
  float strength = 1.f;
  float range = NRD_FULLSCREEN_DENOISING_RANGE;
  bool operator==(const Options &) const = default;
};
std::mutex optionsMutex;
Options requested;
Options snapshot() {
  std::lock_guard lock(optionsMutex);
  return requested;
}

constexpr auto compute = VK_SHADER_STAGE_COMPUTE_BIT;
constexpr auto storage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
constexpr auto sampled = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
constexpr auto uniform = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
constexpr auto dynamicUniform = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
constexpr auto point = VK_PIPELINE_BIND_POINT_COMPUTE;
constexpr VkImageSubresourceRange color{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
constexpr unsigned maxPasses = 64;
void require(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}
void vkOk(VkResult result, const char *message) {
  if (result != VK_SUCCESS)
    throw std::runtime_error(std::string(message) +
                             " VkResult=" + std::to_string(result));
}
template <class T> const T *ptr(uint64_t address) {
  require(address != 0, "missing bridge data");
  return reinterpret_cast<const T *>(address);
}
struct Bridge {
  void *lib{};
  PrimeNrdContext *context{};
  PrimeNrdDescription info{};
  int32_t (*tune)(PrimeNrdContext *, const PrimeNrdTuning *){};
  int32_t (*settings)(PrimeNrdContext *, const PrimeNrdFrameSettings *){};
  int32_t (*dispatches)(PrimeNrdContext *, PrimeNrdDispatchList *){};
  void (*destroy)(PrimeNrdContext *){};
  template <typename T> T symbol(const char *name) {
    auto f = reinterpret_cast<T>(dlsym(lib, name));
    require(f != nullptr, name);
    return f;
  }
  void open(unsigned w, unsigned h) {
    lib = dlopen(ResolveRTXRuntimePath("libprime_nrd.so").c_str(),
                 RTLD_NOW | RTLD_LOCAL);
    if (!lib)
      throw std::runtime_error(dlerror());
    require(symbol<uint32_t (*)()>("primeNrdGetAbiVersion")() == 8,
            "need RTest NRD ABI 8");
    auto create =
        symbol<int32_t (*)(const PrimeNrdCreateDesc *, PrimeNrdContext **)>(
            "primeNrdCreate");
    auto desc =
        symbol<int32_t (*)(const PrimeNrdContext *, PrimeNrdDescription *)>(
            "primeNrdGetDescription");
    tune = symbol<decltype(tune)>("primeNrdSetDenoiserSettings");
    settings = symbol<decltype(settings)>("primeNrdSetFrameSettings");
    dispatches = symbol<decltype(dispatches)>("primeNrdGetDispatches");
    destroy = symbol<decltype(destroy)>("primeNrdDestroy");
    PrimeNrdCreateDesc cfg{w, h, 0};
    require(!create(&cfg, &context) && context && !desc(context, &info),
            "NRD creation");
    // Same contract as RTest NrdDenoiser.validateNativeContract.
    require(info.abiVersion == 8 && info.nrdVersion == 0x04110003 &&
                info.samplersNum == 2 &&
                ptr<uint32_t>(info.samplersAddress)[0] == 0 &&
                ptr<uint32_t>(info.samplersAddress)[1] == 1 &&
                info.samplerOffset == 0 && info.textureOffset == 20 &&
                info.storageTextureOffset == 3 &&
                info.constantBufferOffset == 2 &&
                !info.samplersBaseRegisterIndex &&
                !info.resourcesBaseRegisterIndex &&
                !info.constantBufferRegisterIndex &&
                info.constantBufferAndSamplersSpaceIndex == 1 &&
                info.resourcesSpaceIndex == 0 &&
                !std::strncmp(info.shaderEntryPoint, "main", 5) &&
                info.constantBufferMaxDataSize &&
                info.constantBufferMaxDataSize <= 65536 &&
                info.pipelinesNum == 14 && info.permanentPoolSize == 13 &&
                info.transientPoolSize == 8,
            "unexpected RTest NRD description");
  }
  ~Bridge() {
    if (context)
      destroy(context);
    if (lib)
      dlclose(lib);
  }
};
// Only formats returned by RT's 4.17.3 diffuse/specular profile.
VkFormat format(unsigned id) {
  switch (id) {
  case 0:
    return VK_FORMAT_R8_UNORM;
  case 4:
    return VK_FORMAT_R8G8_UNORM;
  case 15:
    return VK_FORMAT_R16_UINT;
  case 17:
    return VK_FORMAT_R16_SFLOAT;
  case 27:
    return VK_FORMAT_R16G16B16A16_SFLOAT;
  case 28:
    return VK_FORMAT_R32_UINT;
  case 30:
    return VK_FORMAT_R32_SFLOAT;
  case 40:
    return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
  default:
    throw std::runtime_error("unknown NRD image format");
  }
}
VkDeviceMemory allocate(const VkMemoryRequirements &req,
                        VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
  VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  a.allocationSize = req.size;
  VkPhysicalDeviceMemoryProperties mem{};
  vkGetPhysicalDeviceMemoryProperties(g_physicalDevice, &mem);
  for (unsigned i = 0; i < mem.memoryTypeCount; ++i) {
    if ((req.memoryTypeBits & (1u << i)) &&
        (mem.memoryTypes[i].propertyFlags & flags) == flags) {
      a.memoryTypeIndex = i;
      VkDeviceMemory result{};
      vkOk(vkAllocateMemory(g_device, &a, nullptr, &result),
           "allocate NRD memory");
      return result;
    }
  }
  throw std::runtime_error("no compatible NRD memory");
}
using Binding = VkDescriptorSetLayoutBinding;
Binding binding(unsigned slot, VkDescriptorType type,
                const VkSampler *sampler = nullptr) {
  return {slot, type, 1, compute, sampler};
}
VkDescriptorSetLayout layout(const std::vector<Binding> &bindings) {
  VkDescriptorSetLayoutCreateInfo info{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  info.bindingCount = bindings.size();
  info.pBindings = bindings.data();
  VkDescriptorSetLayout result{};
  vkOk(vkCreateDescriptorSetLayout(g_device, &info, nullptr, &result),
       "NRD layout");
  return result;
}
VkDescriptorSet allocSet(VkDescriptorPool pool, VkDescriptorSetLayout l) {
  VkDescriptorSetAllocateInfo a{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  a.descriptorPool = pool;
  a.descriptorSetCount = 1;
  a.pSetLayouts = &l;
  VkDescriptorSet set{};
  vkOk(vkAllocateDescriptorSets(g_device, &a, &set), "NRD descriptor pool");
  return set;
}
void bufferBinding(VkDescriptorSet set, Binding b, VkBuffer buffer,
                   VkDeviceSize size) {
  VkDescriptorBufferInfo info{buffer, 0, size};
  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = set;
  write.dstBinding = b.binding;
  write.descriptorCount = 1;
  write.descriptorType = b.descriptorType;
  write.pBufferInfo = &info;
  vkUpdateDescriptorSets(g_device, 1, &write, 0, nullptr);
}
struct Pass {
  VkDescriptorSetLayout resources{};
  VkPipelineLayout pipelineLayout{};
  VkPipeline pipeline{};
  std::vector<Binding> bindings;
  // Dispatches ping-pong between fixed pool views. Never update a set
  // referenced by pending command buffers, even on history restart.
  std::map<std::vector<VkImageView>, VkDescriptorSet> sets;
  void create(const uint32_t *spv, size_t bytes,
              VkDescriptorSetLayout constants = {}) {
    require(bytes >= 20 && bytes % 4 == 0 && spv[0] == 0x07230203,
            "invalid NRD SPIR-V");
    resources = layout(bindings);
    VkDescriptorSetLayout layouts[] = {resources, constants};
    VkPushConstantRange push{compute, 0, 16};
    VkPipelineLayoutCreateInfo l{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    l.pSetLayouts = layouts;
    l.setLayoutCount = constants ? 2 : 1;
    if (!constants) {
      l.pPushConstantRanges = &push;
      l.pushConstantRangeCount = 1;
    }
    vkOk(vkCreatePipelineLayout(g_device, &l, nullptr, &pipelineLayout),
         "NRD pipeline layout");
    VkShaderModuleCreateInfo m{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    m.pCode = spv;
    m.codeSize = bytes;
    VkShaderModule mod{};
    vkOk(vkCreateShaderModule(g_device, &m, nullptr, &mod), "NRD shader");
    VkComputePipelineCreateInfo ci{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = compute;
    ci.stage.module = mod;
    ci.stage.pName = "main";
    ci.layout = pipelineLayout;
    VkResult result = vkCreateComputePipelines(g_device, VK_NULL_HANDLE, 1, &ci,
                                               nullptr, &pipeline);
    vkDestroyShaderModule(g_device, mod, nullptr);
    vkOk(result, "NRD pipeline");
  }
  VkDescriptorSet descriptors(VkDescriptorPool pool,
                              const std::vector<VkImageView> &views, VkBuffer counters = {}) {
    require(views.size() == bindings.size(), "NRD descriptor count");
    auto it = sets.find(views);
    if (it != sets.end())
      return it->second;
    auto set = allocSet(pool, resources);
    for (unsigned i = 0; i < bindings.size(); i++) {
      const auto b = bindings[i];
      if (b.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
        require(counters, "missing NRD counters");
        bufferBinding(set, b, counters, VK_WHOLE_SIZE);
        continue;
      }
      if (b.descriptorType == uniform) {
        require(g_cameraUboBuffer, "missing camera");
        bufferBinding(set, b, g_cameraUboBuffer, sizeof(CameraUBO));
        continue;
      }
      require(views[i], "missing NRD input");
      VkDescriptorImageInfo info{VK_NULL_HANDLE, views[i],
                                 VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      write.dstSet = set;
      write.dstBinding = b.binding;
      write.descriptorCount = 1;
      write.descriptorType = b.descriptorType;
      write.pImageInfo = &info;
      vkUpdateDescriptorSets(g_device, 1, &write, 0, nullptr);
    }
    sets.emplace(views, set);
    return set;
  }
  void release() {
    vkDestroyPipeline(g_device, pipeline, nullptr);
    vkDestroyPipelineLayout(g_device, pipelineLayout, nullptr);
    vkDestroyDescriptorSetLayout(g_device, resources, nullptr);
  }
};
void sync(VkCommandBuffer cmd, VkPipelineStageFlags src,
          VkPipelineStageFlags dst, VkAccessFlags from, VkAccessFlags to) {
  VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  b.srcAccessMask = from;
  b.dstAccessMask = to;
  vkCmdPipelineBarrier(cmd, src, dst, 0, 1, &b, 0, nullptr, 0, nullptr);
}
#include "Coverage.inc"
struct Nrd {
  Coverage coverage;
  const float view = debugView();
  const bool filterLod = [] {
    const char *v = std::getenv("ORION_NRD_LOD");
    return !v || std::strcmp(v, "0") != 0;
  }();
  unsigned width{}, height{}, stride{}, frame{};
  Bridge api;
  Options applied;
  unsigned historyFrame{};
  bool skipped{};
  struct Texture {
    VkImage image{};
    VkDeviceMemory memory{};
    VkImageView view{};
  };
  std::vector<Texture> textures;
  std::vector<VkImageMemoryBarrier> transitions;
  VkImageView signal[20]{};
  std::vector<VkImageView> permanent, transient;
  VkSampler samplers[2]{};
  VkBuffer buffer{};
  VkDeviceMemory bufferMemory{};
  VkDescriptorPool pool{};
  VkDescriptorSetLayout constants{};
  VkDescriptorSet constantSet{}, prepareSet{}, compositeSet{};
  Pass prepare, composite;
  std::vector<Pass> passes;
  std::vector<uint8_t> staging;
  std::chrono::steady_clock::time_point last{};
  uint32_t lastCameraFrame{};
  std::array<VkImageView, 10> external{};
  VkBuffer camera{};
  uint64_t targetGeneration{};
  static std::array<VkImageView, 10> inputs() {
    return {g_rtOutputView,
            g_dlssDepthView,
            g_rrNormalRoughnessView,
            g_rrDiffuseAlbedoView,
            g_rrSpecularAlbedoView,
            g_nrdDiffuseColorView,
            g_nrdSpecularColorView,
            g_motionView,
            g_rrSpecularHitDistanceView, g_hitOffsetView};
  }
  ~Nrd() {
    vkDestroyDescriptorPool(g_device, pool, nullptr);
    for (auto &p : passes)
      p.release();
    prepare.release();
    composite.release();
    vkDestroyDescriptorSetLayout(g_device, constants, nullptr);
    for (auto s : samplers)
      vkDestroySampler(g_device, s, nullptr);
    vkDestroyBuffer(g_device, buffer, nullptr);
    vkFreeMemory(g_device, bufferMemory, nullptr);
    for (auto &t : textures) {
      vkDestroyImageView(g_device, t.view, nullptr);
      vkDestroyImage(g_device, t.image, nullptr);
      vkFreeMemory(g_device, t.memory, nullptr);
    }
  }
  VkImageView image(unsigned id, unsigned factor = 1) {
    require(factor > 0, "NRD downsample factor");
    auto &t = textures.emplace_back();
    VkImageCreateInfo i{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    i.imageType = VK_IMAGE_TYPE_2D;
    i.format = format(id);
    i.extent = {(width + factor - 1) / factor, (height + factor - 1) / factor,
                1};
    i.mipLevels = i.arrayLayers = 1;
    i.samples = VK_SAMPLE_COUNT_1_BIT;
    i.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    vkOk(vkCreateImage(g_device, &i, nullptr, &t.image), "NRD pool image");
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(g_device, t.image, &req);
    t.memory = allocate(req);
    vkOk(vkBindImageMemory(g_device, t.image, t.memory, 0), "bind NRD image");
    VkImageViewCreateInfo v{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    v.image = t.image;
    v.format = i.format;
    v.viewType = VK_IMAGE_VIEW_TYPE_2D;
    v.subresourceRange = color;
    vkOk(vkCreateImageView(g_device, &v, nullptr, &t.view), "NRD pool view");
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = t.image;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.subresourceRange = color;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    transitions.push_back(b);
    return t.view;
  }
  void init(unsigned w, unsigned h) {
    width = w;
    height = h;
    camera = g_cameraUboBuffer;
    targetGeneration = g_frameTargetGeneration;
    external = inputs();
    require(w && h && w <= 65535 && h <= 65535, "NRD extent");
    api.open(w, h);
    coverage.init(w, h);
    const auto &d = api.info;
    VkDescriptorPoolSize sizes[] = {{storage, 1024},
                                    {sampled, 1024},
                                    {uniform, 1},
                                    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
                                    {dynamicUniform, 1},
                                    {VK_DESCRIPTOR_TYPE_SAMPLER, 2}};
    VkDescriptorPoolCreateInfo pi{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = 128;
    pi.poolSizeCount = std::size(sizes);
    pi.pPoolSizes = sizes;
    vkOk(vkCreateDescriptorPool(g_device, &pi, nullptr, &pool),
         "NRD descriptors");
    for (unsigned i = 0; i < 2; i++) {
      VkSamplerCreateInfo s{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      s.magFilter = s.minFilter = i ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
      s.addressModeU = s.addressModeV = s.addressModeW =
          VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      vkOk(vkCreateSampler(g_device, &s, nullptr, &samplers[i]), "NRD sampler");
    }
    constants = layout({binding(0, VK_DESCRIPTOR_TYPE_SAMPLER, &samplers[0]),
                        binding(1, VK_DESCRIPTOR_TYPE_SAMPLER, &samplers[1]),
                        binding(2, dynamicUniform)});
    constantSet = allocSet(pool, constants);
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(g_physicalDevice, &props);
    unsigned align =
        std::max<VkDeviceSize>(4, props.limits.minUniformBufferOffsetAlignment);
    stride = (d.constantBufferMaxDataSize + align - 1) / align * align;
    staging.resize(stride * maxPasses);
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = staging.size();
    bi.usage =
        VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    vkOk(vkCreateBuffer(g_device, &bi, nullptr, &buffer), "NRD constants");
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(g_device, buffer, &req);
    bufferMemory = allocate(req);
    vkOk(vkBindBufferMemory(g_device, buffer, bufferMemory, 0),
         "bind NRD constants");
    bufferBinding(constantSet, binding(2, dynamicUniform), buffer,
                  d.constantBufferMaxDataSize);
    auto makePool = [&](auto &dst, uint64_t address, unsigned count) {
      auto data = ptr<PrimeNrdTextureInfo>(address);
      for (unsigned i = 0; i < count; i++)
        dst.push_back(image(data[i].format, data[i].downsampleFactor));
    };
    makePool(permanent, d.permanentPoolAddress, d.permanentPoolSize);
    makePool(transient, d.transientPoolAddress, d.transientPoolSize);
    for (unsigned i : {0, 6, 7, 18, 19})
      signal[i] = image(27);
    signal[1] = image(40);
    signal[2] = image(30);
    passes.resize(d.pipelinesNum);
    for (unsigned i = 0; i < d.pipelinesNum; i++) {
      const auto &desc = ptr<PrimeNrdPipelineInfo>(d.pipelinesAddress)[i];
      Pass &pass = passes[i];
      unsigned tex = d.textureOffset, uav = d.storageTextureOffset;
      for (unsigned r = 0; r < desc.rangesNum; r++) {
        auto range = ptr<PrimeNrdPipelineRangeInfo>(desc.rangesAddress)[r];
        require(range.descriptorType < 2, "NRD range type");
        for (unsigned j = 0; j < range.descriptorsNum; j++)
          pass.bindings.push_back(range.descriptorType
                                      ? binding(uav++, storage)
                                      : binding(tex++, sampled));
      }
      pass.create(ptr<uint32_t>(desc.spirvAddress), desc.spirvSize, constants);
    }
    auto app = [&](Pass &pass, const char *path,
                   std::vector<VkImageView> views) {
      auto spv = loadSpv(path);
      for (unsigned i = 0; i < views.size(); i++)
        pass.bindings.push_back(
            binding(i, (&pass == &prepare && i == 5) ? uniform : storage));
      if (&pass == &prepare && coverage.interval) {
        pass.bindings.push_back(binding(views.size(), VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
        views.push_back(VK_NULL_HANDLE);
      }
      pass.create(reinterpret_cast<const uint32_t *>(spv.data()), spv.size());
      return pass.descriptors(pool, views, coverage.counters);
    };
    prepareSet =
        app(prepare, coverage.interval ? "shaders/prime_coverage.comp.spv"
                                       : "shaders/prime_prepare.comp.spv",
            {external[0], external[1], external[2], external[3], external[4],
             VK_NULL_HANDLE, signal[2], signal[1], signal[6], signal[7],
             external[5], external[6], external[7], signal[0], external[8], external[9]});
    compositeSet = app(composite, "shaders/nrd_composite.comp.spv",
                       {external[0], signal[2], signal[6], signal[18],
                        signal[7], signal[19], external[3], external[4], external[2]});
  }
  void record(VkCommandBuffer cmd, const Options &options) {
    const bool retune = applied.tuning != options.tuning;
    const bool resetFilter = retune || applied.range != options.range;
    if (retune && options.tuning)
      require(!api.tune(api.context, &*options.tuning), "REBLUR tuning");
    auto now = std::chrono::steady_clock::now();
    float elapsed =
        std::chrono::duration<float, std::milli>(now - last).count();
    const auto &cam = g_cameraUboHost;
    bool reset = !frame || skipped || resetFilter || !cam.historyValid ||
                 cam.frameCount != lastCameraFrame + 1u || elapsed > 500;
    PrimeNrdFrameSettings cfg{};
    // Orion already uses clip +Y for row zero. Use camera-relative view
    // matrices as in RTest to avoid subtracting large world coordinates in NRD.
    std::copy_n(cam.projectionMatrix, 16, cfg.viewToClip);
    std::copy_n(cam.viewMatrix, 16, cfg.worldToView);
    std::fill_n(cfg.worldToView + 12, 3, 0.f);
    if (!reset) {
      float previous[16];
      std::copy_n(cam.prevViewInverse, 16, previous);
      for (int i = 12; i < 15; i++)
        previous[i] -= cam.viewInverse[i];
      reset = !mat4Invert(previous, cfg.worldToViewPrev) ||
              !mat4Invert(cam.prevProjInverse, cfg.viewToClipPrev);
    }
    if (reset) {
      std::copy_n(cfg.worldToView, 16, cfg.worldToViewPrev);
      std::copy_n(cfg.viewToClip, 16, cfg.viewToClipPrev);
    }
    cfg.cameraJitter[0] = cam.cloudLightParams[0];
    cfg.cameraJitter[1] = cam.cloudLightParams[1];
    cfg.cameraJitterPrev[0] =
        reset ? cfg.cameraJitter[0] : cam.historyPrevJitterX;
    cfg.cameraJitterPrev[1] =
        reset ? cfg.cameraJitter[1] : cam.historyPrevJitterY;
    cfg.width = cfg.previousWidth = width;
    cfg.height = cfg.previousHeight = height;
    cfg.restart = reset;
    cfg.frameIndex = reset ? 0 : historyFrame;
    cfg.denoisingRange = options.range;
    cfg.timeDeltaMilliseconds = reset ? 16.67f : elapsed;
    PrimeNrdDispatchList list{};
    require(!api.settings(api.context, &cfg) &&
                !api.dispatches(api.context, &list) && list.dispatchesNum &&
                list.dispatchesNum <= maxPasses,
            "NRD dispatch metadata");
    auto dispatch = ptr<PrimeNrdDispatchInfo>(list.dispatchesAddress);
    VkDescriptorSet resources[maxPasses]{};
    std::vector<VkImageView> views;
    // Resolve the entire plan before mutating the RAW output, so any failure
    // above or here can fall back to the unmodified frame.
    for (unsigned i = 0; i < list.dispatchesNum; ++i) {
      const auto &call = dispatch[i];
      auto &pass = passes.at(call.pipelineIndex);
      require(call.gridWidth && call.gridHeight &&
                  call.resourcesNum == pass.bindings.size() &&
                  call.constantDataSize <= api.info.constantBufferMaxDataSize,
              "bad NRD dispatch");
      if (call.constantDataSize)
        std::memcpy(staging.data() + stride * i,
                    ptr<uint8_t>(call.constantDataAddress),
                    call.constantDataSize);
      views.clear();
      for (unsigned j = 0; j < call.resourcesNum; j++) {
        auto r = ptr<PrimeNrdResourceInfo>(call.resourcesAddress)[j];
        require(r.descriptorType < 2 &&
                    pass.bindings[j].descriptorType ==
                        (r.descriptorType ? storage : sampled),
                "NRD descriptor mismatch");
        if (r.resourceType == 30)
          views.push_back(transient.at(r.indexInPool));
        else if (r.resourceType == 31)
          views.push_back(permanent.at(r.indexInPool));
        else {
          require(r.resourceType < std::size(signal) && signal[r.resourceType],
                  "unknown NRD resource");
          views.push_back(signal[r.resourceType]);
        }
      }
      resources[i] = pass.descriptors(pool, views);
    }
    constexpr auto cs = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    constexpr auto transfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
    constexpr auto rw = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    sync(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, cs | transfer,
         VK_ACCESS_MEMORY_WRITE_BIT, rw | VK_ACCESS_TRANSFER_WRITE_BIT);
    if (!transitions.empty()) {
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, cs, 0, 0,
                           nullptr, 0, nullptr, transitions.size(),
                           transitions.data());
      transitions.clear();
    }
    // vkCmdUpdateBuffer captures bytes now. GPU execution order protects
    // the UBO across frames without host writes into an in-flight slot.
    unsigned bytes = list.dispatchesNum * stride;
    for (unsigned offset = 0; offset < bytes; offset += 65536)
      vkCmdUpdateBuffer(cmd, buffer, offset, std::min(65536u, bytes - offset),
                        staging.data() + offset);
    sync(cmd, transfer, cs, VK_ACCESS_TRANSFER_WRITE_BIT,
         VK_ACCESS_UNIFORM_READ_BIT);
    auto fullscreen = [&](const Pass &p, VkDescriptorSet set,
                          std::array<float, 4> args) {
      vkCmdBindPipeline(cmd, point, p.pipeline);
      vkCmdBindDescriptorSets(cmd, point, p.pipelineLayout, 0, 1, &set, 0,
                              nullptr);
      vkCmdPushConstants(cmd, p.pipelineLayout, compute, 0, 16, args.data());
      vkCmdDispatch(cmd, (width + 15) / 16, (height + 15) / 16, 1);
    };
    const bool sample = coverage.begin(cmd, frame, cam.frameCount);
    const uint32_t flags = (sample ? 1u : 0u) | (reset ? 2u : 0u) |
                           (filterLod ? 4u : 0u);
    fullscreen(prepare, prepareSet,
               {cfg.denoisingRange, std::bit_cast<float>(flags), view, options.strength});
    if (sample) coverage.finish(cmd);
    writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_NRD_PREP);
    for (unsigned i = 0; i < list.dispatchesNum; i++) {
      const auto &call = dispatch[i];
      const auto &pass = passes[call.pipelineIndex];
      sync(cmd, cs, cs, VK_ACCESS_SHADER_WRITE_BIT, rw);
      VkDescriptorSet both[] = {resources[i], constantSet};
      unsigned offset = i * stride;
      vkCmdBindPipeline(cmd, point, pass.pipeline);
      vkCmdBindDescriptorSets(cmd, point, pass.pipelineLayout, 0, 2, both, 1,
                              &offset);
      vkCmdDispatch(cmd, call.gridWidth, call.gridHeight, 1);
    }
    sync(cmd, cs, cs, VK_ACCESS_SHADER_WRITE_BIT, rw);
    writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_NRD_FILTER);
    fullscreen(composite, compositeSet, {cfg.denoisingRange, 1.f, 0.f, 0.f});
    sync(cmd, cs, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
         VK_ACCESS_SHADER_WRITE_BIT,
         VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    if (frame < 2 || frame % 600 == 0 || (reset && frame < 10))
      std::fprintf(stderr,
                   "[NRD-PRIME] REBLUR 4.17.3 %ux%u frame=%u restart=%u "
                   "dispatches=%u composite=1 lodDiffuse=%u\n",
                   width, height, frame, cfg.restart, list.dispatchesNum, unsigned(filterLod));
    if (options.tuning && (options != applied || skipped)) {
      const auto &t = *options.tuning;
      std::fprintf(stderr,
          "[NRD-PRIME] tuning cameraFrame=%u strength=%.4f range=%.1f "
          "diffuse=%.2f specular=%.2f minBlur=%.2f maxBlur=%.2f "
          "history=%u fastHistory=%u fix=%u stride=%u antiFirefly=%u "
          "motionOnly=%u fireflyScale=%.4f sigma=%.4f disocclusion=%.6f "
          "lobe=%.5f roughness=%.5f plane=%.6f hitWeight=%.6f "
          "scale=%.4f base=%.4f percent=%.4f reconstruction=%u restart=%u\n",
          cam.frameCount, options.strength, options.range, t.diffusePrepassBlurRadius,
          t.specularPrepassBlurRadius, t.minBlurRadius, t.maxBlurRadius,
          t.maxAccumulatedFrameNum, t.maxFastAccumulatedFrameNum, t.historyFixFrameNum,
          t.historyFixPixelStride, t.enableAntiFirefly,
          t.usePrepassOnlyForSpecularMotionEstimation, t.fireflySuppressorMinRelativeScale,
          t.fastHistoryClampingSigmaScale, t.disocclusionThreshold, t.lobeAngleFraction,
          t.roughnessFraction, t.planeDistanceSensitivity, t.minHitDistanceWeight,
          t.convergenceScale, t.convergenceBase, t.convergencePercent,
          t.hitDistanceReconstructionMode, cfg.restart);
    }
    applied = options;
    skipped = false;
    historyFrame = cfg.frameIndex + 1;
    ++frame;
    last = now;
    lastCameraFrame = cam.frameCount;
  }
};
std::unique_ptr<Nrd> active;
std::optional<Options> failed;
bool bypassLogged = false;
} // namespace

// No access to the context or Vulkan from the settings/UI thread.
bool setLinuxNrdTuning(const prime::PrimeNrdTuning &t, float strength, float range) {
  if (!(strength >= 0 && strength <= 1 && range >= 256 && range <= 60000) ||
      t.hitDistanceReconstructionMode != 0 || t.enableAntiFirefly > 1 ||
      t.usePrepassOnlyForSpecularMotionEstimation > 1 ||
      t.maxAccumulatedFrameNum > 63 ||
      t.maxFastAccumulatedFrameNum > t.maxAccumulatedFrameNum ||
      t.historyFixFrameNum >= t.maxFastAccumulatedFrameNum ||
      !t.historyFixPixelStride || t.minBlurRadius > t.maxBlurRadius)
    return false;
  for (float v : {t.diffusePrepassBlurRadius, t.specularPrepassBlurRadius,
                  t.minHitDistanceWeight, t.minBlurRadius, t.maxBlurRadius,
                  t.lobeAngleFraction, t.roughnessFraction, t.planeDistanceSensitivity,
                  t.fastHistoryClampingSigmaScale, t.fireflySuppressorMinRelativeScale,
                  t.disocclusionThreshold, t.convergenceScale, t.convergenceBase,
                  t.convergencePercent})
    if (!std::isfinite(v) || v < 0)
      return false;
  std::lock_guard lock(optionsMutex);
  requested = {t, strength, range};
  return true;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_example_vulkan_NrdBridge_setNrdTuningNative(
    JNIEnv *env, jclass, jint abi, jbyteArray data, jfloat strength, jfloat range) {
  prime::PrimeNrdTuning tuning{};
  if (abi != 8 || !data || env->GetArrayLength(data) != sizeof(tuning))
    return JNI_FALSE;
  env->GetByteArrayRegion(data, 0, sizeof(tuning), reinterpret_cast<jbyte *>(&tuning));
  return !env->ExceptionCheck() && setLinuxNrdTuning(tuning, strength, range);
}

void destroyNRDResources() {
  active.reset();
  failed.reset();
  bypassLogged = false;
}
bool recordLinuxNrd(VkCommandBuffer cmd, unsigned w, unsigned h, bool enabled) {
  const auto options = snapshot();
  try {
    // A failed SDK call may have updated its CPU state before aborting.
    // Retire that context once before trying a different profile.
    if (active && (failed || !enabled || active->width != w || active->height != h ||
                   active->targetGeneration != g_frameTargetGeneration ||
                   active->camera != g_cameraUboBuffer ||
                   active->external != Nrd::inputs())) {
      vkOk(FGDeviceWaitIdle(g_device), "retire NRD resources");
      active.reset();
    }
    if (!enabled) {
      bypassLogged = false;
      failed.reset();
      return false;
    }
    if (failed == options)
      return false;
    failed.reset();
    if (options.strength == 0) {
      if (!bypassLogged)
        std::fprintf(stderr, "[NRD-PRIME] tuning cameraFrame=%u strength=0 bypass=1\n",
                     g_cameraUboHost.frameCount);
      bypassLogged = true;
      if (active) active->skipped = true;
      return false;
    }
    bypassLogged = false;
    if (!active) {
      auto nrd = std::make_unique<Nrd>();
      nrd->init(w, h);
      active = std::move(nrd);
    }
    active->record(cmd, options);
    return true;
  } catch (const std::exception &e) {
    std::fprintf(stderr, "[NRD-PRIME] RAW fallback: %s\n", e.what());
    failed = options;
    return false;
  }
}
