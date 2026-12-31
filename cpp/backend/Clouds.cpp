// Orion backend — Clouds 模块。
// 2026-11-01 规范化拆分：本文件由单文件 VulkanCore.cpp 机械拆出，
// 函数体保持逐字不变；共享声明见 OrionInternal.h。

#include "CloudFroxelNeuralWeights.h"
#include "CloudNeuralMsWeightsDynamic.h"
#include "CloudResolveNeuralWeights.h"
#include "CloudSrNeuralWeights.h"
#include "CloudWeatherNeuralWeights.h"
#include "CloudWeatherNeuralWeightsDynamic.h"
#include "FogNeuralWeights.h"
#include "OrionInternal.h"

// One snapshot per fog dispatch. Both integers are exactly representable as floats.
static std::atomic<uint64_t> netherFogSnapshot{0};
extern "C" JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_setNetherFog(
    JNIEnv*, jclass, jint density, jint palette)
{
    netherFogSnapshot.store((uint64_t(palette & 0xfffff) << 24) | (density & 0xffffff));
}
#include "TrackingHooks.h"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "../deps/OMM/external/stb/stb_image.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace {
// Visibility is normalized by the current solar spectrum. Two 48x24x48
// cascades, two banks, RG16F plus origins and light/weather stamps.
constexpr VkDeviceSize kWorldFogBytes = 96u + 2u * 2u * 48u * 24u * 48u * 4u;
VkBuffer s_worldFog = VK_NULL_HANDLE;
VkDeviceMemory s_worldFogMemory = VK_NULL_HANDLE;
bool s_worldFogWarm = false;
uint32_t s_worldFogLast = 0;
// Nonblocking, sampled GPU spans. Overlapping spans are not additive.
struct SampledGpuTimer {
  const char *pass{};
  uint32_t calls{}, slices{};
  VkQueryPool pool{};
  VkEvent event{};
  bool pending{}, tried{};
  uint64_t mask{};
  double toMs{};
  uint32_t frame{};
  void destroy() {
    if (event) vkDestroyEvent(g_device,event,nullptr);
    if (pool) vkDestroyQueryPool(g_device,pool,nullptr);
    *this = {};
  }
  void init() {
    tried = true;
    uint32_t n=0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_physicalDevice,&n,nullptr);
    std::vector<VkQueueFamilyProperties> props(n);
    vkGetPhysicalDeviceQueueFamilyProperties(g_physicalDevice,&n,props.data());
    if (g_queueFamily>=n || !props[g_queueFamily].timestampValidBits) return;
    mask=UINT64_MAX >> (64u-props[g_queueFamily].timestampValidBits);
    VkPhysicalDeviceProperties dev{};
    vkGetPhysicalDeviceProperties(g_physicalDevice,&dev);
    toMs=dev.limits.timestampPeriod * 1e-6;
    VkQueryPoolCreateInfo ci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    ci.queryType=VK_QUERY_TYPE_TIMESTAMP;
    ci.queryCount=2;
    if (vkCreateQueryPool(g_device,&ci,nullptr,&pool)!=VK_SUCCESS) {pool={};return;}
    VkEventCreateInfo ei{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    if (vkCreateEvent(g_device,&ei,nullptr,&event)!=VK_SUCCESS) event={};
  }
  bool begin(VkCommandBuffer cmd,uint32_t id,bool cold,
             const char *name=nullptr,uint32_t zCount=0u) {
    if(!tried) init();
    if (!event) return false;
    if(pending) {
      if(vkGetEventStatus(g_device,event)!=VK_EVENT_SET) return false;
      uint64_t t[2]{};
      if(vkGetQueryPoolResults(g_device,pool,0,2,sizeof(t),t,sizeof(uint64_t),
                               VK_QUERY_RESULT_64_BIT)!=VK_SUCCESS) return false;
      if (pass) {
        RTLog(std::string("[CLOUD V12 GPU] pass=")+pass+" frame="+std::to_string(frame)+
              " gpuMs="+std::to_string(double((t[1]-t[0])&mask)*toMs)+
              " slices="+std::to_string(slices));
      } else RTLog("[FOG-WORLD] frame="+std::to_string(frame)+" updateGpuMs="+
            std::to_string(double((t[1]-t[0])&mask)*toMs)+" cells=110592 maxRays=13824");
      if(vkResetEvent(g_device,event)!=VK_SUCCESS) return false;
      pending=false;
    }
    // Prime interval avoids locking samples to one temporal checkerboard phase.
    if (!cold && (name ? calls++ % 61u : id % 120u) != 0u) return false;
    pass=name;
    slices=zCount;
    frame=id;
    vkCmdResetQueryPool(cmd,pool,0u,2u);
    vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,pool,0);
    return true;
  }
  void end(VkCommandBuffer cmd) {
    vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,pool,1);
    vkCmdSetEvent(cmd,event,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    pending=true;
  }
} s_worldFogTimer, s_cloudShadowTimer, s_cloudMsTimer, s_cloudMarchTimer, s_cloudResolveTimer;

struct CloudGpuSpan {
  SampledGpuTimer &timer;
  VkCommandBuffer cmd;
  bool active;
  CloudGpuSpan(SampledGpuTimer &t, VkCommandBuffer c, const char *name, uint32_t slices=0u, bool reset=false)
      : timer(t), cmd(c), active(t.begin(c,g_cameraUboHost.frameCount,reset,name,slices)) {}
  ~CloudGpuSpan() { if (active) timer.end(cmd); }
};
}
VkBuffer g_lodFogShadowBuffer = VK_NULL_HANDLE;
uint64_t g_lodFogShadowGeneration = 0;
namespace {
VkDeviceMemory s_lodFogShadowMemory = VK_NULL_HANDLE;
constexpr VkDeviceSize kLodFogBytes = (12u + 256u * 256u + 1u + 4u * 160u * 160u + 2u * 80u * 80u) * sizeof(float);
// Binding 38, std430 layout in rain_ground_common.glsl.
constexpr VkDeviceSize kRainGroundBytes = 4 * 16 + 32 * 32 * 4 + 2 * 128 * 128 * 8;
VkBuffer g_rainGroundBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_rainGroundMemory = VK_NULL_HANDLE;
VkPipeline g_rainGroundPipeline = VK_NULL_HANDLE;
int g_rainGroundBank = -1;
VkBuffer g_fogNeuralMsWeightsBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_fogNeuralMsWeightsMemory = VK_NULL_HANDLE;
VkBuffer g_cloudSrNeuralWeightsBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_cloudSrNeuralWeightsMemory = VK_NULL_HANDLE;
VkBuffer g_cloudResolveNeuralWeightsBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_cloudResolveNeuralWeightsMemory = VK_NULL_HANDLE;
VkBuffer g_cloudWeatherNeuralWeightsBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_cloudWeatherNeuralWeightsMemory = VK_NULL_HANDLE;
VkBuffer g_cloudWeatherNeuralWeightsDynamicBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_cloudWeatherNeuralWeightsDynamicMemory = VK_NULL_HANDLE;
VkBuffer g_cloudNeuralMsWeightsDynamicBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_cloudNeuralMsWeightsDynamicMemory = VK_NULL_HANDLE;
VkImage g_cloudDynamicFormationImage = VK_NULL_HANDLE;
VkDeviceMemory g_cloudDynamicFormationMemory = VK_NULL_HANDLE;
VkImageView g_cloudDynamicFormationView = VK_NULL_HANDLE;
VkSampler g_cloudDynamicFormationSampler = VK_NULL_HANDLE;
VkImage g_cloudDynamicCellsImage = VK_NULL_HANDLE;
VkDeviceMemory g_cloudDynamicCellsMemory = VK_NULL_HANDLE;
VkImageView g_cloudDynamicCellsView = VK_NULL_HANDLE;
VkSampler g_cloudDynamicCellsSampler = VK_NULL_HANDLE;
VkImage g_cloudDynamic2dPackImage = VK_NULL_HANDLE;
VkDeviceMemory g_cloudDynamic2dPackMemory = VK_NULL_HANDLE;
VkImageView g_cloudDynamic2dPackView = VK_NULL_HANDLE;
VkSampler g_cloudDynamic2dPackSampler = VK_NULL_HANDLE;
VkImage g_cloudDynamicProfile2dImage = VK_NULL_HANDLE;
VkDeviceMemory g_cloudDynamicProfile2dMemory = VK_NULL_HANDLE;
VkImageView g_cloudDynamicProfile2dView = VK_NULL_HANDLE;
VkSampler g_cloudDynamicProfile2dSampler = VK_NULL_HANDLE;
bool g_cloudDynamicLoadFailed = false;
int g_cloudAppliedDynamicMode = -1;

// 2026-12-26: 8K NASA Blue Marble (RGB) + Black Marble (A) & 8K NASA MODIS Clouds (R8)
VkImage g_earthSurfaceImage = VK_NULL_HANDLE;
VkDeviceMemory g_earthSurfaceMemory = VK_NULL_HANDLE;
VkImageView g_earthSurfaceView = VK_NULL_HANDLE;
VkSampler g_earthSurfaceSampler = VK_NULL_HANDLE;
VkImage g_earthCloudImage = VK_NULL_HANDLE;
VkDeviceMemory g_earthCloudMemory = VK_NULL_HANDLE;
VkImageView g_earthCloudView = VK_NULL_HANDLE;
VkSampler g_earthCloudSampler = VK_NULL_HANDLE;
bool g_earthTexturesLoaded = false;
bool g_earthTexturesFailed = false;

VkImage g_cloudSrHistoryImage = VK_NULL_HANDLE;
VkDeviceMemory g_cloudSrHistoryMemory = VK_NULL_HANDLE;
VkImageView g_cloudSrHistoryView = VK_NULL_HANDLE;
VkImage g_cloudSrCurrentImage = VK_NULL_HANDLE;
VkDeviceMemory g_cloudSrCurrentMemory = VK_NULL_HANDLE;
VkImageView g_cloudSrCurrentView = VK_NULL_HANDLE;
uint32_t g_cloudSrHistoryWidth = 0u;
uint32_t g_cloudSrHistoryHeight = 0u;
bool g_cloudSrHistoryLayoutReady = false;
bool g_cloudSrHistoryValid = false;
std::atomic<bool> g_cloudSrHistoryNeedsClear{true};
} // namespace

void ensureLodFogBuffer() {
  if (!g_lodFogShadowBuffer) {
    createBuffer(g_device, g_physicalDevice, kLodFogBytes,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                 g_lodFogShadowBuffer, s_lodFogShadowMemory);
    ++g_lodFogShadowGeneration;
  }
}

// -------------------------------------------------------------------------
// Orion cloud-noise resources
// -------------------------------------------------------------------------
// The reference cloud implementations sample a persistent shape/detail field
// and a decorrelating curl field.  Generate both once, upload once, and never
// touch them again during normal rendering or resource-pack reloads.
uint32_t cloudNoiseHash(uint32_t value) {
  value ^= value >> 16u;
  value *= 0x7feb352du;
  value ^= value >> 15u;
  value *= 0x846ca68bu;
  value ^= value >> 16u;
  return value;
}
float cloudNoiseUnit(uint32_t x, uint32_t y, uint32_t z, uint32_t seed) {
  uint32_t value = x * 0x8da6b343u ^ y * 0xd8163841u ^ z * 0xcb1ab31fu ^ seed;
  return static_cast<float>(cloudNoiseHash(value) & 0x00ffffffu) /
         static_cast<float>(0x01000000u);
}
float cloudNoiseFade(float value) {
  return value * value * (3.0f - 2.0f * value);
}
float cloudNoiseLerp(float a, float b, float t) { return a + (b - a) * t; }
uint32_t cloudNoiseWrap(int value, int period) {
  value %= period;
  return static_cast<uint32_t>(value < 0 ? value + period : value);
}

// A small periodic value-noise basis is enough here: the GPU's trilinear
// sampler handles interpolation between uploaded texels, while this produces
// coherent cloud masses instead of filtering independent white-noise voxels.
float cloudValueNoise(float x, float y, float z, int period, uint32_t seed) {
  const int x0 = static_cast<int>(std::floor(x));
  const int y0 = static_cast<int>(std::floor(y));
  const int z0 = static_cast<int>(std::floor(z));
  const float tx = cloudNoiseFade(x - static_cast<float>(x0));
  const float ty = cloudNoiseFade(y - static_cast<float>(y0));
  const float tz = cloudNoiseFade(z - static_cast<float>(z0));
  const auto sample = [period, seed](int sx, int sy, int sz) {
    return cloudNoiseUnit(cloudNoiseWrap(sx, period),
                          cloudNoiseWrap(sy, period),
                          cloudNoiseWrap(sz, period), seed);
  };
  const float x00 =
      cloudNoiseLerp(sample(x0, y0, z0), sample(x0 + 1, y0, z0), tx);
  const float x10 =
      cloudNoiseLerp(sample(x0, y0 + 1, z0), sample(x0 + 1, y0 + 1, z0), tx);
  const float x01 =
      cloudNoiseLerp(sample(x0, y0, z0 + 1), sample(x0 + 1, y0, z0 + 1), tx);
  const float x11 = cloudNoiseLerp(sample(x0, y0 + 1, z0 + 1),
                                   sample(x0 + 1, y0 + 1, z0 + 1), tx);
  return cloudNoiseLerp(cloudNoiseLerp(x00, x10, ty),
                        cloudNoiseLerp(x01, x11, ty), tz);
}
float cloudFbmNoise(float x, float y, float z, uint32_t seed) {
  return 0.50f * cloudValueNoise(x * 4.0f, y * 4.0f, z * 4.0f, 4, seed) +
         0.30f * cloudValueNoise(x * 9.0f, y * 9.0f, z * 9.0f, 9,
                                 seed ^ 0x9e3779b9u) +
         0.20f * cloudValueNoise(x * 19.0f, y * 19.0f, z * 19.0f, 19,
                                 seed ^ 0x85ebca6bu);
}
float cloudCellularNoise(float x, float y, float z, int period, uint32_t seed) {
  const int ix = static_cast<int>(std::floor(x));
  const int iy = static_cast<int>(std::floor(y));
  const int iz = static_cast<int>(std::floor(z));
  const float fx = x - static_cast<float>(ix);
  const float fy = y - static_cast<float>(iy);
  const float fz = z - static_cast<float>(iz);
  float nearest = 3.0f;
  for (int dz = -1; dz <= 1; ++dz)
    for (int dy = -1; dy <= 1; ++dy)
      for (int dx = -1; dx <= 1; ++dx) {
        const int cx = ix + dx, cy = iy + dy, cz = iz + dz;
        const uint32_t wx = cloudNoiseWrap(cx, period);
        const uint32_t wy = cloudNoiseWrap(cy, period);
        const uint32_t wz = cloudNoiseWrap(cz, period);
        const float px = cloudNoiseUnit(wx, wy, wz, seed);
        const float py = cloudNoiseUnit(wx, wy, wz, seed ^ 0x68bc21ebu);
        const float pz = cloudNoiseUnit(wx, wy, wz, seed ^ 0x02e5be93u);
        const float ox = static_cast<float>(dx) + px - fx;
        const float oy = static_cast<float>(dy) + py - fy;
        const float oz = static_cast<float>(dz) + pz - fz;
        nearest = std::min(nearest, ox * ox + oy * oy + oz * oz);
      }
  return std::max(0.0f, 1.0f - std::sqrt(nearest) * 0.577350269f);
}
uint8_t cloudNoiseByte(float value) {
  const float clamped = std::max(0.0f, std::min(1.0f, value));
  return static_cast<uint8_t>(clamped * 255.0f + 0.5f);
}
void updateCloudNoiseRayDescriptors() {
  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE ||
      g_cloudShapeNoiseView == VK_NULL_HANDLE ||
      g_cloudShapeNoiseSampler == VK_NULL_HANDLE ||
      g_cloudCurlNoiseView == VK_NULL_HANDLE ||
      g_cloudCurlNoiseSampler == VK_NULL_HANDLE) {
    return;
  }

  VkDescriptorImageInfo infos[2]{};
  const bool useV4Shape = (g_cloudV4ShapeView != VK_NULL_HANDLE &&
                           g_cloudV4ShapeSampler != VK_NULL_HANDLE);
  infos[0].sampler =
      useV4Shape ? g_cloudV4ShapeSampler : g_cloudShapeNoiseSampler;
  infos[0].imageView = useV4Shape ? g_cloudV4ShapeView : g_cloudShapeNoiseView;
  infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  infos[1].sampler = g_cloudCurlNoiseSampler;
  infos[1].imageView = g_cloudCurlNoiseView;
  infos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

  VkWriteDescriptorSet writes[2]{};
  for (uint32_t i = 0u; i < 2u; ++i) {
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = g_rayTracingDescriptorSet;
    writes[i].dstBinding = 38u + i;
    writes[i].descriptorCount = 1u;
    writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[i].pImageInfo = &infos[i];
  }
  vkUpdateDescriptorSets(g_device, 2u, writes, 0u, nullptr);
}
void createCloudNoiseResources() {
  if (g_cloudShapeNoiseImage != VK_NULL_HANDLE) {
    return;
  }

  const size_t shapeTexelCount =
      static_cast<size_t>(CLOUD_SHAPE_NOISE_RESOLUTION) *
      CLOUD_SHAPE_NOISE_RESOLUTION * CLOUD_SHAPE_NOISE_RESOLUTION;
  const size_t curlTexelCount =
      static_cast<size_t>(CLOUD_CURL_NOISE_RESOLUTION) *
      CLOUD_CURL_NOISE_RESOLUTION * CLOUD_CURL_NOISE_RESOLUTION;
  std::vector<uint8_t> shapePixels(shapeTexelCount * 4u);
  std::vector<uint8_t> curlPixels(curlTexelCount * 4u);

  for (uint32_t z = 0u; z < CLOUD_SHAPE_NOISE_RESOLUTION; ++z)
    for (uint32_t y = 0u; y < CLOUD_SHAPE_NOISE_RESOLUTION; ++y)
      for (uint32_t x = 0u; x < CLOUD_SHAPE_NOISE_RESOLUTION; ++x) {
        const size_t index =
            (static_cast<size_t>(z) * CLOUD_SHAPE_NOISE_RESOLUTION *
                 CLOUD_SHAPE_NOISE_RESOLUTION +
             static_cast<size_t>(y) * CLOUD_SHAPE_NOISE_RESOLUTION + x) *
            4u;
        const float fx = static_cast<float>(x) /
                         static_cast<float>(CLOUD_SHAPE_NOISE_RESOLUTION);
        const float fy = static_cast<float>(y) /
                         static_cast<float>(CLOUD_SHAPE_NOISE_RESOLUTION);
        const float fz = static_cast<float>(z) /
                         static_cast<float>(CLOUD_SHAPE_NOISE_RESOLUTION);
        const float macro = cloudFbmNoise(fx, fy, fz, 0x13579bdfu);
        const float billow =
            1.0f - std::abs(2.0f * cloudFbmNoise(fx + 0.37f, fy + 0.11f,
                                                 fz + 0.71f, 0x2468ace1u) -
                            1.0f);
        shapePixels[index + 0u] = cloudNoiseByte(macro);
        shapePixels[index + 1u] =
            cloudNoiseByte(0.55f * macro + 0.45f * billow);
        shapePixels[index + 2u] = cloudNoiseByte(cloudCellularNoise(
            fx * 7.0f, fy * 7.0f, fz * 7.0f, 7, 0x9e3779b9u));
        shapePixels[index + 3u] = cloudNoiseByte(cloudCellularNoise(
            fx * 15.0f, fy * 15.0f, fz * 15.0f, 15, 0xa341316cu));
      }

  {
    const std::string shapeOverridePath =
        ResolveRTXRuntimePath("cloud_noise_shape_64.rgba8");
    if (FILE *fp =
            std::fopen(shapeOverridePath.empty() ? "cloud_noise_shape_64.rgba8"
                                                 : shapeOverridePath.c_str(),
                       "rb")) {
      std::vector<uint8_t> ref(shapeTexelCount * 4u);
      const size_t got = std::fread(ref.data(), 1u, ref.size(), fp);
      std::fclose(fp);

      if (got == ref.size()) {
        for (size_t i = 0u; i < shapeTexelCount; ++i) {
          shapePixels[i * 4u + 0u] = ref[i * 4u + 0u];
          shapePixels[i * 4u + 1u] = ref[i * 4u + 1u];
        }

        std::fprintf(stderr,
                     "[CLOUD NOISE] shape R/G <- "
                     "run/cloud_noise_shape_64.rgba8 (%zu texels)\n",
                     shapeTexelCount);
        std::fflush(stderr);
      } else {
        std::fprintf(stderr,
                     "[CLOUD NOISE] reference shape noise size mismatch (%zu "
                     "vs %zu), keeping procedural\n",
                     got, ref.size());
        std::fflush(stderr);
      }
    }
  }

  const uint32_t n = CLOUD_CURL_NOISE_RESOLUTION;
  for (uint32_t z = 0u; z < n; ++z)
    for (uint32_t y = 0u; y < n; ++y)
      for (uint32_t x = 0u; x < n; ++x) {
        const uint32_t xp = (x + 1u) % n, xm = (x + n - 1u) % n;
        const uint32_t yp = (y + 1u) % n, ym = (y + n - 1u) % n;
        const uint32_t zp = (z + 1u) % n, zm = (z + n - 1u) % n;
        const uint32_t sx = 0x7f4a7c15u, sy = 0x6a09e667u, sz = 0xbb67ae85u;
        const auto potential = [n](uint32_t px, uint32_t py, uint32_t pz,
                                   uint32_t seed) {
          return cloudValueNoise(
              static_cast<float>(px) * 5.0f / static_cast<float>(n),
              static_cast<float>(py) * 5.0f / static_cast<float>(n),
              static_cast<float>(pz) * 5.0f / static_cast<float>(n), 5, seed);
        };
        const float dFzDy = potential(x, yp, z, sz) - potential(x, ym, z, sz);
        const float dFyDz = potential(x, y, zp, sy) - potential(x, y, zm, sy);
        const float dFxDz = potential(x, y, zp, sx) - potential(x, y, zm, sx);
        const float dFzDx = potential(xp, y, z, sz) - potential(xm, y, z, sz);
        const float dFyDx = potential(xp, y, z, sy) - potential(xm, y, z, sy);
        const float dFxDy = potential(x, yp, z, sx) - potential(x, ym, z, sx);
        float curlX = dFzDy - dFyDz;
        float curlY = dFxDz - dFzDx;
        float curlZ = dFyDx - dFxDy;
        const float length =
            std::sqrt(curlX * curlX + curlY * curlY + curlZ * curlZ);
        if (length > 1.0e-6f) {
          curlX /= length;
          curlY /= length;
          curlZ /= length;
        }
        const size_t index =
            (static_cast<size_t>(z) * n * n + static_cast<size_t>(y) * n + x) *
            4u;
        curlPixels[index + 0u] = cloudNoiseByte(curlX * 0.5f + 0.5f);
        curlPixels[index + 1u] = cloudNoiseByte(curlY * 0.5f + 0.5f);
        curlPixels[index + 2u] = cloudNoiseByte(curlZ * 0.5f + 0.5f);
        curlPixels[index + 3u] = 255u;
      }

  {
    const std::string curlOverridePath =
        ResolveRTXRuntimePath("cloud_noise_curl_64.rgba8");
    if (FILE *fp =
            std::fopen(curlOverridePath.empty() ? "cloud_noise_curl_64.rgba8"
                                                : curlOverridePath.c_str(),
                       "rb")) {
      std::vector<uint8_t> ref(curlTexelCount * 4u);
      const size_t got = std::fread(ref.data(), 1u, ref.size(), fp);
      std::fclose(fp);

      if (got == ref.size()) {
        for (size_t i = 0u; i < curlTexelCount; ++i) {
          curlPixels[i * 4u + 0u] = ref[i * 4u + 0u];
          curlPixels[i * 4u + 1u] = ref[i * 4u + 1u];
          curlPixels[i * 4u + 2u] = ref[i * 4u + 2u];
        }

        std::fprintf(stderr,
                     "[CLOUD NOISE] curl RGB <- run/cloud_noise_curl_64.rgba8 "
                     "(%zu texels)\n",
                     curlTexelCount);
        std::fflush(stderr);
      }
    }
  }

  const auto buildMipChain =
      [](const std::vector<uint8_t> &base, uint32_t extent,
         std::vector<size_t> &levelOffsets, std::vector<size_t> &levelSizes) {
        std::vector<uint8_t> chain;
        std::vector<uint8_t> current = base;
        for (uint32_t dim = extent;;) {
          const size_t bytes = static_cast<size_t>(dim) * dim * dim * 4u;
          levelOffsets.push_back(chain.size());
          levelSizes.push_back(bytes);
          chain.insert(chain.end(), current.begin(), current.end());
          if (dim <= 1u) {
            break;
          }
          const uint32_t next = dim / 2u;
          std::vector<uint8_t> reduced(static_cast<size_t>(next) * next * next *
                                       4u);
          for (uint32_t z = 0u; z < next; ++z)
            for (uint32_t y = 0u; y < next; ++y)
              for (uint32_t x = 0u; x < next; ++x) {
                uint32_t accumulator[4] = {0u, 0u, 0u, 0u};
                for (uint32_t dz = 0u; dz < 2u; ++dz)
                  for (uint32_t dy = 0u; dy < 2u; ++dy)
                    for (uint32_t dx = 0u; dx < 2u; ++dx) {
                      const size_t sourceIndex =
                          ((static_cast<size_t>(2u * z + dz) * dim +
                            (2u * y + dy)) *
                               dim +
                           (2u * x + dx)) *
                          4u;
                      for (uint32_t channel = 0u; channel < 4u; ++channel) {
                        accumulator[channel] += current[sourceIndex + channel];
                      }
                    }
                const size_t destinationIndex =
                    ((static_cast<size_t>(z) * next + y) * next + x) * 4u;
                for (uint32_t channel = 0u; channel < 4u; ++channel) {
                  reduced[destinationIndex + channel] =
                      static_cast<uint8_t>((accumulator[channel] + 4u) / 8u);
                }
              }
          current.swap(reduced);
          dim = next;
        }
        return chain;
      };

  std::vector<size_t> shapeMipOffsets, shapeMipSizes, curlMipOffsets,
      curlMipSizes;
  const std::vector<uint8_t> shapeChain =
      buildMipChain(shapePixels, CLOUD_SHAPE_NOISE_RESOLUTION, shapeMipOffsets,
                    shapeMipSizes);
  const std::vector<uint8_t> curlChain = buildMipChain(
      curlPixels, CLOUD_CURL_NOISE_RESOLUTION, curlMipOffsets, curlMipSizes);
  const uint32_t shapeMipLevels = static_cast<uint32_t>(shapeMipSizes.size());
  const uint32_t curlMipLevels = static_cast<uint32_t>(curlMipSizes.size());

  const VkDeviceSize shapeBytes = static_cast<VkDeviceSize>(shapeChain.size());
  const VkDeviceSize curlBytes = static_cast<VkDeviceSize>(curlChain.size());
  VkBuffer stagingBuffer = VK_NULL_HANDLE;
  VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
  createBuffer(g_device, g_physicalDevice, shapeBytes + curlBytes,
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
               stagingBuffer, stagingMemory);
  void *mapped = nullptr;
  check(vkMapMemory(g_device, stagingMemory, 0u, shapeBytes + curlBytes, 0u,
                    &mapped),
        "cloud noise staging map failed");
  std::memcpy(mapped, shapeChain.data(), shapeChain.size());
  std::memcpy(static_cast<uint8_t *>(mapped) + shapeBytes, curlChain.data(),
              curlChain.size());
  vkUnmapMemory(g_device, stagingMemory);

  auto createVolume = [](uint32_t extent, uint32_t mipLevels, VkImage &image,
                         VkDeviceMemory &memory, const char *createError,
                         const char *allocateError, const char *bindError) {
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_3D;
    info.format = VK_FORMAT_R8G8B8A8_UNORM;
    info.extent = {extent, extent, extent};
    info.mipLevels = mipLevels;
    info.arrayLayers = 1u;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateImage(g_device, &info, nullptr, &image), createError);
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(g_device, image, &requirements);
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex =
        findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(g_device, &allocation, nullptr, &memory),
          allocateError);
    check(vkBindImageMemory(g_device, image, memory, 0u), bindError);
  };
  createVolume(
      CLOUD_SHAPE_NOISE_RESOLUTION, shapeMipLevels, g_cloudShapeNoiseImage,
      g_cloudShapeNoiseMemory, "cloud shape image create failed",
      "cloud shape image allocate failed", "cloud shape image bind failed");
  createVolume(
      CLOUD_CURL_NOISE_RESOLUTION, curlMipLevels, g_cloudCurlNoiseImage,
      g_cloudCurlNoiseMemory, "cloud curl image create failed",
      "cloud curl image allocate failed", "cloud curl image bind failed");

  VkCommandBufferAllocateInfo allocation{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  allocation.commandPool = g_rtCommandPool;
  allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  allocation.commandBufferCount = 1u;
  VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
  check(vkAllocateCommandBuffers(g_device, &allocation, &commandBuffer),
        "cloud noise command allocation failed");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(commandBuffer, &begin),
        "cloud noise command begin failed");

  VkImageMemoryBarrier barriers[2]{};
  for (uint32_t i = 0u; i < 2u; ++i) {
    barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[i].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[i].image =
        i == 0u ? g_cloudShapeNoiseImage : g_cloudCurlNoiseImage;
    barriers[i].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barriers[i].subresourceRange.levelCount =
        i == 0u ? shapeMipLevels : curlMipLevels;
    barriers[i].subresourceRange.layerCount = 1u;
    barriers[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  }
  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                       nullptr, 2u, barriers);

  std::vector<VkBufferImageCopy> copies;
  copies.reserve(shapeMipSizes.size() + curlMipSizes.size());
  for (size_t level = 0u; level < shapeMipSizes.size(); ++level) {
    VkBufferImageCopy copy{};
    copy.bufferOffset = shapeMipOffsets[level];
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.mipLevel = static_cast<uint32_t>(level);
    copy.imageSubresource.layerCount = 1u;
    const uint32_t extent = std::max(1u, CLOUD_SHAPE_NOISE_RESOLUTION >>
                                             static_cast<uint32_t>(level));
    copy.imageExtent = {extent, extent, extent};
    copies.push_back(copy);
  }
  for (size_t level = 0u; level < curlMipSizes.size(); ++level) {
    VkBufferImageCopy copy{};
    copy.bufferOffset = shapeBytes + curlMipOffsets[level];
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.mipLevel = static_cast<uint32_t>(level);
    copy.imageSubresource.layerCount = 1u;
    const uint32_t extent = std::max(1u, CLOUD_CURL_NOISE_RESOLUTION >>
                                             static_cast<uint32_t>(level));
    copy.imageExtent = {extent, extent, extent};
    copies.push_back(copy);
  }
  vkCmdCopyBufferToImage(commandBuffer, stagingBuffer, g_cloudShapeNoiseImage,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, shapeMipLevels,
                         copies.data());
  vkCmdCopyBufferToImage(commandBuffer, stagingBuffer, g_cloudCurlNoiseImage,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, curlMipLevels,
                         copies.data() + shapeMipLevels);
  for (uint32_t i = 0u; i < 2u; ++i) {
    barriers[i].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[i].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barriers[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  }
  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       0u, 0u, nullptr, 0u, nullptr, 2u, barriers);
  check(vkEndCommandBuffer(commandBuffer), "cloud noise command end failed");
  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount = 1u;
  submit.pCommandBuffers = &commandBuffer;
  check(vkQueueSubmit(g_queue, 1u, &submit, VK_NULL_HANDLE),
        "cloud noise submit failed");
  check(vkQueueWaitIdle(g_queue), "cloud noise upload wait failed");
  vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &commandBuffer);
  vkDestroyBuffer(g_device, stagingBuffer, nullptr);
  vkFreeMemory(g_device, stagingMemory, nullptr);

  auto createViewAndSampler = [](VkImage image, uint32_t mipLevels,
                                 VkImageView &view, VkSampler &sampler,
                                 const char *viewError,
                                 const char *samplerError) {
    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_3D;
    viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = mipLevels;
    viewInfo.subresourceRange.layerCount = 1u;
    check(vkCreateImageView(g_device, &viewInfo, nullptr, &view), viewError);
    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.minLod = 0.0f;
    samplerInfo.maxLod = static_cast<float>(mipLevels - 1u);
    check(vkCreateSampler(g_device, &samplerInfo, nullptr, &sampler),
          samplerError);
  };
  createViewAndSampler(g_cloudShapeNoiseImage, shapeMipLevels,
                       g_cloudShapeNoiseView, g_cloudShapeNoiseSampler,
                       "cloud shape view create failed",
                       "cloud shape sampler create failed");
  createViewAndSampler(g_cloudCurlNoiseImage, curlMipLevels,
                       g_cloudCurlNoiseView, g_cloudCurlNoiseSampler,
                       "cloud curl view create failed",
                       "cloud curl sampler create failed");
  updateCloudNoiseRayDescriptors();
  RTLog("[CLOUD] Orion 128^3 shape/detail + 64^3 curl fields uploaded "
        "(mip-mapped, shape=" +
        std::to_string(shapeMipLevels) +
        " curl=" + std::to_string(curlMipLevels) + " levels)");
}

// -------------------------------------------------------------------------
// 体积云 v2：2D 基础覆盖噪声（binding 9）
//
// 参考 Clouds.fsh:97-100 用 noisetex 的 .g/.r 做 2D
// 底覆盖（两次频程、随风漂移）， 并在 VC_LOCAL_COVERAGE 里用同一张图的 .x
// 当超低频局部覆盖图。Iris 的 noisetex 是 64² RG、REPEAT + 模糊；本引擎没有这个
// uniform，这里生成一张统计等价的 64² RG8（.r 宽频周期 fBm / .g worley
// 胞元），采样方式与参考一致。
// -------------------------------------------------------------------------
void createCloudBaseNoiseResources() {
  if (g_cloudBaseNoiseImage != VK_NULL_HANDLE) {
    return;
  }

  const uint32_t dim = CLOUD_BASE_NOISE_RESOLUTION;
  std::vector<uint8_t> base(static_cast<size_t>(dim) * dim * 4u);

  bool loadedReferenceNoise = false;
  const std::string baseNoisePath =
      ResolveRTXRuntimePath("cloud_base_noise_64.rgba8");
  if (FILE *baseNoiseFile =
          std::fopen(baseNoisePath.empty() ? "cloud_base_noise_64.rgba8"
                                           : baseNoisePath.c_str(),
                     "rb")) {
    const size_t got = std::fread(base.data(), 1u, base.size(), baseNoiseFile);
    std::fclose(baseNoiseFile);
    loadedReferenceNoise = got == base.size();
    if (!loadedReferenceNoise) {
      std::fill(base.begin(), base.end(), 0u);
    }
  }
  if (loadedReferenceNoise) {
    RTLog(
        "[CLOUD NOISE] base coverage noise = reference noisetex (64x64 RGBA8)");
  } else {
    RTLog("[CLOUD NOISE] base coverage noise = procedural fallback (reference "
          "asset missing)");
    for (uint32_t y = 0u; y < dim; ++y)
      for (uint32_t x = 0u; x < dim; ++x) {
        const float u =
            (static_cast<float>(x) + 0.5f) / static_cast<float>(dim);
        const float v =
            (static_cast<float>(y) + 0.5f) / static_cast<float>(dim);
        const float broad =
            0.50f * cloudValueNoise(u * 6.0f, v * 6.0f, 0.5f, 6, 0x1f123bb5u) +
            0.30f *
                cloudValueNoise(u * 13.0f, v * 13.0f, 0.5f, 13, 0x2c1b3c6du) +
            0.20f *
                cloudValueNoise(u * 27.0f, v * 27.0f, 0.5f, 27, 0x4a7c15f3u);
        const float worley =
            cloudCellularNoise(u * 8.0f, v * 8.0f, 0.5f, 8, 0x9e3779b9u);
        const size_t index = (static_cast<size_t>(y) * dim + x) * 4u;
        base[index + 0u] = cloudNoiseByte(broad);
        base[index + 1u] = cloudNoiseByte(worley);
        base[index + 2u] = cloudNoiseByte(0.5f * (broad + worley));
        base[index + 3u] = 255u;
      }
  }

  std::vector<size_t> levelOffsets;
  std::vector<size_t> levelSizes;
  std::vector<uint8_t> chain;
  std::vector<uint8_t> current = base;
  for (uint32_t width = dim;;) {
    const size_t bytes = static_cast<size_t>(width) * width * 4u;
    levelOffsets.push_back(chain.size());
    levelSizes.push_back(bytes);
    chain.insert(chain.end(), current.begin(), current.end());
    if (width <= 1u) {
      break;
    }
    const uint32_t next = width / 2u;
    std::vector<uint8_t> reduced(static_cast<size_t>(next) * next * 4u);
    for (uint32_t y = 0u; y < next; ++y)
      for (uint32_t x = 0u; x < next; ++x) {
        uint32_t accumulator[4] = {0u, 0u, 0u, 0u};
        for (uint32_t dy = 0u; dy < 2u; ++dy)
          for (uint32_t dx = 0u; dx < 2u; ++dx) {
            const uint32_t sx = (2u * x + dx) % width;
            const uint32_t sy = (2u * y + dy) % width;
            const size_t sourceIndex =
                (static_cast<size_t>(sy) * width + sx) * 4u;
            for (uint32_t channel = 0u; channel < 4u; ++channel) {
              accumulator[channel] += current[sourceIndex + channel];
            }
          }
        const size_t destinationIndex =
            (static_cast<size_t>(y) * next + x) * 4u;
        for (uint32_t channel = 0u; channel < 4u; ++channel) {
          reduced[destinationIndex + channel] =
              static_cast<uint8_t>((accumulator[channel] + 2u) / 4u);
        }
      }
    current.swap(reduced);
    width = next;
  }
  const uint32_t mipLevels = static_cast<uint32_t>(levelSizes.size());

  VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  imageInfo.imageType = VK_IMAGE_TYPE_2D;
  imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  imageInfo.extent = {dim, dim, 1u};
  imageInfo.mipLevels = mipLevels;
  imageInfo.arrayLayers = 1u;
  imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
  imageInfo.usage =
      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  check(vkCreateImage(g_device, &imageInfo, nullptr, &g_cloudBaseNoiseImage),
        "cloud base noise image create failed");
  VkMemoryRequirements requirements{};
  vkGetImageMemoryRequirements(g_device, g_cloudBaseNoiseImage, &requirements);
  VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  allocation.allocationSize = requirements.size;
  allocation.memoryTypeIndex =
      findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(
      vkAllocateMemory(g_device, &allocation, nullptr, &g_cloudBaseNoiseMemory),
      "cloud base noise image allocate failed");
  check(vkBindImageMemory(g_device, g_cloudBaseNoiseImage,
                          g_cloudBaseNoiseMemory, 0u),
        "cloud base noise image bind failed");

  const VkDeviceSize chainBytes = static_cast<VkDeviceSize>(chain.size());
  VkBuffer stagingBuffer = VK_NULL_HANDLE;
  VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
  createBuffer(g_device, g_physicalDevice, chainBytes,
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
               stagingBuffer, stagingMemory);
  void *mapped = nullptr;
  check(vkMapMemory(g_device, stagingMemory, 0u, chainBytes, 0u, &mapped),
        "cloud base noise staging map failed");
  std::memcpy(mapped, chain.data(), chain.size());
  vkUnmapMemory(g_device, stagingMemory);

  VkCommandBufferAllocateInfo commandAllocation{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  commandAllocation.commandPool = g_rtCommandPool;
  commandAllocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  commandAllocation.commandBufferCount = 1u;
  VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
  check(vkAllocateCommandBuffers(g_device, &commandAllocation, &commandBuffer),
        "cloud base noise command allocation failed");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(commandBuffer, &begin),
        "cloud base noise command begin failed");

  VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = g_cloudBaseNoiseImage;
  barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  barrier.subresourceRange.levelCount = mipLevels;
  barrier.subresourceRange.layerCount = 1u;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                       nullptr, 1u, &barrier);

  std::vector<VkBufferImageCopy> copies;
  copies.reserve(mipLevels);
  for (uint32_t level = 0u; level < mipLevels; ++level) {
    VkBufferImageCopy copy{};
    copy.bufferOffset = levelOffsets[level];
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.mipLevel = level;
    copy.imageSubresource.layerCount = 1u;
    const uint32_t extent = std::max(1u, dim >> level);
    copy.imageExtent = {extent, extent, 1u};
    copies.push_back(copy);
  }
  vkCmdCopyBufferToImage(commandBuffer, stagingBuffer, g_cloudBaseNoiseImage,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, mipLevels,
                         copies.data());
  barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);
  check(vkEndCommandBuffer(commandBuffer),
        "cloud base noise command end failed");
  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount = 1u;
  submit.pCommandBuffers = &commandBuffer;
  check(vkQueueSubmit(g_queue, 1u, &submit, VK_NULL_HANDLE),
        "cloud base noise submit failed");
  check(vkQueueWaitIdle(g_queue), "cloud base noise upload wait failed");
  vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &commandBuffer);
  vkDestroyBuffer(g_device, stagingBuffer, nullptr);
  vkFreeMemory(g_device, stagingMemory, nullptr);

  VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  viewInfo.image = g_cloudBaseNoiseImage;
  viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
  viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  viewInfo.subresourceRange.levelCount = mipLevels;
  viewInfo.subresourceRange.layerCount = 1u;
  check(vkCreateImageView(g_device, &viewInfo, nullptr, &g_cloudBaseNoiseView),
        "cloud base noise view create failed");

  VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  samplerInfo.magFilter = VK_FILTER_LINEAR;
  samplerInfo.minFilter = VK_FILTER_LINEAR;
  samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
  samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  samplerInfo.minLod = 0.0f;
  samplerInfo.maxLod = static_cast<float>(mipLevels - 1u);
  check(vkCreateSampler(g_device, &samplerInfo, nullptr,
                        &g_cloudBaseNoiseSampler),
        "cloud base noise sampler create failed");

  RTLog("[CLOUD NOISE] 64x64 base coverage noise uploaded (" +
        std::to_string(mipLevels) + " levels)");
}
void destroyCloudBaseNoiseResources() {
  if (g_cloudBaseNoiseSampler)
    vkDestroySampler(g_device, g_cloudBaseNoiseSampler, nullptr);
  if (g_cloudBaseNoiseView)
    vkDestroyImageView(g_device, g_cloudBaseNoiseView, nullptr);
  if (g_cloudBaseNoiseImage)
    vkDestroyImage(g_device, g_cloudBaseNoiseImage, nullptr);
  if (g_cloudBaseNoiseMemory)
    vkFreeMemory(g_device, g_cloudBaseNoiseMemory, nullptr);
  g_cloudBaseNoiseSampler = VK_NULL_HANDLE;
  g_cloudBaseNoiseView = VK_NULL_HANDLE;
  g_cloudBaseNoiseImage = VK_NULL_HANDLE;
  g_cloudBaseNoiseMemory = VK_NULL_HANDLE;
}

// -------------------------------------------------------------------------
// 体积云 v3的四张资产
//
// 与 v2 的资产**不是同一套语义**：这里的 128³ 形状体是
// r = Perlin-Worley、g/b/a = 三级 Worley FBM，
// 32³ 细节体是三级 Worley（:549-554），天气图 r=覆盖度/g=云型（:520-537）。
// 因此 v3 不能复用 v2 的 3D 纹理绑定，必须走独立视图。
// -------------------------------------------------------------------------
std::vector<uint8_t> readCloudV3Asset(const char *relativePath,
                                      size_t expectedBytes) {
  std::vector<uint8_t> data;
  const std::string resolved = ResolveRTXRuntimePath(relativePath);
  FILE *file =
      std::fopen(resolved.empty() ? relativePath : resolved.c_str(), "rb");
  if (!file) {
    return data;
  }
  data.resize(expectedBytes);
  const size_t got = std::fread(data.data(), 1u, expectedBytes, file);
  std::fclose(file);
  if (got != expectedBytes) {
    data.clear();
  }
  return data;
}
VkSampler createCloudV3Sampler() {
  VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  samplerInfo.magFilter = VK_FILTER_LINEAR;
  samplerInfo.minFilter = VK_FILTER_LINEAR;
  samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
  samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  samplerInfo.minLod = 0.0f;
  samplerInfo.maxLod = 0.0f;
  VkSampler sampler = VK_NULL_HANDLE;
  check(vkCreateSampler(g_device, &samplerInfo, nullptr, &sampler),
        "cloud v3 sampler create failed");
  return sampler;
}
void uploadCloudV3Image(VkImageType imageType, uint32_t width, uint32_t height,
                        uint32_t depth, const std::vector<uint8_t> &pixels,
                        VkImage &image, VkDeviceMemory &memory,
                        VkImageView &view, VkSampler &sampler) {
  VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  imageInfo.imageType = imageType;
  imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  imageInfo.extent = {width, height,
                      imageType == VK_IMAGE_TYPE_3D ? depth : 1u};
  imageInfo.mipLevels = 1u;
  imageInfo.arrayLayers = 1u;
  imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
  imageInfo.usage =
      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  check(vkCreateImage(g_device, &imageInfo, nullptr, &image),
        "cloud v3 image create failed");

  VkMemoryRequirements requirements{};
  vkGetImageMemoryRequirements(g_device, image, &requirements);
  VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  allocation.allocationSize = requirements.size;
  allocation.memoryTypeIndex =
      findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(g_device, &allocation, nullptr, &memory),
        "cloud v3 memory failed");
  check(vkBindImageMemory(g_device, image, memory, 0u), "cloud v3 bind failed");

  VkBuffer stagingBuffer = VK_NULL_HANDLE;
  VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
  createBuffer(g_device, g_physicalDevice,
               static_cast<VkDeviceSize>(pixels.size()),
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
               stagingBuffer, stagingMemory);
  void *mapped = nullptr;
  check(vkMapMemory(g_device, stagingMemory, 0u,
                    static_cast<VkDeviceSize>(pixels.size()), 0u, &mapped),
        "cloud v3 staging map failed");
  std::memcpy(mapped, pixels.data(), pixels.size());
  vkUnmapMemory(g_device, stagingMemory);

  VkCommandBufferAllocateInfo commandAllocation{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  commandAllocation.commandPool = g_rtCommandPool;
  commandAllocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  commandAllocation.commandBufferCount = 1u;
  VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
  check(vkAllocateCommandBuffers(g_device, &commandAllocation, &commandBuffer),
        "cloud v3 command failed");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(commandBuffer, &begin), "cloud v3 begin failed");

  VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  barrier.subresourceRange.levelCount = 1u;
  barrier.subresourceRange.layerCount = 1u;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                       nullptr, 1u, &barrier);

  VkBufferImageCopy copy{};
  copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  copy.imageSubresource.layerCount = 1u;
  copy.imageExtent = imageInfo.extent;
  vkCmdCopyBufferToImage(commandBuffer, stagingBuffer, image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &copy);

  barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);

  check(vkEndCommandBuffer(commandBuffer), "cloud v3 end failed");
  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount = 1u;
  submit.pCommandBuffers = &commandBuffer;
  check(vkQueueSubmit(g_queue, 1u, &submit, VK_NULL_HANDLE),
        "cloud v3 submit failed");
  check(vkQueueWaitIdle(g_queue), "cloud v3 upload wait failed");
  vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &commandBuffer);
  vkDestroyBuffer(g_device, stagingBuffer, nullptr);
  vkFreeMemory(g_device, stagingMemory, nullptr);

  VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  viewInfo.image = image;
  viewInfo.viewType = imageType == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                                                    : VK_IMAGE_VIEW_TYPE_2D;
  viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  viewInfo.subresourceRange.levelCount = 1u;
  viewInfo.subresourceRange.layerCount = 1u;
  check(vkCreateImageView(g_device, &viewInfo, nullptr, &view),
        "cloud v3 view failed");
  sampler = createCloudV3Sampler();
}

void uploadCloudDynamic3DImageWithMips(uint32_t width, uint32_t height,
                                   uint32_t depth, uint32_t mipLevels,
                                   const std::vector<uint8_t> &pixels,
                                   VkImage &image, VkDeviceMemory &memory,
                                   VkImageView &view, VkSampler &sampler) {
  VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  imageInfo.imageType = VK_IMAGE_TYPE_3D;
  imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  imageInfo.extent = {width, height, depth};
  imageInfo.mipLevels = mipLevels;
  imageInfo.arrayLayers = 1u;
  imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
  imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    VK_IMAGE_USAGE_SAMPLED_BIT;
  imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  check(vkCreateImage(g_device, &imageInfo, nullptr, &image),
        "cloud dynamic 3d image create failed");

  VkMemoryRequirements requirements{};
  vkGetImageMemoryRequirements(g_device, image, &requirements);
  VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  allocation.allocationSize = requirements.size;
  allocation.memoryTypeIndex =
      findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(g_device, &allocation, nullptr, &memory),
        "cloud dynamic 3d memory failed");
  check(vkBindImageMemory(g_device, image, memory, 0u),
        "cloud dynamic 3d bind failed");

  VkBuffer stagingBuffer = VK_NULL_HANDLE;
  VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
  createBuffer(g_device, g_physicalDevice,
               static_cast<VkDeviceSize>(pixels.size()),
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
               stagingBuffer, stagingMemory);
  void *mapped = nullptr;
  check(vkMapMemory(g_device, stagingMemory, 0u,
                    static_cast<VkDeviceSize>(pixels.size()), 0u, &mapped),
        "cloud dynamic staging map failed");
  std::memcpy(mapped, pixels.data(), pixels.size());
  vkUnmapMemory(g_device, stagingMemory);

  VkCommandBufferAllocateInfo commandAllocation{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  commandAllocation.commandPool = g_rtCommandPool;
  commandAllocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  commandAllocation.commandBufferCount = 1u;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  check(vkAllocateCommandBuffers(g_device, &commandAllocation, &cmd),
        "cloud dynamic cmd failed");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd, &begin), "cloud dynamic begin failed");

  VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  barrier.subresourceRange.layerCount = 1u;
  barrier.subresourceRange.baseMipLevel = 0u;
  barrier.subresourceRange.levelCount = mipLevels;
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.srcAccessMask = 0u;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                       nullptr, 1u, &barrier);

  VkBufferImageCopy copy{};
  copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
  copy.imageExtent = {width, height, depth};
  vkCmdCopyBufferToImage(cmd, stagingBuffer, image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &copy);

  int32_t mipW = static_cast<int32_t>(width);
  int32_t mipH = static_cast<int32_t>(height);
  int32_t mipD = static_cast<int32_t>(depth);
  for (uint32_t i = 1u; i < mipLevels; ++i) {
    barrier.subresourceRange.baseMipLevel = i - 1u;
    barrier.subresourceRange.levelCount = 1u;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                         nullptr, 1u, &barrier);

    const int32_t nextW = std::max(1, mipW / 2);
    const int32_t nextH = std::max(1, mipH / 2);
    const int32_t nextD = std::max(1, mipD / 2);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1u, 0u, 1u};
    blit.srcOffsets[1] = {mipW, mipH, mipD};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0u, 1u};
    blit.dstOffsets[1] = {nextW, nextH, nextD};
    vkCmdBlitImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &blit,
                   VK_FILTER_LINEAR);

    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 1u, &barrier);
    mipW = nextW;
    mipH = nextH;
    mipD = nextD;
  }

  barrier.subresourceRange.baseMipLevel = mipLevels - 1u;
  barrier.subresourceRange.levelCount = 1u;
  barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);

  check(vkEndCommandBuffer(cmd), "cloud dynamic end failed");
  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount = 1u;
  submit.pCommandBuffers = &cmd;
  check(vkQueueSubmit(g_queue, 1u, &submit, VK_NULL_HANDLE),
        "cloud dynamic submit failed");
  check(vkQueueWaitIdle(g_queue), "cloud dynamic wait failed");
  vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &cmd);
  vkDestroyBuffer(g_device, stagingBuffer, nullptr);
  vkFreeMemory(g_device, stagingMemory, nullptr);

  VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  viewInfo.image = image;
  viewInfo.viewType = VK_IMAGE_VIEW_TYPE_3D;
  viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  viewInfo.subresourceRange.levelCount = mipLevels;
  viewInfo.subresourceRange.layerCount = 1u;
  check(vkCreateImageView(g_device, &viewInfo, nullptr, &view),
        "cloud dynamic view failed");

  VkSamplerCreateInfo sampInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sampInfo.magFilter = VK_FILTER_LINEAR;
  sampInfo.minFilter = VK_FILTER_LINEAR;
  sampInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
  sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  sampInfo.maxLod = static_cast<float>(mipLevels - 1u);
  check(vkCreateSampler(g_device, &sampInfo, nullptr, &sampler),
        "cloud dynamic sampler failed");
}

void uploadCloudDynamic2DImageWithMips(uint32_t width, uint32_t height,
                                   uint32_t mipLevels,
                                   const std::vector<uint8_t> &pixels,
                                   VkImage &image, VkDeviceMemory &memory,
                                   VkImageView &view, VkSampler &sampler) {
  VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  imageInfo.imageType = VK_IMAGE_TYPE_2D;
  imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  imageInfo.extent = {width, height, 1u};
  imageInfo.mipLevels = mipLevels;
  imageInfo.arrayLayers = 1u;
  imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
  imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    VK_IMAGE_USAGE_SAMPLED_BIT;
  imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  check(vkCreateImage(g_device, &imageInfo, nullptr, &image),
        "cloud dynamic 2d image create failed");

  VkMemoryRequirements requirements{};
  vkGetImageMemoryRequirements(g_device, image, &requirements);
  VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  allocation.allocationSize = requirements.size;
  allocation.memoryTypeIndex =
      findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(g_device, &allocation, nullptr, &memory),
        "cloud dynamic 2d memory failed");
  check(vkBindImageMemory(g_device, image, memory, 0u),
        "cloud dynamic 2d bind failed");

  VkBuffer stagingBuffer = VK_NULL_HANDLE;
  VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
  createBuffer(g_device, g_physicalDevice,
               static_cast<VkDeviceSize>(pixels.size()),
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
               stagingBuffer, stagingMemory);
  void *mapped = nullptr;
  check(vkMapMemory(g_device, stagingMemory, 0u,
                    static_cast<VkDeviceSize>(pixels.size()), 0u, &mapped),
        "cloud dynamic 2d staging map failed");
  std::memcpy(mapped, pixels.data(), pixels.size());
  vkUnmapMemory(g_device, stagingMemory);

  VkCommandBufferAllocateInfo commandAllocation{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  commandAllocation.commandPool = g_rtCommandPool;
  commandAllocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  commandAllocation.commandBufferCount = 1u;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  check(vkAllocateCommandBuffers(g_device, &commandAllocation, &cmd),
        "cloud dynamic 2d cmd failed");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd, &begin), "cloud dynamic 2d begin failed");

  VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  barrier.subresourceRange.layerCount = 1u;
  barrier.subresourceRange.baseMipLevel = 0u;
  barrier.subresourceRange.levelCount = mipLevels;
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.srcAccessMask = 0u;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                       nullptr, 1u, &barrier);

  VkBufferImageCopy copy{};
  copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
  copy.imageExtent = {width, height, 1u};
  vkCmdCopyBufferToImage(cmd, stagingBuffer, image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &copy);

  int32_t mipW = static_cast<int32_t>(width);
  int32_t mipH = static_cast<int32_t>(height);
  for (uint32_t i = 1u; i < mipLevels; ++i) {
    barrier.subresourceRange.baseMipLevel = i - 1u;
    barrier.subresourceRange.levelCount = 1u;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                         nullptr, 1u, &barrier);

    const int32_t nextW = std::max(1, mipW / 2);
    const int32_t nextH = std::max(1, mipH / 2);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1u, 0u, 1u};
    blit.srcOffsets[1] = {mipW, mipH, 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0u, 1u};
    blit.dstOffsets[1] = {nextW, nextH, 1};
    vkCmdBlitImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &blit,
                   VK_FILTER_LINEAR);

    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 1u, &barrier);
    mipW = nextW;
    mipH = nextH;
  }

  barrier.subresourceRange.baseMipLevel = mipLevels - 1u;
  barrier.subresourceRange.levelCount = 1u;
  barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);

  check(vkEndCommandBuffer(cmd), "cloud dynamic 2d end failed");
  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount = 1u;
  submit.pCommandBuffers = &cmd;
  check(vkQueueSubmit(g_queue, 1u, &submit, VK_NULL_HANDLE),
        "cloud dynamic 2d submit failed");
  check(vkQueueWaitIdle(g_queue), "cloud dynamic 2d wait failed");
  vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &cmd);
  vkDestroyBuffer(g_device, stagingBuffer, nullptr);
  vkFreeMemory(g_device, stagingMemory, nullptr);

  VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  viewInfo.image = image;
  viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
  viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
  viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  viewInfo.subresourceRange.levelCount = mipLevels;
  viewInfo.subresourceRange.layerCount = 1u;
  check(vkCreateImageView(g_device, &viewInfo, nullptr, &view),
        "cloud dynamic 2d view failed");

  VkSamplerCreateInfo sampInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sampInfo.magFilter = VK_FILTER_LINEAR;
  sampInfo.minFilter = VK_FILTER_LINEAR;
  sampInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
  sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  sampInfo.maxLod = static_cast<float>(mipLevels - 1u);
  check(vkCreateSampler(g_device, &sampInfo, nullptr, &sampler),
        "cloud dynamic 2d sampler failed");
}

void uploadEarth2DImageWithMips(uint32_t width, uint32_t height,
                                VkFormat format, const uint8_t *pixels,
                                size_t pixelBytes, VkImage &image,
                                VkDeviceMemory &memory, VkImageView &view,
                                VkSampler &sampler) {
  uint32_t mipLevels = 1u;
  uint32_t maxDim = std::max(width, height);
  while (maxDim > 1u) {
    maxDim >>= 1u;
    ++mipLevels;
  }

  VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  imageInfo.imageType = VK_IMAGE_TYPE_2D;
  imageInfo.format = format;
  imageInfo.extent = {width, height, 1u};
  imageInfo.mipLevels = mipLevels;
  imageInfo.arrayLayers = 1u;
  imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
  imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    VK_IMAGE_USAGE_SAMPLED_BIT;
  imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  check(vkCreateImage(g_device, &imageInfo, nullptr, &image),
        "earth 8k 2d image create failed");

  VkMemoryRequirements requirements{};
  vkGetImageMemoryRequirements(g_device, image, &requirements);
  VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  allocation.allocationSize = requirements.size;
  allocation.memoryTypeIndex =
      findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(g_device, &allocation, nullptr, &memory),
        "earth 8k 2d memory failed");
  check(vkBindImageMemory(g_device, image, memory, 0u),
        "earth 8k 2d bind failed");

  VkBuffer stagingBuffer = VK_NULL_HANDLE;
  VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
  createBuffer(g_device, g_physicalDevice,
               static_cast<VkDeviceSize>(pixelBytes),
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
               stagingBuffer, stagingMemory);
  void *mapped = nullptr;
  check(vkMapMemory(g_device, stagingMemory, 0u,
                    static_cast<VkDeviceSize>(pixelBytes), 0u, &mapped),
        "earth 8k staging map failed");
  std::memcpy(mapped, pixels, pixelBytes);
  vkUnmapMemory(g_device, stagingMemory);

  VkCommandBufferAllocateInfo commandAllocation{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  commandAllocation.commandPool = g_rtCommandPool;
  commandAllocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  commandAllocation.commandBufferCount = 1u;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  check(vkAllocateCommandBuffers(g_device, &commandAllocation, &cmd),
        "earth 8k cmd failed");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd, &begin), "earth 8k begin failed");

  VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  barrier.subresourceRange.layerCount = 1u;
  barrier.subresourceRange.baseMipLevel = 0u;
  barrier.subresourceRange.levelCount = mipLevels;
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.srcAccessMask = 0u;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                       nullptr, 1u, &barrier);

  VkBufferImageCopy copy{};
  copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
  copy.imageExtent = {width, height, 1u};
  vkCmdCopyBufferToImage(cmd, stagingBuffer, image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &copy);

  int32_t mipW = static_cast<int32_t>(width);
  int32_t mipH = static_cast<int32_t>(height);
  for (uint32_t i = 1u; i < mipLevels; ++i) {
    barrier.subresourceRange.baseMipLevel = i - 1u;
    barrier.subresourceRange.levelCount = 1u;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                         nullptr, 1u, &barrier);

    const int32_t nextW = std::max(1, mipW / 2);
    const int32_t nextH = std::max(1, mipH / 2);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1u, 0u, 1u};
    blit.srcOffsets[1] = {mipW, mipH, 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0u, 1u};
    blit.dstOffsets[1] = {nextW, nextH, 1};
    vkCmdBlitImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &blit,
                   VK_FILTER_LINEAR);

    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 1u, &barrier);
    mipW = nextW;
    mipH = nextH;
  }

  barrier.subresourceRange.baseMipLevel = mipLevels - 1u;
  barrier.subresourceRange.levelCount = 1u;
  barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);

  check(vkEndCommandBuffer(cmd), "earth 8k end failed");
  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount = 1u;
  submit.pCommandBuffers = &cmd;
  check(vkQueueSubmit(g_queue, 1u, &submit, VK_NULL_HANDLE),
        "earth 8k submit failed");
  check(vkQueueWaitIdle(g_queue), "earth 8k wait failed");
  vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &cmd);
  vkDestroyBuffer(g_device, stagingBuffer, nullptr);
  vkFreeMemory(g_device, stagingMemory, nullptr);

  VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  viewInfo.image = image;
  viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
  viewInfo.format = format;
  viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  viewInfo.subresourceRange.levelCount = mipLevels;
  viewInfo.subresourceRange.layerCount = 1u;
  check(vkCreateImageView(g_device, &viewInfo, nullptr, &view),
        "earth 8k view failed");

  VkSamplerCreateInfo sampInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sampInfo.magFilter = VK_FILTER_LINEAR;
  sampInfo.minFilter = VK_FILTER_LINEAR;
  sampInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
  sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampInfo.anisotropyEnable = VK_FALSE;
  sampInfo.maxAnisotropy = 1.0f;
  sampInfo.maxLod = static_cast<float>(mipLevels - 1u);
  check(vkCreateSampler(g_device, &sampInfo, nullptr, &sampler),
        "earth 8k sampler failed");
}

bool ensureEarthOrbitalTextures() {
  if (g_earthTexturesLoaded && g_earthSurfaceView != VK_NULL_HANDLE &&
      g_earthCloudView != VK_NULL_HANDLE) {
    return true;
  }
  if (g_earthTexturesFailed || g_device == VK_NULL_HANDLE) {
    return false;
  }
  auto readAll = [](const char *rel) -> std::vector<uint8_t> {
    const std::string candidates[3] = {
        ResolveRTXRuntimePath(rel),
        std::string("run/") + rel,
        std::string("src/main/resources/") + rel,
    };
    for (const std::string &p : candidates) {
      std::ifstream f(p, std::ios::binary | std::ios::ate);
      if (!f.good())
        continue;
      const std::streamsize sz = f.tellg();
      if (sz <= 0)
        continue;
      f.seekg(0, std::ios::beg);
      std::vector<uint8_t> buf(static_cast<size_t>(sz));
      if (f.read(reinterpret_cast<char *>(buf.data()), sz)) {
        return buf;
      }
    }
    return {};
  };

  try {
    const std::vector<uint8_t> dayJpg = readAll("shaders/earth/earth_day_8k.jpg");
    const std::vector<uint8_t> cldJpg = readAll("shaders/earth/earth_clouds_8k.jpg");
    const std::vector<uint8_t> ngtJpg = readAll("shaders/earth/earth_night_8k.jpg");
    if (dayJpg.empty() || cldJpg.empty()) {
      RTLog("[EARTH 8K] assets not found in shaders/earth/, skipping orbital NASA textures");
      g_earthTexturesFailed = true;
      return false;
    }

    int dw = 0, dh = 0, dc = 0;
    stbi_uc *dayRgba = stbi_load_from_memory(
        dayJpg.data(), static_cast<int>(dayJpg.size()), &dw, &dh, &dc, 4);
    if (!dayRgba || dw <= 0 || dh <= 0) {
      if (dayRgba)
        stbi_image_free(dayRgba);
      g_earthTexturesFailed = true;
      return false;
    }

    // Pack NASA Black Marble night city lights into alpha channel of earthSurfaceTex
    if (!ngtJpg.empty()) {
      int nw = 0, nh = 0, nc = 0;
      stbi_uc *ngtGray = stbi_load_from_memory(
          ngtJpg.data(), static_cast<int>(ngtJpg.size()), &nw, &nh, &nc, 1);
      if (ngtGray && nw == dw && nh == dh) {
        const size_t nPix = static_cast<size_t>(dw) * static_cast<size_t>(dh);
        for (size_t i = 0u; i < nPix; ++i) {
          dayRgba[i * 4u + 3u] = ngtGray[i];
        }
      } else {
        const size_t nPix = static_cast<size_t>(dw) * static_cast<size_t>(dh);
        for (size_t i = 0u; i < nPix; ++i) {
          dayRgba[i * 4u + 3u] = 0u;
        }
      }
      if (ngtGray)
        stbi_image_free(ngtGray);
    }

    uploadEarth2DImageWithMips(
        static_cast<uint32_t>(dw), static_cast<uint32_t>(dh),
        VK_FORMAT_R8G8B8A8_UNORM, dayRgba,
        static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4u,
        g_earthSurfaceImage, g_earthSurfaceMemory, g_earthSurfaceView,
        g_earthSurfaceSampler);
    stbi_image_free(dayRgba);

    int cw = 0, ch = 0, cc = 0;
    stbi_uc *cldGray = stbi_load_from_memory(
        cldJpg.data(), static_cast<int>(cldJpg.size()), &cw, &ch, &cc, 1);
    if (!cldGray || cw <= 0 || ch <= 0) {
      if (cldGray)
        stbi_image_free(cldGray);
      g_earthTexturesFailed = true;
      return false;
    }

    uploadEarth2DImageWithMips(
        static_cast<uint32_t>(cw), static_cast<uint32_t>(ch),
        VK_FORMAT_R8_UNORM, cldGray,
        static_cast<size_t>(cw) * static_cast<size_t>(ch),
        g_earthCloudImage, g_earthCloudMemory, g_earthCloudView,
        g_earthCloudSampler);
    stbi_image_free(cldGray);

    g_earthTexturesLoaded = true;
    RTLogFlushed("[EARTH 8K] loaded NASA surface " + std::to_string(dw) + "x" +
                 std::to_string(dh) + " (RGBA8+BlackMarble) + clouds " +
                 std::to_string(cw) + "x" + std::to_string(ch) + " (R8)");
    return true;
  } catch (const std::exception &e) {
    RTLog(std::string("[EARTH 8K] load error: ") + e.what());
    g_earthTexturesFailed = true;
    return false;
  }
}

bool ensureCloudDynamicResources() {
  if (g_cloudDynamicFormationView != VK_NULL_HANDLE &&
      g_cloudDynamicCellsView != VK_NULL_HANDLE &&
      g_cloudDynamicProfile2dView != VK_NULL_HANDLE &&
      g_cloudWeatherNeuralWeightsDynamicBuffer != VK_NULL_HANDLE &&
      g_cloudNeuralMsWeightsDynamicBuffer != VK_NULL_HANDLE) {
    return true;
  }
  if (g_cloudDynamicLoadFailed || g_device == VK_NULL_HANDLE) {
    return false;
  }
  try {
    auto readBin = [](const char *rel,
                      size_t expectedBytes) -> std::vector<uint8_t> {
      const std::string p0 = ResolveRTXRuntimePath(rel);
      std::ifstream f(p0, std::ios::binary);
      if (!f.good()) {
        const std::string p1 = std::string("run/") + rel;
        f.open(p1, std::ios::binary);
      }
      if (!f.good()) {
        return {};
      }
      std::vector<uint8_t> buf(expectedBytes);
      f.read(reinterpret_cast<char *>(buf.data()), expectedBytes);
      if (!f) {
        return {};
      }
      return buf;
    };

    // Legacy texture filenames only. The active mode is dynamic sky.
    const std::vector<uint8_t> formBytes =
        readBin("shaders/uds/uds_formation_256x256x128_rgba8.bin",
                256u * 256u * 128u * 4u);
    const std::vector<uint8_t> cellsBytes = readBin(
        "shaders/uds/uds_cells_128x128x128_rgba8.bin", 128u * 128u * 128u * 4u);
    if (formBytes.empty() || cellsBytes.empty()) {
      RTLog("[CLOUD DYNAMIC] failed to load assets, falling back to Orion");
      g_cloudDynamicLoadFailed = true;
      return false;
    }

    if (g_cloudDynamicFormationView == VK_NULL_HANDLE) {
      uploadCloudDynamic3DImageWithMips(
          256u, 256u, 128u, 5u, formBytes, g_cloudDynamicFormationImage,
          g_cloudDynamicFormationMemory, g_cloudDynamicFormationView,
          g_cloudDynamicFormationSampler);
    }
    if (g_cloudDynamicProfile2dView == VK_NULL_HANDLE) {
      // 2026-12-10 Round 2B #2: 将 formation 3D 纹理 z=16/64/112 切片的 alpha
      // 打包为 256x256 RGBA8 2D LUT（256 KB，常驻 L1/L2），把 3 次 32 MB 3D
      // 随机采样降为 1 次 2D 采样（与 dynamicSampleCloudProfile 逐位等价）。
      std::vector<uint8_t> profile2dBytes(256u * 256u * 4u, 255u);
      constexpr size_t kSliceStride = 256u * 256u * 4u;
      const size_t off16 = 16u * kSliceStride;
      const size_t off64 = 64u * kSliceStride;
      const size_t off112 = 112u * kSliceStride;
      for (size_t i = 0u; i < 256u * 256u; ++i) {
        const size_t p4 = i * 4u;
        profile2dBytes[p4 + 0u] = formBytes[off16 + p4 + 3u];
        profile2dBytes[p4 + 1u] = formBytes[off64 + p4 + 3u];
        profile2dBytes[p4 + 2u] = formBytes[off112 + p4 + 3u];
        profile2dBytes[p4 + 3u] = 255u;
      }
      uploadCloudDynamic2DImageWithMips(
          256u, 256u, 1u, profile2dBytes, g_cloudDynamicProfile2dImage,
          g_cloudDynamicProfile2dMemory, g_cloudDynamicProfile2dView,
          g_cloudDynamicProfile2dSampler);
    }
    if (g_cloudDynamicCellsView == VK_NULL_HANDLE) {
      uploadCloudDynamic3DImageWithMips(
          128u, 128u, 128u, 4u, cellsBytes, g_cloudDynamicCellsImage,
          g_cloudDynamicCellsMemory, g_cloudDynamicCellsView, g_cloudDynamicCellsSampler);
    }
    if (g_cloudDynamic2dPackView == VK_NULL_HANDLE) {
      const std::vector<uint8_t> pack2dBytes =
          readBin("shaders/uds/uds_2d_pack_1024_rgba8.bin", 1024u * 1024u * 4u);
      if (!pack2dBytes.empty()) {
        uploadCloudDynamic2DImageWithMips(
            1024u, 1024u, 6u, pack2dBytes, g_cloudDynamic2dPackImage,
            g_cloudDynamic2dPackMemory, g_cloudDynamic2dPackView,
            g_cloudDynamic2dPackSampler);
      }
    }
    if (g_cloudWeatherNeuralWeightsDynamicBuffer == VK_NULL_HANDLE) {
      const CloudWeatherNeuralWeightsDynamicUbo wDynamic =
          getTrainedDynamicWeatherNeuralWeights();
      uploadDeviceLocalBufferOnce(&wDynamic,
                                  sizeof(CloudWeatherNeuralWeightsDynamicUbo),
                                  VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                  g_cloudWeatherNeuralWeightsDynamicBuffer,
                                  g_cloudWeatherNeuralWeightsDynamicMemory);
    }
    if (g_cloudNeuralMsWeightsDynamicBuffer == VK_NULL_HANDLE) {
      const CloudFroxelNeuralWeightsDynamicUbo fDynamic =
          getTrainedDynamicFroxelNeuralWeights();
      uploadDeviceLocalBufferOnce(&fDynamic, sizeof(CloudFroxelNeuralWeightsDynamicUbo),
                                  VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                  g_cloudNeuralMsWeightsDynamicBuffer,
                                  g_cloudNeuralMsWeightsDynamicMemory);
    }
    RTLog("[CLOUD DYNAMIC] 3D textures + neural weights ready");
    return true;
  } catch (const std::exception &e) {
    RTLog(std::string(
              "[CLOUD DYNAMIC] failed to load assets, falling back to Orion: ") +
          e.what());
    g_cloudDynamicLoadFailed = true;
    return false;
  } catch (...) {
    RTLog("[CLOUD DYNAMIC] failed to load assets, falling back to Orion");
    g_cloudDynamicLoadFailed = true;
    return false;
  }
}
void createCloudV3Resources() {
  if (g_cloudV3ShapeImage != VK_NULL_HANDLE) {
    return;
  }

  const std::vector<uint8_t> shape =
      readCloudV3Asset("cloud_v3_shape_128.rgba8", 128u * 128u * 128u * 4u);
  const std::vector<uint8_t> detail =
      readCloudV3Asset("cloud_v3_detail_32.rgba8", 32u * 32u * 32u * 4u);
  const std::vector<uint8_t> curl =
      readCloudV3Asset("cloud_v3_curl_128.rgba8", 128u * 128u * 4u);
  const std::vector<uint8_t> weather =
      readCloudV3Asset("cloud_v3_weather_512.rgba8", 512u * 512u * 4u);

  if (shape.empty() || detail.empty() || curl.empty() || weather.empty()) {
    RTLog("[CLOUD V3] v3 assets missing -> v3 unavailable "
          "(run tools/make_cloud_v3_assets.py)");
    return;
  }

  uploadCloudV3Image(VK_IMAGE_TYPE_3D, 128u, 128u, 128u, shape,
                     g_cloudV3ShapeImage, g_cloudV3ShapeMemory,
                     g_cloudV3ShapeView, g_cloudV3ShapeSampler);
  uploadCloudV3Image(VK_IMAGE_TYPE_3D, 32u, 32u, 32u, detail,
                     g_cloudV3DetailImage, g_cloudV3DetailMemory,
                     g_cloudV3DetailView, g_cloudV3DetailSampler);
  uploadCloudV3Image(VK_IMAGE_TYPE_2D, 128u, 128u, 1u, curl, g_cloudV3CurlImage,
                     g_cloudV3CurlMemory, g_cloudV3CurlView,
                     g_cloudV3CurlSampler);
  uploadCloudV3Image(VK_IMAGE_TYPE_2D, 512u, 512u, 1u, weather,
                     g_cloudV3WeatherImage, g_cloudV3WeatherMemory,
                     g_cloudV3WeatherView, g_cloudV3WeatherSampler);

  RTLog("[CLOUD V3] v3 assets uploaded (128^3 shape / 32^3 detail / 128^2 curl "
        "/ 512^2 weather)");
}

// -------------------------------------------------------------------------
// 体积云 v4 资源：建两张图 + 用 cloud_bevy_noise.comp 烘焙一次
// -------------------------------------------------------------------------
// 2026-10-18 诊断：C++ 的 stdout/stderr 不进 latest.log，只能写文件。
// CWD 是 run/，所以这个文件出现在 run/cloud_v4_debug.log。
void cloudV4DebugLog(const char *text) {
  if (FILE *file = std::fopen("cloud_v4_debug.log", "a")) {
    std::fprintf(file, "%s\n", text);
    std::fclose(file);
  }
}

// 体积云模型选择（2026-10-25）：缺省 = v5（Schneider 重写版）；
// 环境变量 ORION_CLOUD_MODEL=ue 回退 v4 的 UE 风格实现（渲染与烘焙都回）。
// 只在进程启动时读一次；运行期切换不支持（烘焙资产不同）。
int cloudModelRequested() { return 0; }
void createCloudV4Resources() {
  {
    static const bool skipCloudV4 = [] {
      std::ifstream marker(ResolveRTXRuntimePath("skip_cloud_v4.flag"));
      return marker.good();
    }();
    if (skipCloudV4) {
      cloudV4DebugLog("SKIPPED by skip_cloud_v4.flag");
      return;
    }
  }
  cloudV4DebugLog("enter createCloudV4Resources");
  if (g_cloudV4AtlasImage != VK_NULL_HANDLE) {
    return;
  }

  VkImageCreateInfo atlasInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  atlasInfo.imageType = VK_IMAGE_TYPE_2D;
  atlasInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
  atlasInfo.extent = {CLOUD_V4_ATLAS_SIZE, CLOUD_V4_ATLAS_SIZE, 1u};
  atlasInfo.mipLevels = 1u;
  atlasInfo.arrayLayers = 1u;
  atlasInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  atlasInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
  atlasInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  atlasInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  check(vkCreateImage(g_device, &atlasInfo, nullptr, &g_cloudV4AtlasImage),
        "cloud v4 atlas create failed");

  VkImageCreateInfo worleyInfo = atlasInfo;
  worleyInfo.imageType = VK_IMAGE_TYPE_3D;
  worleyInfo.extent = {CLOUD_V4_WORLEY_SIZE, CLOUD_V4_WORLEY_SIZE,
                       CLOUD_V4_WORLEY_SIZE};
  worleyInfo.mipLevels = CLOUD_V4_WORLEY_MIPS;
  worleyInfo.usage = atlasInfo.usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  check(vkCreateImage(g_device, &worleyInfo, nullptr, &g_cloudV4WorleyImage),
        "cloud v4 worley create failed");

  VkImageCreateInfo baseInfo = atlasInfo;
  baseInfo.imageType = VK_IMAGE_TYPE_3D;
  baseInfo.extent = {CLOUD_V4_BASE_SIZE, CLOUD_V4_BASE_SIZE,
                     CLOUD_V4_BASE_SIZE};
  baseInfo.mipLevels = CLOUD_V4_BASE_MIPS;
  baseInfo.usage = atlasInfo.usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  check(vkCreateImage(g_device, &baseInfo, nullptr, &g_cloudV4BaseImage),
        "cloud v4 base volume create failed");

  VkImageCreateInfo shapeInfo = atlasInfo;
  shapeInfo.imageType = VK_IMAGE_TYPE_3D;
  shapeInfo.extent = {CLOUD_V4_SHAPE_SIZE, CLOUD_V4_SHAPE_SIZE,
                      CLOUD_V4_SHAPE_SIZE};
  check(vkCreateImage(g_device, &shapeInfo, nullptr, &g_cloudV4ShapeImage),
        "cloud v4 shape volume create failed");

  auto allocate = [](VkImage image, VkDeviceMemory &memory) {
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(g_device, image, &requirements);
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex =
        findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(g_device, &allocation, nullptr, &memory),
          "cloud v4 memory failed");
    check(vkBindImageMemory(g_device, image, memory, 0u),
          "cloud v4 bind failed");
  };
  allocate(g_cloudV4AtlasImage, g_cloudV4AtlasMemory);
  allocate(g_cloudV4WorleyImage, g_cloudV4WorleyMemory);
  allocate(g_cloudV4BaseImage, g_cloudV4BaseMemory);
  allocate(g_cloudV4ShapeImage, g_cloudV4ShapeMemory);

  VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  viewInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
  viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  viewInfo.subresourceRange.levelCount = 1u;
  viewInfo.subresourceRange.layerCount = 1u;
  viewInfo.image = g_cloudV4AtlasImage;
  viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
  check(vkCreateImageView(g_device, &viewInfo, nullptr, &g_cloudV4AtlasView),
        "cloud v4 atlas view failed");
  viewInfo.image = g_cloudV4WorleyImage;
  viewInfo.viewType = VK_IMAGE_VIEW_TYPE_3D;
  viewInfo.subresourceRange.levelCount = CLOUD_V4_WORLEY_MIPS;
  check(vkCreateImageView(g_device, &viewInfo, nullptr, &g_cloudV4WorleyView),
        "cloud v4 worley view failed");
  viewInfo.image = g_cloudV4BaseImage;
  viewInfo.subresourceRange.levelCount = CLOUD_V4_BASE_MIPS;
  check(vkCreateImageView(g_device, &viewInfo, nullptr, &g_cloudV4BaseView),
        "cloud v4 base volume view failed");
  viewInfo.subresourceRange.levelCount = 1u;
  viewInfo.image = g_cloudV4ShapeImage;
  check(vkCreateImageView(g_device, &viewInfo, nullptr, &g_cloudV4ShapeView),
        "cloud v4 shape volume view failed");
  VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  samplerInfo.magFilter = VK_FILTER_LINEAR;
  samplerInfo.minFilter = VK_FILTER_LINEAR;
  samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  samplerInfo.maxLod = 0.0f;
  check(
      vkCreateSampler(g_device, &samplerInfo, nullptr, &g_cloudV4AtlasSampler),
      "cloud v4 atlas sampler failed");
  samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
  samplerInfo.maxLod = static_cast<float>(CLOUD_V4_WORLEY_MIPS - 1u);
  check(
      vkCreateSampler(g_device, &samplerInfo, nullptr, &g_cloudV4WorleySampler),
      "cloud v4 worley sampler failed");
  check(vkCreateSampler(g_device, &samplerInfo, nullptr, &g_cloudV4BaseSampler),
        "cloud v4 base sampler failed");
  samplerInfo.maxLod = 0.0f;
  check(
      vkCreateSampler(g_device, &samplerInfo, nullptr, &g_cloudV4ShapeSampler),
      "cloud v4 shape sampler failed");

  VkDescriptorSetLayoutBinding bakeBindings[4]{};
  bakeBindings[0] = {0u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bakeBindings[1] = {1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bakeBindings[2] = {2u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bakeBindings[3] = {3u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo bakeLayoutInfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  bakeLayoutInfo.bindingCount = 4u;
  bakeLayoutInfo.pBindings = bakeBindings;
  VkDescriptorSetLayout bakeSetLayout = VK_NULL_HANDLE;
  check(vkCreateDescriptorSetLayout(g_device, &bakeLayoutInfo, nullptr,
                                    &bakeSetLayout),
        "cloud v4 bake layout failed");

  VkPushConstantRange range{};
  range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  range.size = 16u;
  VkPipelineLayoutCreateInfo bakePipelineLayoutInfo{
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  bakePipelineLayoutInfo.setLayoutCount = 1u;
  bakePipelineLayoutInfo.pSetLayouts = &bakeSetLayout;
  bakePipelineLayoutInfo.pushConstantRangeCount = 1u;
  bakePipelineLayoutInfo.pPushConstantRanges = &range;
  VkPipelineLayout bakePipelineLayout = VK_NULL_HANDLE;
  check(vkCreatePipelineLayout(g_device, &bakePipelineLayoutInfo, nullptr,
                               &bakePipelineLayout),
        "cloud v4 bake pipeline layout failed");

  VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4u};
  VkDescriptorPoolCreateInfo poolInfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  poolInfo.maxSets = 1u;
  poolInfo.poolSizeCount = 1u;
  poolInfo.pPoolSizes = &poolSize;
  VkDescriptorPool bakePool = VK_NULL_HANDLE;
  check(vkCreateDescriptorPool(g_device, &poolInfo, nullptr, &bakePool),
        "cloud v4 bake pool failed");

  VkDescriptorSetAllocateInfo bakeAlloc{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  bakeAlloc.descriptorPool = bakePool;
  bakeAlloc.descriptorSetCount = 1u;
  bakeAlloc.pSetLayouts = &bakeSetLayout;
  VkDescriptorSet bakeSet = VK_NULL_HANDLE;
  check(vkAllocateDescriptorSets(g_device, &bakeAlloc, &bakeSet),
        "cloud v4 bake set failed");

  VkDescriptorImageInfo atlasStorage{VK_NULL_HANDLE, g_cloudV4AtlasView,
                                     VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo worleyStorage{VK_NULL_HANDLE, g_cloudV4WorleyView,
                                      VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo baseStorage{VK_NULL_HANDLE, g_cloudV4BaseView,
                                    VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo shapeStorage{VK_NULL_HANDLE, g_cloudV4ShapeView,
                                     VK_IMAGE_LAYOUT_GENERAL};
  VkWriteDescriptorSet writes[4]{};
  for (uint32_t index = 0u; index < 4u; ++index) {
    writes[index].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[index].dstSet = bakeSet;
    writes[index].dstBinding = index;
    writes[index].descriptorCount = 1u;
    writes[index].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  }
  writes[0].pImageInfo = &atlasStorage;
  writes[1].pImageInfo = &worleyStorage;
  writes[2].pImageInfo = &baseStorage;
  writes[3].pImageInfo = &shapeStorage;
  vkUpdateDescriptorSets(g_device, 4u, writes, 0u, nullptr);

  VkPipeline bakePipeline = VK_NULL_HANDLE;
  try {
    const std::vector<uint8_t> code =
        loadSpv("shaders/cloud_bevy_noise.comp.spv");
    VkShaderModule module = createShaderModule(g_device, code);
    VkPipelineShaderStageCreateInfo stage{
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stage.module = module;
    stage.pName = "main";
    VkComputePipelineCreateInfo pipelineInfo{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipelineInfo.stage = stage;
    pipelineInfo.layout = bakePipelineLayout;
    const VkResult result =
        vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u,
                                 &pipelineInfo, nullptr, &bakePipeline);
    vkDestroyShaderModule(g_device, module, nullptr);
    if (result != VK_SUCCESS) {
      bakePipeline = VK_NULL_HANDLE;
    }
  } catch (const std::exception &error) {
    RTLog(std::string("[CLOUD V4] bake shader unavailable (") + error.what() +
          ")");
    bakePipeline = VK_NULL_HANDLE;
  }

  if (bakePipeline == VK_NULL_HANDLE) {
    RTLog("[CLOUD V4] noise bake skipped -> v4 will sample empty textures");
    return;
  }

  VkCommandBufferAllocateInfo commandAllocation{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  commandAllocation.commandPool = g_rtCommandPool;
  commandAllocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  commandAllocation.commandBufferCount = 1u;
  VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
  check(vkAllocateCommandBuffers(g_device, &commandAllocation, &commandBuffer),
        "cloud v4 bake command failed");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(commandBuffer, &begin),
        "cloud v4 bake begin failed");

  VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  barrier.subresourceRange.levelCount = 1u;
  barrier.subresourceRange.layerCount = 1u;
  barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  barrier.image = g_cloudV4AtlasImage;
  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);
  barrier.image = g_cloudV4WorleyImage;
  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);
  barrier.image = g_cloudV4BaseImage;
  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);
  barrier.image = g_cloudV4ShapeImage;
  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);

  struct {
    float mode[4];
  } push{};
  vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                    bakePipeline);
  vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                          bakePipelineLayout, 0u, 1u, &bakeSet, 0u, nullptr);
  push.mode[0] = 0.0f;
  vkCmdPushConstants(commandBuffer, bakePipelineLayout,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0u, 16u, &push);
  vkCmdDispatch(commandBuffer, CLOUD_V4_ATLAS_SIZE / 8u,
                CLOUD_V4_ATLAS_SIZE / 8u, 1u);
  push.mode[0] = 1.0f;
  vkCmdPushConstants(commandBuffer, bakePipelineLayout,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0u, 16u, &push);
  vkCmdDispatch(commandBuffer, CLOUD_V4_WORLEY_SIZE / 8u,
                CLOUD_V4_WORLEY_SIZE / 8u, CLOUD_V4_WORLEY_SIZE);
  push.mode[0] = 2.0f;
  vkCmdPushConstants(commandBuffer, bakePipelineLayout,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0u, 16u, &push);
  vkCmdDispatch(commandBuffer, CLOUD_V4_BASE_SIZE / 8u, CLOUD_V4_BASE_SIZE / 8u,
                CLOUD_V4_BASE_SIZE);
  push.mode[0] = 3.0f;
  vkCmdPushConstants(commandBuffer, bakePipelineLayout,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0u, 16u, &push);
  vkCmdDispatch(commandBuffer, CLOUD_V4_SHAPE_SIZE / 8u,
                CLOUD_V4_SHAPE_SIZE / 8u, CLOUD_V4_SHAPE_SIZE);

  barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  barrier.image = g_cloudV4AtlasImage;
  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);
  barrier.image = g_cloudV4WorleyImage;
  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);
  barrier.image = g_cloudV4BaseImage;
  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);
  barrier.image = g_cloudV4ShapeImage;
  vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);

  {
    VkImageMemoryBarrier toGeneral{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    toGeneral.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    toGeneral.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    toGeneral.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toGeneral.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toGeneral.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    toGeneral.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    toGeneral.subresourceRange.layerCount = 1u;
    toGeneral.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    toGeneral.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    const VkImage images[3] = {g_cloudV4AtlasImage, g_cloudV4WorleyImage,
                               g_cloudV4BaseImage};
    for (const VkImage image : images) {
      toGeneral.image = image;
      vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                           nullptr, 0u, nullptr, 1u, &toGeneral);
    }
  }

  VkPipeline v5NoisePipeline = VK_NULL_HANDLE;
  const bool v5Model = cloudModelRequested() != 1;
  if (v5Model) {
    try {
      const std::vector<uint8_t> v5Code =
          loadSpv("shaders/cloud_v5_noise.comp.spv");
      VkShaderModule v5Module = createShaderModule(g_device, v5Code);
      VkPipelineShaderStageCreateInfo v5Stage{
          VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
      v5Stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      v5Stage.module = v5Module;
      v5Stage.pName = "main";
      VkComputePipelineCreateInfo v5Info{
          VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      v5Info.stage = v5Stage;
      v5Info.layout = bakePipelineLayout;
      const VkResult v5Result =
          vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u,
                                   &v5Info, nullptr, &v5NoisePipeline);
      vkDestroyShaderModule(g_device, v5Module, nullptr);
      if (v5Result == VK_SUCCESS) {
        vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                          v5NoisePipeline);
        vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                                bakePipelineLayout, 0u, 1u, &bakeSet, 0u,
                                nullptr);
        struct {
          float mode[4];
        } v5Push{};
        v5Push.mode[0] = 0.0f;
        vkCmdPushConstants(commandBuffer, bakePipelineLayout,
                           VK_SHADER_STAGE_COMPUTE_BIT, 0u, 16u, &v5Push);
        vkCmdDispatch(commandBuffer, CLOUD_V4_ATLAS_SIZE / 8u,
                      CLOUD_V4_ATLAS_SIZE / 8u, 1u);
        v5Push.mode[0] = 1.0f;
        vkCmdPushConstants(commandBuffer, bakePipelineLayout,
                           VK_SHADER_STAGE_COMPUTE_BIT, 0u, 16u, &v5Push);
        vkCmdDispatch(commandBuffer, CLOUD_V4_WORLEY_SIZE / 8u,
                      CLOUD_V4_WORLEY_SIZE / 8u, CLOUD_V4_WORLEY_SIZE);
        v5Push.mode[0] = 2.0f;
        vkCmdPushConstants(commandBuffer, bakePipelineLayout,
                           VK_SHADER_STAGE_COMPUTE_BIT, 0u, 16u, &v5Push);
        vkCmdDispatch(commandBuffer, CLOUD_V4_BASE_SIZE / 8u,
                      CLOUD_V4_BASE_SIZE / 8u, CLOUD_V4_BASE_SIZE);
        RTLog("[CLOUD V5] assets baked: weather " +
              std::to_string(CLOUD_V4_ATLAS_SIZE) + "^2 + detail " +
              std::to_string(CLOUD_V4_WORLEY_SIZE) + "^3 + base " +
              std::to_string(CLOUD_V4_BASE_SIZE) + "^3 (mips " +
              std::to_string(CLOUD_V4_WORLEY_MIPS) + "/" +
              std::to_string(CLOUD_V4_BASE_MIPS) + ")");
      } else {
        RTLog("[CLOUD V5] noise pipeline creation failed; v5 will sample stale "
              "assets");
      }
    } catch (const std::exception &error) {
      RTLog(std::string("[CLOUD V5] noise shader unavailable (") +
            error.what() + ")");
    }
  }
  {
    const VkImage mipImages[2] = {g_cloudV4WorleyImage, g_cloudV4BaseImage};
    const uint32_t mipLevels[2] = {CLOUD_V4_WORLEY_MIPS, CLOUD_V4_BASE_MIPS};
    const uint32_t mipExtents[2] = {CLOUD_V4_WORLEY_SIZE, CLOUD_V4_BASE_SIZE};
    const VkImageLayout bakeLayout =
        v5Model ? VK_IMAGE_LAYOUT_GENERAL
                : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    for (int volume = 0; volume < 2; ++volume) {
      if (mipImages[volume] == VK_NULL_HANDLE)
        continue;
      VkImageMemoryBarrier toTransfer{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      toTransfer.oldLayout = bakeLayout;
      toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      toTransfer.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      toTransfer.subresourceRange.levelCount = 1u;
      toTransfer.subresourceRange.layerCount = 1u;
      toTransfer.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      toTransfer.image = mipImages[volume];
      vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                           nullptr, 1u, &toTransfer);

      if (mipLevels[volume] > 1u) {
        VkImageMemoryBarrier restMips = toTransfer;
        restMips.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        restMips.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        restMips.srcAccessMask = 0u;
        restMips.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        restMips.subresourceRange.baseMipLevel = 1u;
        restMips.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
        vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr,
                             0u, nullptr, 1u, &restMips);
      }

      for (uint32_t level = 1u; level < mipLevels[volume]; ++level) {
        const uint32_t srcExtent =
            std::max(1u, mipExtents[volume] >> (level - 1u));
        const uint32_t dstExtent = std::max(1u, mipExtents[volume] >> level);
        VkImageBlit blit{};
        blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.mipLevel = level - 1u;
        blit.srcSubresource.layerCount = 1u;
        blit.srcOffsets[1] = {static_cast<int32_t>(srcExtent),
                              static_cast<int32_t>(srcExtent),
                              static_cast<int32_t>(srcExtent)};
        blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.dstSubresource.mipLevel = level;
        blit.dstSubresource.layerCount = 1u;
        blit.dstOffsets[1] = {static_cast<int32_t>(dstExtent),
                              static_cast<int32_t>(dstExtent),
                              static_cast<int32_t>(dstExtent)};
        vkCmdBlitImage(commandBuffer, mipImages[volume],
                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mipImages[volume],
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &blit,
                       VK_FILTER_LINEAR);

        VkImageMemoryBarrier nextLevel{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        nextLevel.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        nextLevel.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        nextLevel.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        nextLevel.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        nextLevel.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        nextLevel.subresourceRange.baseMipLevel = level;
        nextLevel.subresourceRange.levelCount = 1u;
        nextLevel.subresourceRange.layerCount = 1u;
        nextLevel.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        nextLevel.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        nextLevel.image = mipImages[volume];
        vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr,
                             0u, nullptr, 1u, &nextLevel);
      }

      VkImageMemoryBarrier toRead{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      toRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      toRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      toRead.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      toRead.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
      toRead.subresourceRange.layerCount = 1u;
      toRead.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      toRead.image = mipImages[volume];
      vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                           nullptr, 0u, nullptr, 1u, &toRead);
    }
  }

  check(vkEndCommandBuffer(commandBuffer), "cloud v4 bake end failed");
  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount = 1u;
  submit.pCommandBuffers = &commandBuffer;
  const auto bakeStart = std::chrono::steady_clock::now();
  check(vkQueueSubmit(g_queue, 1u, &submit, VK_NULL_HANDLE),
        "cloud v4 bake submit failed");
  check(vkQueueWaitIdle(g_queue), "cloud v4 bake wait failed");
  {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - bakeStart)
                        .count();
    char timing[128];
    std::snprintf(timing, sizeof(timing),
                  "bake wall time = %lld ms (TDR limit ~2000)",
                  static_cast<long long>(ms));
    cloudV4DebugLog(timing);
  }
  vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &commandBuffer);

  vkDestroyPipeline(g_device, bakePipeline, nullptr);
  vkDestroyPipelineLayout(g_device, bakePipelineLayout, nullptr);
  vkDestroyDescriptorPool(g_device, bakePool, nullptr);
  vkDestroyDescriptorSetLayout(g_device, bakeSetLayout, nullptr);

  RTLog("[CLOUD V4] bevy clouds: atlas " + std::to_string(CLOUD_V4_ATLAS_SIZE) +
        "^2 + worley " + std::to_string(CLOUD_V4_WORLEY_SIZE) + "^3 + shape " +
        std::to_string(CLOUD_V4_SHAPE_SIZE) +
        "^3 baked (MIT, evroon/bevy-volumetric-clouds)");

#if 0
    {
        const uint32_t probeSize = CLOUD_V4_BASE_SIZE;
        const VkDeviceSize probeBytes = static_cast<VkDeviceSize>(probeSize) * probeSize * 16u;
        VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufferInfo.size = probeBytes;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkBuffer probeBuffer = VK_NULL_HANDLE;
        if(vkCreateBuffer(g_device, &bufferInfo, nullptr, &probeBuffer) == VK_SUCCESS)
        {
            VkMemoryRequirements requirements{};
            vkGetBufferMemoryRequirements(g_device, probeBuffer, &requirements);
            VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            allocation.allocationSize = requirements.size;
            allocation.memoryTypeIndex = findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkDeviceMemory probeMemory = VK_NULL_HANDLE;
            if(vkAllocateMemory(g_device, &allocation, nullptr, &probeMemory) == VK_SUCCESS)
            {
                vkBindBufferMemory(g_device, probeBuffer, probeMemory, 0u);
                VkCommandBufferAllocateInfo probeAlloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                probeAlloc.commandPool = g_rtCommandPool;
                probeAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                probeAlloc.commandBufferCount = 1u;
                VkCommandBuffer probeCmd = VK_NULL_HANDLE;
                vkAllocateCommandBuffers(g_device, &probeAlloc, &probeCmd);
                VkCommandBufferBeginInfo probeBegin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                probeBegin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                vkBeginCommandBuffer(probeCmd, &probeBegin);
                VkImageMemoryBarrier probeBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                probeBarrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                probeBarrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                probeBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                probeBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                probeBarrier.image = g_cloudV4BaseImage;
                probeBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                probeBarrier.subresourceRange.levelCount = 1u;
                probeBarrier.subresourceRange.layerCount = 1u;
                probeBarrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
                probeBarrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                vkCmdPipelineBarrier(probeCmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &probeBarrier);
                VkBufferImageCopy region{};
                region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                region.imageSubresource.layerCount = 1u;
                region.imageOffset = {0, 0, static_cast<int32_t>(probeSize / 2u)};
                region.imageExtent = {probeSize, probeSize, 1u};
                vkCmdCopyImageToBuffer(probeCmd, g_cloudV4BaseImage,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, probeBuffer, 1u, &region);
                probeBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                probeBarrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                probeBarrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                probeBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                vkCmdPipelineBarrier(probeCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &probeBarrier);
                vkEndCommandBuffer(probeCmd);
                VkSubmitInfo probeSubmit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                probeSubmit.commandBufferCount = 1u;
                probeSubmit.pCommandBuffers = &probeCmd;
                vkQueueSubmit(g_queue, 1u, &probeSubmit, VK_NULL_HANDLE);
                vkQueueWaitIdle(g_queue);

                void* mapped = nullptr;
                if(vkMapMemory(g_device, probeMemory, 0u, VK_WHOLE_SIZE, 0u, &mapped) == VK_SUCCESS)
                {
                    const uint16_t* halfs = static_cast<const uint16_t*>(mapped);
                    const size_t count = static_cast<size_t>(probeSize) * probeSize * 4u;
                    size_t nonZero = 0u;
                    uint16_t maximum = 0u;
                    for(size_t i = 0; i < count; ++i)
                    {
                        if(halfs[i] != 0u) ++nonZero;
                        if(halfs[i] > maximum) maximum = halfs[i];
                    }
                    char line[192];
                    std::snprintf(line, sizeof(line),
                        "base slice z=%u: nonzero=%zu/%zu (%.1f%%), maxHalf=0x%04x",
                        probeSize / 2u, nonZero, count,
                        100.0 * double(nonZero) / double(count), int(maximum));
                    cloudV4DebugLog(line);
                    vkUnmapMemory(g_device, probeMemory);
                }
                vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &probeCmd);
                vkFreeMemory(g_device, probeMemory, nullptr);
            }
            vkDestroyBuffer(g_device, probeBuffer, nullptr);
        }
    }
#endif

  RTLog("[CLOUD V4] base " + std::to_string(CLOUD_V4_BASE_SIZE) +
        "^3 Perlin-Worley baked -> binding 9 (binding 1 untouched: shared)");
  cloudV4DebugLog(("baked base=" + std::to_string(CLOUD_V4_BASE_SIZE) +
                   " worley=" + std::to_string(CLOUD_V4_WORLEY_SIZE) +
                   " atlasView=" + (g_cloudV4AtlasView ? "ok" : "null") +
                   " baseView=" + (g_cloudV4BaseView ? "ok" : "null"))
                      .c_str());
  cloudV4DebugLog("done createCloudV4Resources");
}
void destroyCloudV4Resources() {
  if (g_cloudV4AtlasSampler)
    vkDestroySampler(g_device, g_cloudV4AtlasSampler, nullptr);
  if (g_cloudV4WorleySampler)
    vkDestroySampler(g_device, g_cloudV4WorleySampler, nullptr);
  if (g_cloudV4AtlasView)
    vkDestroyImageView(g_device, g_cloudV4AtlasView, nullptr);
  if (g_cloudV4WorleyView)
    vkDestroyImageView(g_device, g_cloudV4WorleyView, nullptr);
  if (g_cloudV4AtlasImage)
    vkDestroyImage(g_device, g_cloudV4AtlasImage, nullptr);
  if (g_cloudV4WorleyImage)
    vkDestroyImage(g_device, g_cloudV4WorleyImage, nullptr);
  if (g_cloudV4AtlasMemory)
    vkFreeMemory(g_device, g_cloudV4AtlasMemory, nullptr);
  if (g_cloudV4WorleyMemory)
    vkFreeMemory(g_device, g_cloudV4WorleyMemory, nullptr);
  g_cloudV4AtlasSampler = VK_NULL_HANDLE;
  g_cloudV4WorleySampler = VK_NULL_HANDLE;
  g_cloudV4AtlasView = VK_NULL_HANDLE;
  g_cloudV4WorleyView = VK_NULL_HANDLE;
  g_cloudV4AtlasImage = VK_NULL_HANDLE;
  g_cloudV4WorleyImage = VK_NULL_HANDLE;
  g_cloudV4AtlasMemory = VK_NULL_HANDLE;
  g_cloudV4WorleyMemory = VK_NULL_HANDLE;
}
void destroyCloudV3Resources() {
  if (g_cloudV3ShapeSampler)
    vkDestroySampler(g_device, g_cloudV3ShapeSampler, nullptr);
  if (g_cloudV3ShapeView)
    vkDestroyImageView(g_device, g_cloudV3ShapeView, nullptr);
  if (g_cloudV3ShapeImage)
    vkDestroyImage(g_device, g_cloudV3ShapeImage, nullptr);
  if (g_cloudV3ShapeMemory)
    vkFreeMemory(g_device, g_cloudV3ShapeMemory, nullptr);
  if (g_cloudV3DetailSampler)
    vkDestroySampler(g_device, g_cloudV3DetailSampler, nullptr);
  if (g_cloudV3DetailView)
    vkDestroyImageView(g_device, g_cloudV3DetailView, nullptr);
  if (g_cloudV3DetailImage)
    vkDestroyImage(g_device, g_cloudV3DetailImage, nullptr);
  if (g_cloudV3DetailMemory)
    vkFreeMemory(g_device, g_cloudV3DetailMemory, nullptr);
  if (g_cloudV3CurlSampler)
    vkDestroySampler(g_device, g_cloudV3CurlSampler, nullptr);
  if (g_cloudV3CurlView)
    vkDestroyImageView(g_device, g_cloudV3CurlView, nullptr);
  if (g_cloudV3CurlImage)
    vkDestroyImage(g_device, g_cloudV3CurlImage, nullptr);
  if (g_cloudV3CurlMemory)
    vkFreeMemory(g_device, g_cloudV3CurlMemory, nullptr);
  if (g_cloudV3WeatherSampler)
    vkDestroySampler(g_device, g_cloudV3WeatherSampler, nullptr);
  if (g_cloudV3WeatherView)
    vkDestroyImageView(g_device, g_cloudV3WeatherView, nullptr);
  if (g_cloudV3WeatherImage)
    vkDestroyImage(g_device, g_cloudV3WeatherImage, nullptr);
  if (g_cloudV3WeatherMemory)
    vkFreeMemory(g_device, g_cloudV3WeatherMemory, nullptr);
  g_cloudV3ShapeSampler = VK_NULL_HANDLE;
  g_cloudV3ShapeView = VK_NULL_HANDLE;
  g_cloudV3ShapeImage = VK_NULL_HANDLE;
  g_cloudV3ShapeMemory = VK_NULL_HANDLE;
  g_cloudV3DetailSampler = VK_NULL_HANDLE;
  g_cloudV3DetailView = VK_NULL_HANDLE;
  g_cloudV3DetailImage = VK_NULL_HANDLE;
  g_cloudV3DetailMemory = VK_NULL_HANDLE;
  g_cloudV3CurlSampler = VK_NULL_HANDLE;
  g_cloudV3CurlView = VK_NULL_HANDLE;
  g_cloudV3CurlImage = VK_NULL_HANDLE;
  g_cloudV3CurlMemory = VK_NULL_HANDLE;
  g_cloudV3WeatherSampler = VK_NULL_HANDLE;
  g_cloudV3WeatherView = VK_NULL_HANDLE;
  g_cloudV3WeatherImage = VK_NULL_HANDLE;
  g_cloudV3WeatherMemory = VK_NULL_HANDLE;
}
void destroyCloudNoiseResources() {
  if (g_cloudShapeNoiseSampler &&
      g_cloudShapeNoiseSampler != g_cloudV4ShapeSampler)
    vkDestroySampler(g_device, g_cloudShapeNoiseSampler, nullptr);
  if (g_cloudShapeNoiseView && g_cloudShapeNoiseView != g_cloudV4ShapeView)
    vkDestroyImageView(g_device, g_cloudShapeNoiseView, nullptr);
  if (g_cloudShapeNoiseImage)
    vkDestroyImage(g_device, g_cloudShapeNoiseImage, nullptr);
  if (g_cloudShapeNoiseMemory)
    vkFreeMemory(g_device, g_cloudShapeNoiseMemory, nullptr);
  if (g_cloudCurlNoiseSampler)
    vkDestroySampler(g_device, g_cloudCurlNoiseSampler, nullptr);
  if (g_cloudCurlNoiseView)
    vkDestroyImageView(g_device, g_cloudCurlNoiseView, nullptr);
  if (g_cloudCurlNoiseImage)
    vkDestroyImage(g_device, g_cloudCurlNoiseImage, nullptr);
  if (g_cloudCurlNoiseMemory)
    vkFreeMemory(g_device, g_cloudCurlNoiseMemory, nullptr);
  g_cloudShapeNoiseSampler = VK_NULL_HANDLE;
  g_cloudShapeNoiseView = VK_NULL_HANDLE;
  g_cloudShapeNoiseImage = VK_NULL_HANDLE;
  g_cloudShapeNoiseMemory = VK_NULL_HANDLE;
  g_cloudCurlNoiseSampler = VK_NULL_HANDLE;
  g_cloudCurlNoiseView = VK_NULL_HANDLE;
  g_cloudCurlNoiseImage = VK_NULL_HANDLE;
  g_cloudCurlNoiseMemory = VK_NULL_HANDLE;
}

// 云的图与描述符集是否仍与"当前窗口尺寸"一致 —— 见
// g_volumetricCloudBoundRenderWidth
// 的说明。云图尺寸相同但渲染分辨率变了时也必须重建（描述符/光柱目标跟着变）。
bool volumetricCloudBindingsMatchCurrentSizes(uint32_t width, uint32_t height) {
  return g_volumetricCloudWidth == width && g_volumetricCloudHeight == height &&
         g_volumetricCloudBoundRenderWidth == g_rtOutputWidth &&
         g_volumetricCloudBoundRenderHeight == g_rtOutputHeight &&
         g_volumetricCloudBoundOutputWidth == g_dlssOutputWidth &&
         g_volumetricCloudBoundOutputHeight == g_dlssOutputHeight;
}

// 2026-10-26：场景深度的 nearest + clamp 采样器。
// 体积云的 depth binding（render set 5 / composite 2）与体积光的 sceneDepth
// （light set 3）都用它。原先只在 createVolumeRestirResources 里懒建，而云的
// 描述符集在**更早**的 createVolumetricCloudResources 里就要写它 ⇒ 首帧拿到
// VK_NULL_HANDLE，被 vkGuard 挡下不写 ⇒ 深度绑定空、体积光恒为 0
// （日志里的 "binding 2/5/3 NULL sampler"）。改成"谁先要谁建"。
// 生命周期：会话级，运行期不销毁 —— destroyVolumeRestirResources 会随 froxel
// 尺寸变化跑，而云的描述符集仍持有旧句柄，销毁即悬空。
VkSampler volDepthSampler() {
  if (g_volDepthSampler == VK_NULL_HANDLE) {
    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_NEAREST;
    samplerInfo.minFilter = VK_FILTER_NEAREST;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.maxLod = 0.0f;
    samplerInfo.compareOp = VK_COMPARE_OP_NEVER;

    check(vkCreateSampler(g_device, &samplerInfo, nullptr, &g_volDepthSampler),
          "vol depth sampler failed");
    RTLogFlushed("[VOL] depth sampler created");
  }
  return g_volDepthSampler;
}
namespace {
constexpr bool kCLOUD_DESCRIPTOR_GENERATION_GUARD = true;
uint64_t g_volumetricCloudSetGeneration = 0u;
VkImage g_volumetricCloudResolvedDepthImage = VK_NULL_HANDLE;
VkDeviceMemory g_volumetricCloudResolvedDepthMemory = VK_NULL_HANDLE;
VkImageView g_volumetricCloudResolvedDepthView = VK_NULL_HANDLE;
VkImageLayout g_volumetricCloudResolvedDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
// 2026-12-11 Perf Round 3 #2: 云历史 Ping-Pong 双描述符集（0=写入Resolved读History，1=写入History读Resolved），
// 彻底移除每帧 2122x1200 RGBA16F+RG32F（~40 MB）vkCmdCopyImage 拷贝。
VkDescriptorSet g_volumetricCloudResolveSetAlt = VK_NULL_HANDLE;
VkDescriptorSet g_volumetricCloudCompositeSetAlt = VK_NULL_HANDLE;
uint32_t g_cloudPingPongSlot = 0u;
} // namespace

uint32_t currentCloudResolvedSlot() { return g_cloudPingPongSlot & 1u; }
VkImage currentCloudResolvedImage() {
  if ((g_cloudPingPongSlot & 1u) != 0u &&
      g_volumetricCloudHistoryImage != VK_NULL_HANDLE) {
    return g_volumetricCloudHistoryImage;
  }
  return g_volumetricCloudResolvedImage;
}
VkImageView currentCloudResolvedView() {
  if ((g_cloudPingPongSlot & 1u) != 0u &&
      g_volumetricCloudHistoryView != VK_NULL_HANDLE) {
    return g_volumetricCloudHistoryView;
  }
  return g_volumetricCloudResolvedView;
}
VkImage currentCloudResolvedDepthImage() {
  if ((g_cloudPingPongSlot & 1u) != 0u &&
      g_volumetricCloudHistoryDepthImage != VK_NULL_HANDLE) {
    return g_volumetricCloudHistoryDepthImage;
  }
  return g_volumetricCloudResolvedDepthImage;
}
VkImageView currentCloudResolvedDepthView() {
  if ((g_cloudPingPongSlot & 1u) != 0u &&
      g_volumetricCloudHistoryDepthView != VK_NULL_HANDLE) {
    return g_volumetricCloudHistoryDepthView;
  }
  return g_volumetricCloudResolvedDepthView;
}

void createVolumetricCloudResources(uint32_t width, uint32_t height) {
  const uint32_t cloudWidth = width;
  const uint32_t cloudHeight = height;
  if (g_volumetricCloudImage != VK_NULL_HANDLE &&
      volumetricCloudBindingsMatchCurrentSizes(cloudWidth, cloudHeight)) {
    return;
  }
  if (g_volumetricCloudImage != VK_NULL_HANDLE) {
    destroyVolumetricCloudResources();
  }

  VkFormatProperties formatProperties{};
  vkGetPhysicalDeviceFormatProperties(
      g_physicalDevice, VK_FORMAT_R16G16B16A16_SFLOAT, &formatProperties);
  const VkFormatFeatureFlags requiredFeatures =
      VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
  if ((formatProperties.optimalTilingFeatures & requiredFeatures) !=
      requiredFeatures) {
    throw std::runtime_error("VK_FORMAT_R16G16B16A16_SFLOAT cannot be sampled "
                             "and stored for volumetric clouds");
  }
  vkGetPhysicalDeviceFormatProperties(g_physicalDevice, VK_FORMAT_R32_SFLOAT,
                                      &formatProperties);
  if ((formatProperties.optimalTilingFeatures & requiredFeatures) !=
      requiredFeatures) {
    throw std::runtime_error("VK_FORMAT_R32_SFLOAT cannot be sampled and "
                             "stored for volumetric cloud depth");
  }

  VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  imageInfo.imageType = VK_IMAGE_TYPE_2D;
  imageInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
  imageInfo.extent = {cloudWidth, cloudHeight, 1u};
  imageInfo.mipLevels = 1u;
  imageInfo.arrayLayers = 1u;
  imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
  imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
  imageInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  check(vkCreateImage(g_device, &imageInfo, nullptr, &g_volumetricCloudImage),
        "volumetric cloud image create failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39630");

  VkMemoryRequirements requirements{};
  vkGetImageMemoryRequirements(g_device, g_volumetricCloudImage, &requirements);
  VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  allocation.allocationSize = requirements.size;
  allocation.memoryTypeIndex =
      findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(g_device, &allocation, nullptr,
                         &g_volumetricCloudMemory),
        "volumetric cloud image allocate failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39639");
  check(vkBindImageMemory(g_device, g_volumetricCloudImage,
                          g_volumetricCloudMemory, 0u),
        "volumetric cloud image bind failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39641");

  VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  viewInfo.image = g_volumetricCloudImage;
  viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
  viewInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
  viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  viewInfo.subresourceRange.levelCount = 1u;
  viewInfo.subresourceRange.layerCount = 1u;
  check(vkCreateImageView(g_device, &viewInfo, nullptr, &g_volumetricCloudView),
        "volumetric cloud image view create failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39651");

  check(vkCreateImage(g_device, &imageInfo, nullptr,
                      &g_volumetricCloudHistoryImage),
        "volumetric cloud history image create failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39654");
  vkGetImageMemoryRequirements(g_device, g_volumetricCloudHistoryImage,
                               &requirements);
  allocation.allocationSize = requirements.size;
  allocation.memoryTypeIndex =
      findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(g_device, &allocation, nullptr,
                         &g_volumetricCloudHistoryMemory),
        "volumetric cloud history memory allocate failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39660");
  check(vkBindImageMemory(g_device, g_volumetricCloudHistoryImage,
                          g_volumetricCloudHistoryMemory, 0u),
        "volumetric cloud history image bind failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39662");
  viewInfo.image = g_volumetricCloudHistoryImage;
  check(vkCreateImageView(g_device, &viewInfo, nullptr,
                          &g_volumetricCloudHistoryView),
        "volumetric cloud history image view create failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39665");

  check(vkCreateImage(g_device, &imageInfo, nullptr,
                      &g_volumetricCloudResolvedImage),
        "volumetric cloud resolved image create failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39668");
  vkGetImageMemoryRequirements(g_device, g_volumetricCloudResolvedImage,
                               &requirements);
  allocation.allocationSize = requirements.size;
  allocation.memoryTypeIndex =
      findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(g_device, &allocation, nullptr,
                         &g_volumetricCloudResolvedMemory),
        "volumetric cloud resolved image allocate failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39674");
  check(vkBindImageMemory(g_device, g_volumetricCloudResolvedImage,
                          g_volumetricCloudResolvedMemory, 0u),
        "volumetric cloud resolved image bind failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39676");
  viewInfo.image = g_volumetricCloudResolvedImage;
  check(vkCreateImageView(g_device, &viewInfo, nullptr,
                          &g_volumetricCloudResolvedView),
        "volumetric cloud resolved image view create failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39679");

  imageInfo.format = VK_FORMAT_R32G32_SFLOAT;
  check(vkCreateImage(g_device, &imageInfo, nullptr,
                      &g_volumetricCloudDepthImage),
        "volumetric cloud depth image create failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39684");
  vkGetImageMemoryRequirements(g_device, g_volumetricCloudDepthImage,
                               &requirements);
  allocation.allocationSize = requirements.size;
  allocation.memoryTypeIndex =
      findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(g_device, &allocation, nullptr,
                         &g_volumetricCloudDepthMemory),
        "volumetric cloud depth image allocate failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39690");
  check(vkBindImageMemory(g_device, g_volumetricCloudDepthImage,
                          g_volumetricCloudDepthMemory, 0u),
        "volumetric cloud depth image bind failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39692");

  viewInfo.image = g_volumetricCloudDepthImage;
  viewInfo.format = VK_FORMAT_R32G32_SFLOAT;
  check(vkCreateImageView(g_device, &viewInfo, nullptr,
                          &g_volumetricCloudDepthView),
        "volumetric cloud depth image view create failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39697");

  check(vkCreateImage(g_device, &imageInfo, nullptr,
                      &g_volumetricCloudResolvedDepthImage),
        "volumetric cloud resolved depth image create failed");
  vkGetImageMemoryRequirements(g_device, g_volumetricCloudResolvedDepthImage,
                               &requirements);
  allocation.allocationSize = requirements.size;
  allocation.memoryTypeIndex =
      findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(g_device, &allocation, nullptr,
                         &g_volumetricCloudResolvedDepthMemory),
        "volumetric cloud resolved depth image allocate failed");
  check(vkBindImageMemory(g_device, g_volumetricCloudResolvedDepthImage,
                          g_volumetricCloudResolvedDepthMemory, 0u),
        "volumetric cloud resolved depth image bind failed");
  viewInfo.image = g_volumetricCloudResolvedDepthImage;
  check(vkCreateImageView(g_device, &viewInfo, nullptr,
                          &g_volumetricCloudResolvedDepthView),
        "volumetric cloud resolved depth image view create failed");

  // =====================================================================
  // 3D Froxel Volumetric Fog & Light resources (decoupled from cloud res):
  //   - Density 3D     : (hazeSigmaT, shaftSigmaS, skyOpenness, 1)
  //   - Light 3D       : current frame lit froxel (inScatter.rgb, totalSigmaT)
  //   - LightHistory 3D: previous frame lit froxel for temporal reprojection
  //   - Integrated 3D  : front-to-back accumulated (scatter.rgb, transmittance)
  // =====================================================================
  const uint32_t baseFogW = g_rtOutputWidth > 0u ? g_rtOutputWidth : cloudWidth;
  const uint32_t baseFogH =
      g_rtOutputHeight > 0u ? g_rtOutputHeight : cloudHeight;
  const uint32_t froxelWidth = kFogFroxelR11Opt
      ? std::clamp((baseFogW + 7u) / 8u, 72u, 256u)
      : std::clamp((baseFogW + 5u) / 6u, 96u, 256u);
  const uint32_t froxelHeight = kFogFroxelR11Opt
      ? std::clamp((baseFogH + 7u) / 8u, 40u, 144u)
      : std::clamp((baseFogH + 5u) / 6u, 54u, 144u);
  g_fogFroxelWidth = froxelWidth;
  g_fogFroxelHeight = froxelHeight;
  createVolumeRestir3DImage(froxelWidth, froxelHeight, FOG_FROXEL_DEPTH,
                            VK_FORMAT_R16G16B16A16_SFLOAT,
                            g_fogFroxelDensityImage, g_fogFroxelDensityMemory,
                            g_fogFroxelDensityView);
  createVolumeRestir3DImage(froxelWidth, froxelHeight, FOG_FROXEL_DEPTH,
                            VK_FORMAT_R16G16B16A16_SFLOAT,
                            g_fogFroxelShadowImage, g_fogFroxelShadowMemory,
                            g_fogFroxelShadowView);
  createVolumeRestir3DImage(
      froxelWidth, froxelHeight, FOG_FROXEL_DEPTH,
      VK_FORMAT_R16G16B16A16_SFLOAT, g_fogFroxelLightHistoryImage,
      g_fogFroxelLightHistoryMemory, g_fogFroxelLightHistoryView);
  createVolumeRestir3DImage(
      froxelWidth, froxelHeight, FOG_FROXEL_DEPTH,
      VK_FORMAT_R16G16B16A16_SFLOAT, g_fogFroxelIntegratedImage,
      g_fogFroxelIntegratedMemory, g_fogFroxelIntegratedView);
  g_fogFroxelHistoryNeedsClear.store(true);

  {
    // 2026-11-16 关键修复：imageInfo 此时的 format 已被上面的深度图改成
    // R32G32_SFLOAT —— 直接复制会让雾屏幕图建错格式，而 view 声明的是
    // RGBA16F ⇒ 格式不匹配 ⇒ march 的 imageStore 写不进预期通道、apply/v5
    // 读回乱值 ⇒ "整条雾屏幕链从创建起就是坏的"（用户：关云/开云都没雾）。
    VkImageCreateInfo screenInfo = imageInfo;
    screenInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    screenInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    check(vkCreateImage(g_device, &screenInfo, nullptr, &g_fogScreenColorImage),
          "fog screen color image create failed");
    vkGetImageMemoryRequirements(g_device, g_fogScreenColorImage,
                                 &requirements);
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex =
        findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(g_device, &allocation, nullptr,
                           &g_fogScreenColorMemory),
          "fog screen color allocate failed");
    check(vkBindImageMemory(g_device, g_fogScreenColorImage,
                            g_fogScreenColorMemory, 0u),
          "fog screen color bind failed");
    viewInfo.image = g_fogScreenColorImage;
    viewInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    check(
        vkCreateImageView(g_device, &viewInfo, nullptr, &g_fogScreenColorView),
        "fog screen color view create failed");

    VkImageCreateInfo distInfo = imageInfo;
    distInfo.format = VK_FORMAT_R16G16_SFLOAT;
    distInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    check(vkCreateImage(g_device, &distInfo, nullptr, &g_fogScreenDistImage),
          "fog screen dist image create failed");
    vkGetImageMemoryRequirements(g_device, g_fogScreenDistImage, &requirements);
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex =
        findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(g_device, &allocation, nullptr,
                           &g_fogScreenDistMemory),
          "fog screen dist allocate failed");
    check(vkBindImageMemory(g_device, g_fogScreenDistImage,
                            g_fogScreenDistMemory, 0u),
          "fog screen dist bind failed");
    viewInfo.image = g_fogScreenDistImage;
    viewInfo.format = VK_FORMAT_R16G16_SFLOAT;
    check(vkCreateImageView(g_device, &viewInfo, nullptr, &g_fogScreenDistView),
          "fog screen dist view create failed");
  }

  check(vkCreateImage(g_device, &imageInfo, nullptr,
                      &g_volumetricCloudHistoryDepthImage),
        "volumetric cloud history depth image create failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39700");
  vkGetImageMemoryRequirements(g_device, g_volumetricCloudHistoryDepthImage,
                               &requirements);
  allocation.allocationSize = requirements.size;
  allocation.memoryTypeIndex =
      findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(g_device, &allocation, nullptr,
                         &g_volumetricCloudHistoryDepthMemory),
        "volumetric cloud history depth image allocate failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39706");
  check(vkBindImageMemory(g_device, g_volumetricCloudHistoryDepthImage,
                          g_volumetricCloudHistoryDepthMemory, 0u),
        "volumetric cloud history depth image bind failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39708");

  viewInfo.image = g_volumetricCloudHistoryDepthImage;
  check(vkCreateImageView(g_device, &viewInfo, nullptr,
                          &g_volumetricCloudHistoryDepthView),
        "volumetric cloud history depth image view create failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39712");

  VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  samplerInfo.magFilter = VK_FILTER_LINEAR;
  samplerInfo.minFilter = VK_FILTER_LINEAR;
  samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  samplerInfo.maxLod = 0.0f;
  check(vkCreateSampler(g_device, &samplerInfo, nullptr,
                        &g_volumetricCloudSampler),
        "volumetric cloud sampler create failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39723");

  {
    const uint32_t godRayWidth = std::max(1u, g_rtOutputWidth);
    const uint32_t godRayHeight = std::max(1u, g_rtOutputHeight);
    VkImageCreateInfo godRayImageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    godRayImageInfo.imageType = VK_IMAGE_TYPE_2D;
    godRayImageInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    godRayImageInfo.extent = {godRayWidth, godRayHeight, 1u};
    godRayImageInfo.mipLevels = 1u;
    godRayImageInfo.arrayLayers = 1u;
    godRayImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    godRayImageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    godRayImageInfo.usage =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    godRayImageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkImageViewCreateInfo godRayViewInfo{
        VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    godRayViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    godRayViewInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    godRayViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    godRayViewInfo.subresourceRange.levelCount = 1u;
    godRayViewInfo.subresourceRange.layerCount = 1u;

    struct GodRayImageBind {
      VkImage *image;
      VkDeviceMemory *memory;
      VkImageView *view;
    };
    const GodRayImageBind godRayImages[2] = {
        {&g_godRayTargetImage, &g_godRayTargetMemory, &g_godRayTargetView},
        {&g_godRayHistoryImage, &g_godRayHistoryMemory, &g_godRayHistoryView}};
    for (const GodRayImageBind &bind : godRayImages) {
      check(vkCreateImage(g_device, &godRayImageInfo, nullptr, bind.image),
            "god ray image create failed");
      RTLogFlushed("[VOLCLOUD] passed check at L39773");
      VkMemoryRequirements godRayRequirements{};
      vkGetImageMemoryRequirements(g_device, *bind.image, &godRayRequirements);
      VkMemoryAllocateInfo godRayAllocation{
          VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      godRayAllocation.allocationSize = godRayRequirements.size;
      godRayAllocation.memoryTypeIndex =
          findMemoryType(g_physicalDevice, godRayRequirements.memoryTypeBits,
                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      check(vkAllocateMemory(g_device, &godRayAllocation, nullptr, bind.memory),
            "god ray image allocate failed");
      RTLogFlushed("[VOLCLOUD] passed check at L39781");
      check(vkBindImageMemory(g_device, *bind.image, *bind.memory, 0u),
            "god ray image bind failed");
      RTLogFlushed("[VOLCLOUD] passed check at L39783");
      godRayViewInfo.image = *bind.image;
      check(vkCreateImageView(g_device, &godRayViewInfo, nullptr, bind.view),
            "god ray image view create failed");
      RTLogFlushed("[VOLCLOUD] passed check at L39786");
    }
    g_godRayWidth = godRayWidth;
    g_godRayHeight = godRayHeight;
    g_godRayTargetLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    g_godRayHistoryLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    g_godRayHistoryNeedsClear.store(true);
  }

  VkDescriptorSetLayoutBinding renderBindings[51]{};
  renderBindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                       VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[1] = {1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                       VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[2] = {2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                       VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[3] = {3u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                       VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[4] = {4u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                       VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[5] = {5u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                       VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[6] = {6u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                       VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[7] = {7u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                       VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[8] = {8u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                       VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[9] = {9u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                       VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[10] = {10u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[11] = {11u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[12] = {12u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[13] = {13u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[14] = {14u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[15] = {15u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[16] = {16u, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[17] = {17u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[18] = {18u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[19] = {19u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[20] = {20u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[21] = {21u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[22] = {22u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[23] = {23u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[24] = {24u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[25] = {25u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  // 26 = previous frame lit froxel 3D (temporal reprojection sampler)
  renderBindings[26] = {26u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  // 27 = integrated 3D froxel LUT (Pass 3 write)
  renderBindings[27] = {27u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  // 28 = integrated 3D froxel LUT (Pass 4 trilinear read)
  renderBindings[28] = {28u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  // 29 = equirect sky scattering LUT (real Bruneton/Hillaire sky for cloud
  // ambient & aerial perspective)
  renderBindings[29] = {29u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  // 30 = dynamic moving lights SSBO (binding 61 in RT set)
  renderBindings[30] = {30u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  // 31 = Hillaire Transmittance LUT (256x64 2D)
  renderBindings[31] = {31u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  // 32 = Hillaire Aerial Perspective 3D LUT (32x32x32 3D)
  renderBindings[32] = {32u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  // 33 = v5 Froxel Neural Light Field 0 (128x72x64 3D: t1, msSun2, msSun3p,
  // d0_norm)
  renderBindings[33] = {33u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  // 34 = v5 Froxel Neural Light Field 1 (128x72x64 3D: msSky, msGround)
  renderBindings[34] = {34u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  // 35 = Neural Volumetric Fog Multi-Scattering MLP Weights UBO (976 B)
  renderBindings[35] = {35u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  // 36 = Online Volumetric Fog Residual Calibration 3D Volume (16x8x16)
  renderBindings[36] = {36u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  // 37 = DYNAMIC CloudProfile 256x256 2D LUT (packed slices 16/64/112 .a)
  renderBindings[37] = {37u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo renderLayoutInfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  renderBindings[38] = {38u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[39] = {39u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[40] = {40u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[41] = {41u,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1u,
                        VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
  renderBindings[42] = {42u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  // 43/44/45 = V10 2-Tier Dynamic Streaming Cloud Shadow Density Cache (23 MiB R8 + 80 B UBO)
  // 46 = V10 2-Stage Neural Multiple-Scattering 3D Grid (96x24x96 RG16F, V16 solar)
  renderBindings[43] = {43u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[44] = {44u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[45] = {45u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[46] = {46u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  renderBindings[47] = {47u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  for (uint32_t i = 48u; i <= 49u; ++i)
    renderBindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                         VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  // V31 reads the existing neural extinction field during the primary march.
  renderBindings[50] = renderBindings[46];
  renderBindings[50].binding = 50u;
  renderLayoutInfo.bindingCount = 51u;
  renderLayoutInfo.pBindings = renderBindings;
  check(vkCreateDescriptorSetLayout(g_device, &renderLayoutInfo, nullptr,
                                    &g_volumetricCloudRenderSetLayout),
        "volumetric cloud render set layout failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39846");

  VkDescriptorSetLayoutBinding resolveBindings[10]{};
  resolveBindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  for (uint32_t i = 1u; i < 5u; ++i) {
    resolveBindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                          VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  }
  resolveBindings[5] = {5u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  resolveBindings[6] = {6u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  resolveBindings[7] = {7u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo resolveLayoutInfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  resolveBindings[8] = {8u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  resolveBindings[9] = {9u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  resolveLayoutInfo.bindingCount = 10u;
  resolveLayoutInfo.pBindings = resolveBindings;
  check(vkCreateDescriptorSetLayout(g_device, &resolveLayoutInfo, nullptr,
                                    &g_volumetricCloudResolveSetLayout),
        "volumetric cloud resolve set layout failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39864");

  VkDescriptorSetLayoutBinding compositeBindings[23]{};
  compositeBindings[0] = {0u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                          VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[1] = {1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                          VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[2] = {2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                          VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[3] = {3u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                          VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[4] = {4u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                          VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[5] = {5u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                          VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[6] = {6u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                          VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  for (uint32_t i = 7u; i < 12u; ++i) {
    compositeBindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                            VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  }
  compositeBindings[12] = {12u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                           VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[13] = {13u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                           VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[14] = {14u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                           VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[15] = {15u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                           VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[16] = {16u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                           VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[17] = {17u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                           VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[18] = {18u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                           VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[19] = {19u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                           VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo compositeLayoutInfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  compositeBindings[20] = {20u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[21] = {21u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                           VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeBindings[22] = {40u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                           VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  compositeLayoutInfo.bindingCount = 23u;
  compositeLayoutInfo.pBindings = compositeBindings;
  check(vkCreateDescriptorSetLayout(g_device, &compositeLayoutInfo, nullptr,
                                    &g_volumetricCloudCompositeSetLayout),
        "volumetric cloud composite set layout failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39893");

  VkDescriptorSetLayoutBinding lightBindings[7]{};
  lightBindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                      VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  lightBindings[1] = {1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                      VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  lightBindings[2] = {2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                      VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  lightBindings[3] = {3u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                      VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  lightBindings[4] = {4u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                      VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  lightBindings[5] = {8u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                      VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  lightBindings[6] = {9u, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u,
                      VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo lightLayoutInfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  lightLayoutInfo.bindingCount = 7u;
  lightLayoutInfo.pBindings = lightBindings;
  check(vkCreateDescriptorSetLayout(g_device, &lightLayoutInfo, nullptr,
                                    &g_volumetricLightSetLayout),
        "volumetric light set layout failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39970");

  // Pool sized to cover all 6 sets (renderSet + resolveSet[2] + compositeSet[2] +
  // lightSet) with safe headroom.
  VkDescriptorPoolSize poolSizes[5] = {
      {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 4u},
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 20u},
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 135u},
      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 32u},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 18u}};
  VkDescriptorPoolCreateInfo poolInfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  poolInfo.maxSets = 6u;
  poolInfo.poolSizeCount = 5u;
  poolInfo.pPoolSizes = poolSizes;
  check(vkCreateDescriptorPool(g_device, &poolInfo, nullptr,
                               &g_volumetricCloudDescriptorPool),
        "volumetric cloud descriptor pool failed");
  RTLogFlushed("[VOLCLOUD] passed check at L39999");

  {
    VkDescriptorSetLayoutBinding godRayBindings[4]{};
    godRayBindings[0] = {0u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                         VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    godRayBindings[1] = {1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                         VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    godRayBindings[2] = {2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                         VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    godRayBindings[3] = {3u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                         VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo godRayLayoutInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    godRayLayoutInfo.bindingCount = 4u;
    godRayLayoutInfo.pBindings = godRayBindings;
    check(vkCreateDescriptorSetLayout(g_device, &godRayLayoutInfo, nullptr,
                                      &g_godRayCompositeSetLayout),
          "god ray composite set layout failed");
    RTLogFlushed("[VOLCLOUD] passed check at L40026");

    VkDescriptorPoolSize godRayPoolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2u},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u}};
    VkDescriptorPoolCreateInfo godRayPoolInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    godRayPoolInfo.maxSets = 1u;
    godRayPoolInfo.poolSizeCount = 3u;
    godRayPoolInfo.pPoolSizes = godRayPoolSizes;
    check(vkCreateDescriptorPool(g_device, &godRayPoolInfo, nullptr,
                                 &g_godRayDescriptorPool),
          "god ray composite pool failed");
    RTLogFlushed("[VOLCLOUD] passed check at L40040");

    VkDescriptorSetAllocateInfo godRaySetAllocation{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    godRaySetAllocation.descriptorPool = g_godRayDescriptorPool;
    godRaySetAllocation.descriptorSetCount = 1u;
    godRaySetAllocation.pSetLayouts = &g_godRayCompositeSetLayout;
    check(vkAllocateDescriptorSets(g_device, &godRaySetAllocation,
                                   &g_godRayCompositeSet),
          "god ray composite set allocation failed");
    RTLogFlushed("[VOLCLOUD] passed check at L40049");

    VkDescriptorImageInfo godRayInputInfo{};
    godRayInputInfo.sampler = g_volumetricCloudSampler;
    godRayInputInfo.imageView = g_godRayTargetView;
    godRayInputInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorImageInfo godRaySceneInfo{};
    godRaySceneInfo.imageView = g_rtOutputView;
    godRaySceneInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    godRaySceneInfo.sampler = g_volumetricCloudSampler;
    VkDescriptorImageInfo godRayDepthInfo{};
    godRayDepthInfo.sampler = g_volumetricCloudSampler;
    godRayDepthInfo.imageView = g_dlssDepthView;
    godRayDepthInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorBufferInfo godRayCameraInfo{};
    godRayCameraInfo.buffer = g_cameraUboBuffer;
    godRayCameraInfo.range = sizeof(CameraUBO);
    VkWriteDescriptorSet godRayWrites[4]{};
    godRayWrites[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       nullptr,
                       g_godRayCompositeSet,
                       0u,
                       0u,
                       1u,
                       VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                       &godRayInputInfo,
                       nullptr,
                       nullptr};
    godRayWrites[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       nullptr,
                       g_godRayCompositeSet,
                       1u,
                       0u,
                       1u,
                       VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                       &godRaySceneInfo,
                       nullptr,
                       nullptr};
    godRayWrites[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       nullptr,
                       g_godRayCompositeSet,
                       2u,
                       0u,
                       1u,
                       VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                       &godRayDepthInfo,
                       nullptr,
                       nullptr};
    godRayWrites[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       nullptr,
                       g_godRayCompositeSet,
                       3u,
                       0u,
                       1u,
                       VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                       nullptr,
                       &godRayCameraInfo,
                       nullptr};
    vkUpdateDescriptorSets(g_device, 4u, godRayWrites, 0u, nullptr);
  }

  VkDescriptorSetLayout setLayouts[6] = {
      g_volumetricCloudRenderSetLayout,    g_volumetricCloudResolveSetLayout,
      g_volumetricCloudCompositeSetLayout, g_volumetricLightSetLayout,
      g_volumetricCloudResolveSetLayout,   g_volumetricCloudCompositeSetLayout};
  VkDescriptorSet descriptorSets[6]{};
  VkDescriptorSetAllocateInfo setAllocation{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  setAllocation.descriptorPool = g_volumetricCloudDescriptorPool;
  setAllocation.descriptorSetCount = 6u;
  setAllocation.pSetLayouts = setLayouts;
  check(vkAllocateDescriptorSets(g_device, &setAllocation, descriptorSets),
        "volumetric cloud descriptor set allocation failed");
  RTLogFlushed("[VOLCLOUD] passed check at L40094");
  g_volumetricCloudRenderSet = descriptorSets[0];
  // Read only the original STBN prefix. The foam payload follows it.
  createGlassBlueNoiseBuffer();
  VkDescriptorBufferInfo cloudNoiseInfo{g_glassBlueNoiseBuffer,0,128u*128u*64u};
  VkWriteDescriptorSet cloudNoiseWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  cloudNoiseWrite.dstSet=g_volumetricCloudRenderSet;
  cloudNoiseWrite.dstBinding=42;
  cloudNoiseWrite.descriptorCount=1;
  cloudNoiseWrite.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  cloudNoiseWrite.pBufferInfo=&cloudNoiseInfo;
  vkUpdateDescriptorSets(g_device,1,&cloudNoiseWrite,0,nullptr);
  extern void syncCloudV10ShadowCacheRenderDescriptors();
  syncCloudV10ShadowCacheRenderDescriptors();
  if (!s_worldFog) {
    createBuffer(g_device,g_physicalDevice,kWorldFogBytes,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                 s_worldFog,s_worldFogMemory);
    s_worldFogWarm=false;
  }
  VkDescriptorBufferInfo worldFogInfo{s_worldFog,0,kWorldFogBytes};
  VkWriteDescriptorSet worldFogWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  worldFogWrite.dstSet=g_volumetricCloudRenderSet;
  worldFogWrite.dstBinding=41;
  worldFogWrite.descriptorCount=1;
  worldFogWrite.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  worldFogWrite.pBufferInfo=&worldFogInfo;
  vkUpdateDescriptorSets(g_device,1,&worldFogWrite,0,nullptr);
  ensureLodFogBuffer();
  VkDescriptorBufferInfo fogShadowInfo{g_lodFogShadowBuffer, 0, kLodFogBytes};
  VkWriteDescriptorSet fogShadowWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  fogShadowWrite.dstSet = g_volumetricCloudRenderSet;
  fogShadowWrite.dstBinding = 40;
  fogShadowWrite.descriptorCount = 1;
  fogShadowWrite.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  fogShadowWrite.pBufferInfo = &fogShadowInfo;
  vkUpdateDescriptorSets(g_device, 1, &fogShadowWrite, 0, nullptr);
  if (!g_rainGroundBuffer) {
    createBuffer(g_device, g_physicalDevice, kRainGroundBytes,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                 g_rainGroundBuffer, g_rainGroundMemory);
  }
  VkDescriptorBufferInfo rainInfo{g_rainGroundBuffer, 0, kRainGroundBytes};
  VkWriteDescriptorSet rainWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  rainWrite.dstSet = g_volumetricCloudRenderSet;
  rainWrite.dstBinding = 38;
  rainWrite.descriptorCount = 1;
  rainWrite.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  rainWrite.pBufferInfo = &rainInfo;
  vkUpdateDescriptorSets(g_device, 1, &rainWrite, 0, nullptr);
  g_volumetricCloudResolveSet = descriptorSets[1];
  g_volumetricCloudCompositeSet = descriptorSets[2];
  g_volumetricLightSet = descriptorSets[3];
  g_volumetricCloudResolveSetAlt = descriptorSets[4];
  g_volumetricCloudCompositeSetAlt = descriptorSets[5];
  // Reuse the same terrain sun ceilings as fog_screen_apply on both slots.
  for (auto set : {g_volumetricCloudCompositeSet, g_volumetricCloudCompositeSetAlt}) {
    fogShadowWrite.dstSet = set;
    vkUpdateDescriptorSets(g_device, 1, &fogShadowWrite, 0, nullptr);
  }
  g_cloudPingPongSlot = 0u;
  ++g_volumetricCloudSetGeneration;

  VkDescriptorBufferInfo cameraInfo{};
  cameraInfo.buffer = g_cameraUboBuffer;
  cameraInfo.range = sizeof(CameraUBO);
  const bool cloudV3Active =
      volumetricCloudV3Requested() && g_cloudV3ShapeImage != VK_NULL_HANDLE;
  VkDescriptorImageInfo shapeInfo{};
  shapeInfo.sampler =
      cloudV3Active ? g_cloudV3ShapeSampler : g_cloudShapeNoiseSampler;
  shapeInfo.imageView =
      cloudV3Active ? g_cloudV3ShapeView : g_cloudShapeNoiseView;
  shapeInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkDescriptorImageInfo curlInfo{};
  curlInfo.sampler =
      cloudV3Active ? g_cloudV3DetailSampler : g_cloudCurlNoiseSampler;
  curlInfo.imageView =
      cloudV3Active ? g_cloudV3DetailView : g_cloudCurlNoiseView;
  curlInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkDescriptorImageInfo v3CurlInfo{};
  v3CurlInfo.sampler =
      g_cloudV3CurlView ? g_cloudV3CurlSampler : g_cloudBaseNoiseSampler;
  v3CurlInfo.imageView =
      g_cloudV3CurlView ? g_cloudV3CurlView : g_cloudBaseNoiseView;
  v3CurlInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkDescriptorImageInfo v3WeatherInfo{};
  v3WeatherInfo.sampler =
      g_cloudV3WeatherView ? g_cloudV3WeatherSampler : g_cloudBaseNoiseSampler;
  v3WeatherInfo.imageView =
      g_cloudV3WeatherView ? g_cloudV3WeatherView : g_cloudBaseNoiseView;
  v3WeatherInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  if (g_cloudV4AtlasView != VK_NULL_HANDLE) {
    v3WeatherInfo.sampler = g_cloudV4AtlasSampler;
    v3WeatherInfo.imageView = g_cloudV4AtlasView;
    v3WeatherInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  }

  VkDescriptorImageInfo cloudBaseNoiseInfo{};
  cloudBaseNoiseInfo.sampler = g_cloudBaseNoiseSampler;
  cloudBaseNoiseInfo.imageView = g_cloudBaseNoiseView;
  cloudBaseNoiseInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  if (g_cloudV4BaseView != VK_NULL_HANDLE) {
    const bool useDynamic =
        (g_dynamicSkyCloudMode.load() == 1) && ensureCloudDynamicResources();
    cloudBaseNoiseInfo.sampler =
        useDynamic ? g_cloudDynamicFormationSampler : g_cloudV4BaseSampler;
    cloudBaseNoiseInfo.imageView =
        useDynamic ? g_cloudDynamicFormationView : g_cloudV4BaseView;
    v3CurlInfo.sampler =
        useDynamic ? g_cloudDynamicCellsSampler : g_cloudV4WorleySampler;
    v3CurlInfo.imageView = useDynamic ? g_cloudDynamicCellsView : g_cloudV4WorleyView;
  }
  VkDescriptorImageInfo cloudRawInfo{};
  cloudRawInfo.sampler = g_volumetricCloudSampler;
  cloudRawInfo.imageView = g_volumetricCloudView;
  cloudRawInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkDescriptorImageInfo cloudStorageInfo{};
  cloudStorageInfo.imageView = g_volumetricCloudView;
  cloudStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkDescriptorImageInfo cloudResolvedInfo{};
  cloudResolvedInfo.sampler = g_volumetricCloudSampler;
  cloudResolvedInfo.imageView = g_volumetricCloudResolvedView;
  cloudResolvedInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkDescriptorImageInfo cloudResolvedStorageInfo{};
  cloudResolvedStorageInfo.imageView = g_volumetricCloudResolvedView;
  cloudResolvedStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkDescriptorImageInfo cloudHistoryInfo{};
  cloudHistoryInfo.sampler = g_volumetricCloudSampler;
  cloudHistoryInfo.imageView = g_volumetricCloudHistoryView;
  cloudHistoryInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkDescriptorImageInfo cloudDepthStorageInfo{};
  cloudDepthStorageInfo.imageView = g_volumetricCloudDepthView;
  cloudDepthStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkDescriptorImageInfo cloudDepthInfo{};
  cloudDepthInfo.sampler = g_volumetricCloudSampler;
  cloudDepthInfo.imageView = g_volumetricCloudDepthView;
  cloudDepthInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkDescriptorImageInfo cloudResolvedDepthStorageInfo{};
  cloudResolvedDepthStorageInfo.imageView = g_volumetricCloudResolvedDepthView;
  cloudResolvedDepthStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkDescriptorImageInfo cloudResolvedDepthSamplerInfo{};
  cloudResolvedDepthSamplerInfo.sampler = g_volumetricCloudSampler;
  cloudResolvedDepthSamplerInfo.imageView = g_volumetricCloudResolvedDepthView;
  cloudResolvedDepthSamplerInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkDescriptorImageInfo cloudHistoryDepthInfo{};
  cloudHistoryDepthInfo.sampler = g_volumetricCloudSampler;
  cloudHistoryDepthInfo.imageView = g_volumetricCloudHistoryDepthView;
  cloudHistoryDepthInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkDescriptorImageInfo sceneStorageInfo{};
  sceneStorageInfo.imageView = g_rtOutputView;
  sceneStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkDescriptorImageInfo dlssOutputStorageInfo{};
  dlssOutputStorageInfo.imageView =
      g_dlssOutputView != VK_NULL_HANDLE ? g_dlssOutputView : g_rtOutputView;
  dlssOutputStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkDescriptorImageInfo depthInfo{};
  depthInfo.sampler = g_volumetricCloudSampler;
  depthInfo.imageView = g_dlssDepthView;
  depthInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  depthInfo.sampler = volDepthSampler();
  VkDescriptorBufferInfo aeStateInfo{};
  aeStateInfo.buffer = g_aeStateBuffer;
  aeStateInfo.range = VK_WHOLE_SIZE;
  ensureDynamicLightBuffer();
  VkDescriptorBufferInfo fogDynamicLightInfo{};
  fogDynamicLightInfo.buffer = g_dynamicLightBuffer;
  fogDynamicLightInfo.offset = 0u;
  fogDynamicLightInfo.range = VK_WHOLE_SIZE;
  VkDescriptorBufferInfo fogLightListInfo{};
  fogLightListInfo.buffer = g_localLightGpuBuffer;
  fogLightListInfo.offset = 0u;
  fogLightListInfo.range = VK_WHOLE_SIZE;
  VkDescriptorBufferInfo fogLightGridInfo{};
  fogLightGridInfo.buffer = g_localLightGridGpuBuffer;
  fogLightGridInfo.offset = 0u;
  fogLightGridInfo.range = VK_WHOLE_SIZE;
  VkDescriptorImageInfo sunShadowInfo{};
  sunShadowInfo.sampler = g_sunShadowSampler;
  sunShadowInfo.imageView = g_sunShadowView;
  sunShadowInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  const bool sunShadowBound =
      g_sunShadowView != VK_NULL_HANDLE && g_sunShadowSampler != VK_NULL_HANDLE;
  VkDescriptorImageInfo sunShadowFarInfo{};
  sunShadowFarInfo.sampler = g_sunShadowFarSampler;
  sunShadowFarInfo.imageView = g_sunShadowFarView;
  sunShadowFarInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  const bool sunShadowFarBound = g_sunShadowFarView != VK_NULL_HANDLE &&
                                 g_sunShadowFarSampler != VK_NULL_HANDLE;
  VkDescriptorImageInfo terrainHeightInfo{};
  terrainHeightInfo.sampler = g_terrainHeightSampler;
  terrainHeightInfo.imageView = g_terrainHeightView;
  terrainHeightInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  const bool terrainHeightBound = g_terrainHeightView != VK_NULL_HANDLE &&
                                  g_terrainHeightSampler != VK_NULL_HANDLE;
  VkDescriptorImageInfo godRayHistoryInfo{};
  godRayHistoryInfo.sampler = g_volumetricCloudSampler;
  godRayHistoryInfo.imageView = g_godRayHistoryView;
  godRayHistoryInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkDescriptorImageInfo skyLutInfo{};
  const bool skyLutReady = (g_skyScatteringView != VK_NULL_HANDLE &&
                            g_skyAtmosphereSampler != VK_NULL_HANDLE &&
                            g_skyScatteringLayout == VK_IMAGE_LAYOUT_GENERAL);
  skyLutInfo.sampler = skyLutReady ? g_skyAtmosphereSampler : shapeInfo.sampler;
  skyLutInfo.imageView =
      skyLutReady ? g_skyScatteringView : shapeInfo.imageView;
  skyLutInfo.imageLayout = skyLutReady
                               ? VK_IMAGE_LAYOUT_GENERAL
                               : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkDescriptorImageInfo hilTransLutInfo{};
  const bool hilTransReady = (g_hilTransmittanceView != VK_NULL_HANDLE &&
                              g_hilLutSampler != VK_NULL_HANDLE);
  hilTransLutInfo.sampler = hilTransReady ? g_hilLutSampler : shapeInfo.sampler;
  hilTransLutInfo.imageView =
      hilTransReady ? g_hilTransmittanceView : shapeInfo.imageView;
  hilTransLutInfo.imageLayout = hilTransReady
                                    ? VK_IMAGE_LAYOUT_GENERAL
                                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkDescriptorImageInfo skyAerialLutInfo{};
  const bool skyAerialReady =
      (g_skyAerialView != VK_NULL_HANDLE && g_hilLutSampler != VK_NULL_HANDLE &&
       g_skyAerialLayout == VK_IMAGE_LAYOUT_GENERAL);
  skyAerialLutInfo.sampler =
      skyAerialReady ? g_hilLutSampler : shapeInfo.sampler;
  skyAerialLutInfo.imageView =
      skyAerialReady ? g_skyAerialView : shapeInfo.imageView;
  skyAerialLutInfo.imageLayout = skyAerialReady
                                     ? VK_IMAGE_LAYOUT_GENERAL
                                     : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkDescriptorImageInfo msCacheInitInfo = shapeInfo;
  VkDescriptorImageInfo froxel1InitInfo = shapeInfo;
  std::array<VkWriteDescriptorSet, 84> writes{};
  writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               nullptr,
               g_volumetricCloudRenderSet,
               0u,
               0u,
               1u,
               VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
               nullptr,
               &cameraInfo,
               nullptr};
  writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               nullptr,
               g_volumetricCloudRenderSet,
               1u,
               0u,
               1u,
               VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
               &shapeInfo,
               nullptr,
               nullptr};
  writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               nullptr,
               g_volumetricCloudRenderSet,
               2u,
               0u,
               1u,
               VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
               &curlInfo,
               nullptr,
               nullptr};
  writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               nullptr,
               g_volumetricCloudRenderSet,
               3u,
               0u,
               1u,
               VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
               &cloudStorageInfo,
               nullptr,
               nullptr};
  writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               nullptr,
               g_volumetricCloudRenderSet,
               4u,
               0u,
               1u,
               VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
               &cloudDepthStorageInfo,
               nullptr,
               nullptr};
  writes[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               nullptr,
               g_volumetricCloudResolveSet,
               0u,
               0u,
               1u,
               VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
               nullptr,
               &cameraInfo,
               nullptr};
  writes[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               nullptr,
               g_volumetricCloudResolveSet,
               1u,
               0u,
               1u,
               VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
               &cloudRawInfo,
               nullptr,
               nullptr};
  writes[7] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               nullptr,
               g_volumetricCloudResolveSet,
               2u,
               0u,
               1u,
               VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
               &cloudHistoryInfo,
               nullptr,
               nullptr};
  writes[8] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               nullptr,
               g_volumetricCloudResolveSet,
               3u,
               0u,
               1u,
               VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
               &cloudDepthInfo,
               nullptr,
               nullptr};
  writes[9] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               nullptr,
               g_volumetricCloudResolveSet,
               4u,
               0u,
               1u,
               VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
               &cloudHistoryDepthInfo,
               nullptr,
               nullptr};
  writes[10] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricCloudResolveSet,
                5u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                &cloudResolvedStorageInfo,
                nullptr,
                nullptr};
  writes[11] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricCloudCompositeSet,
                0u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                &cloudResolvedInfo,
                nullptr,
                nullptr};
  writes[12] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricCloudCompositeSet,
                1u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                &sceneStorageInfo,
                nullptr,
                nullptr};
  writes[13] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricCloudCompositeSet,
                2u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                &depthInfo,
                nullptr,
                nullptr};
  writes[14] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricCloudCompositeSet,
                3u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                nullptr,
                &cameraInfo,
                nullptr};
  writes[15] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricCloudRenderSet,
                5u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                &depthInfo,
                nullptr,
                nullptr};
  writes[16] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricLightSet,
                0u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                nullptr,
                &cameraInfo,
                nullptr};
  writes[17] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricLightSet,
                1u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                &v3WeatherInfo,
                nullptr,
                nullptr};
  writes[18] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricLightSet,
                2u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                &curlInfo,
                nullptr,
                nullptr};
  writes[19] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricLightSet,
                3u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                &depthInfo,
                nullptr,
                nullptr};
  VkDescriptorImageInfo godRayStorageInfo{};
  godRayStorageInfo.imageView = g_godRayTargetView;
  godRayStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  writes[20] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricLightSet,
                4u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                &godRayStorageInfo,
                nullptr,
                nullptr};
  writes[21] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricCloudCompositeSet,
                4u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                nullptr,
                &aeStateInfo,
                nullptr};
  writes[22] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricCloudCompositeSet,
                5u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                &cloudResolvedDepthSamplerInfo,
                nullptr,
                nullptr};
  writes[23] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricCloudCompositeSet,
                6u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                &dlssOutputStorageInfo,
                nullptr,
                nullptr};
  writes[24] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricCloudRenderSet,
                9u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                &cloudBaseNoiseInfo,
                nullptr,
                nullptr};
  writes[25] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricCloudRenderSet,
                10u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                &v3CurlInfo,
                nullptr,
                nullptr};
  writes[26] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                g_volumetricCloudRenderSet,
                11u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                &v3WeatherInfo,
                nullptr,
                nullptr};
  uint32_t writeCount = 27u;
  if (sunShadowBound) {
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            6u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                            &sunShadowInfo,
                            nullptr,
                            nullptr};
  }
  if (sunShadowFarBound) {
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            8u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                            &sunShadowFarInfo,
                            nullptr,
                            nullptr};
  }
  if (terrainHeightBound) {
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            7u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                            &terrainHeightInfo,
                            nullptr,
                            nullptr};
  }
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricLightSet,
                          8u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &godRayHistoryInfo,
                          nullptr,
                          nullptr};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudRenderSet,
                          29u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &skyLutInfo,
                          nullptr,
                          nullptr};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudRenderSet,
                          31u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &hilTransLutInfo,
                          nullptr,
                          nullptr};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudRenderSet,
                          32u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &skyAerialLutInfo,
                          nullptr,
                          nullptr};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudRenderSet,
                          33u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &msCacheInitInfo,
                          nullptr,
                          nullptr};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudRenderSet,
                          34u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &froxel1InitInfo,
                          nullptr,
                          nullptr};
  if (g_fogNeuralMsWeightsBuffer == VK_NULL_HANDLE) {
    const FogNeuralWeightsUbo fogNnWeights = getTrainedFogNeuralWeights();
    uploadDeviceLocalBufferOnce(&fogNnWeights, sizeof(FogNeuralWeightsUbo),
                                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                g_fogNeuralMsWeightsBuffer,
                                g_fogNeuralMsWeightsMemory);
  }
  VkDescriptorBufferInfo fogNnWeightsInfo{g_fogNeuralMsWeightsBuffer, 0u,
                                          sizeof(FogNeuralWeightsUbo)};
  if (g_fogNeuralMsWeightsBuffer != VK_NULL_HANDLE) {
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            35u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                            nullptr,
                            &fogNnWeightsInfo,
                            nullptr};
  }
  extern VkImageView g_fogOnlineResidualView;
  void ensureFogOnlineResidualResources();
  ensureFogOnlineResidualResources();
  if (g_fogOnlineResidualView != VK_NULL_HANDLE) {
    VkDescriptorImageInfo fogOnlineResInfo{g_volumetricCloudSampler,
                                           g_fogOnlineResidualView,
                                           VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet fogOnlineResWrite{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        nullptr,
        g_volumetricCloudRenderSet,
        36u,
        0u,
        1u,
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        &fogOnlineResInfo,
        nullptr,
        nullptr};
    vkUpdateDescriptorSets(g_device, 1u, &fogOnlineResWrite, 0u, nullptr);
  }
  {
    const bool profReady = (g_cloudDynamicProfile2dView != VK_NULL_HANDLE &&
                            g_cloudDynamicProfile2dSampler != VK_NULL_HANDLE);
    VkDescriptorImageInfo profInfo{
        profReady ? g_cloudDynamicProfile2dSampler : v3WeatherInfo.sampler,
        profReady ? g_cloudDynamicProfile2dView : v3WeatherInfo.imageView,
        profReady ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                  : v3WeatherInfo.imageLayout};
    if (profInfo.imageView != VK_NULL_HANDLE &&
        profInfo.sampler != VK_NULL_HANDLE) {
      VkWriteDescriptorSet profWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                     nullptr,
                                     g_volumetricCloudRenderSet,
                                     37u,
                                     0u,
                                     1u,
                                     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                     &profInfo,
                                     nullptr,
                                     nullptr};
      vkUpdateDescriptorSets(g_device, 1u, &profWrite, 0u, nullptr);
    }
  }
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudResolveSet,
                          6u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                          &cloudResolvedDepthStorageInfo,
                          nullptr,
                          nullptr};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudCompositeSet,
                          7u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &v3WeatherInfo,
                          nullptr,
                          nullptr};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudCompositeSet,
                          8u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &cloudBaseNoiseInfo,
                          nullptr,
                          nullptr};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudCompositeSet,
                          9u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &v3CurlInfo,
                          nullptr,
                          nullptr};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudCompositeSet,
                          10u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &skyLutInfo,
                          nullptr,
                          nullptr};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudCompositeSet,
                          11u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &hilTransLutInfo,
                          nullptr,
                          nullptr};
  if (g_cloudSrNeuralWeightsBuffer == VK_NULL_HANDLE) {
    const CloudSrNeuralWeightsUbo srWeights = getTrainedCloudSrNeuralWeights();
    uploadDeviceLocalBufferOnce(&srWeights, sizeof(CloudSrNeuralWeightsUbo),
                                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                g_cloudSrNeuralWeightsBuffer,
                                g_cloudSrNeuralWeightsMemory);
  }
  VkDescriptorBufferInfo srNnWeightsInfo{g_cloudSrNeuralWeightsBuffer, 0u,
                                         sizeof(CloudSrNeuralWeightsUbo)};
  if (g_cloudSrNeuralWeightsBuffer != VK_NULL_HANDLE) {
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudCompositeSet,
                            12u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                            nullptr,
                            &srNnWeightsInfo,
                            nullptr};
  }
  VkDescriptorImageInfo dynamic2dPackInfo{
      (g_cloudDynamic2dPackView != VK_NULL_HANDLE) ? g_cloudDynamic2dPackSampler
                                               : v3WeatherInfo.sampler,
      (g_cloudDynamic2dPackView != VK_NULL_HANDLE) ? g_cloudDynamic2dPackView
                                               : v3WeatherInfo.imageView,
      (g_cloudDynamic2dPackView != VK_NULL_HANDLE)
          ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
          : v3WeatherInfo.imageLayout};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudCompositeSet,
                          17u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &dynamic2dPackInfo,
                          nullptr,
                          nullptr};
  ensureEarthOrbitalTextures();
  VkDescriptorImageInfo earthSurfaceInfo{
      (g_earthSurfaceView != VK_NULL_HANDLE) ? g_earthSurfaceSampler
                                             : v3WeatherInfo.sampler,
      (g_earthSurfaceView != VK_NULL_HANDLE) ? g_earthSurfaceView
                                             : v3WeatherInfo.imageView,
      (g_earthSurfaceView != VK_NULL_HANDLE)
          ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
          : v3WeatherInfo.imageLayout};
  VkDescriptorImageInfo earthCloudInfo{
      (g_earthCloudView != VK_NULL_HANDLE) ? g_earthCloudSampler
                                           : v3WeatherInfo.sampler,
      (g_earthCloudView != VK_NULL_HANDLE) ? g_earthCloudView
                                           : v3WeatherInfo.imageView,
      (g_earthCloudView != VK_NULL_HANDLE)
          ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
          : v3WeatherInfo.imageLayout};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudCompositeSet,
                          18u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &earthSurfaceInfo,
                          nullptr,
                          nullptr};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudCompositeSet,
                          19u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &earthCloudInfo,
                          nullptr,
                          nullptr};
  if (g_cloudResolveNeuralWeightsBuffer == VK_NULL_HANDLE) {
    const CloudResolveNeuralWeightsUbo resWeights =
        getTrainedCloudResolveNeuralWeights();
    uploadDeviceLocalBufferOnce(
        &resWeights, sizeof(CloudResolveNeuralWeightsUbo),
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, g_cloudResolveNeuralWeightsBuffer,
        g_cloudResolveNeuralWeightsMemory);
  }
  VkDescriptorBufferInfo resolveNnWeightsInfo{
      g_cloudResolveNeuralWeightsBuffer, 0u,
      sizeof(CloudResolveNeuralWeightsUbo)};
  if (g_cloudResolveNeuralWeightsBuffer != VK_NULL_HANDLE) {
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudResolveSet,
                            7u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                            nullptr,
                            &resolveNnWeightsInfo,
                            nullptr};
  }
  const uint32_t srW =
      (g_dlssOutputWidth > 0u) ? g_dlssOutputWidth : cloudWidth;
  const uint32_t srH =
      (g_dlssOutputHeight > 0u) ? g_dlssOutputHeight : cloudHeight;
  if (g_cloudSrHistoryImage == VK_NULL_HANDLE) {
    VkImageCreateInfo srImgInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    srImgInfo.imageType = VK_IMAGE_TYPE_2D;
    srImgInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    srImgInfo.extent = {srW, srH, 1u};
    srImgInfo.mipLevels = 1u;
    srImgInfo.arrayLayers = 1u;
    srImgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    srImgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    srImgInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    srImgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateImage(g_device, &srImgInfo, nullptr, &g_cloudSrHistoryImage),
          "cloud sr history image create failed");
    check(vkCreateImage(g_device, &srImgInfo, nullptr, &g_cloudSrCurrentImage),
          "cloud sr current image create failed");
    auto allocBindSr2D = [&](VkImage img, VkDeviceMemory &mem,
                             VkImageView &vw) {
      VkMemoryRequirements mr{};
      vkGetImageMemoryRequirements(g_device, img, &mr);
      VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      ai.allocationSize = mr.size;
      ai.memoryTypeIndex = findMemoryType(g_physicalDevice, mr.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      check(vkAllocateMemory(g_device, &ai, nullptr, &mem),
            "cloud sr mem failed");
      check(vkBindImageMemory(g_device, img, mem, 0u), "cloud sr bind failed");
      VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vi.image = img;
      vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
      vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      check(vkCreateImageView(g_device, &vi, nullptr, &vw),
            "cloud sr view failed");
    };
    allocBindSr2D(g_cloudSrHistoryImage, g_cloudSrHistoryMemory,
                  g_cloudSrHistoryView);
    allocBindSr2D(g_cloudSrCurrentImage, g_cloudSrCurrentMemory,
                  g_cloudSrCurrentView);
    g_cloudSrHistoryWidth = srW;
    g_cloudSrHistoryHeight = srH;
    g_cloudSrHistoryLayoutReady = false;
    g_cloudSrHistoryValid = false;
    g_cloudSrHistoryNeedsClear.store(true);
  }
  VkDescriptorImageInfo srHistSamplerInfo{
      g_volumetricCloudSampler, g_cloudSrHistoryView, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo srCurStorageInfo{VK_NULL_HANDLE, g_cloudSrCurrentView,
                                         VK_IMAGE_LAYOUT_GENERAL};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudCompositeSet,
                          13u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &srHistSamplerInfo,
                          nullptr,
                          nullptr};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudCompositeSet,
                          14u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                          &srCurStorageInfo,
                          nullptr,
                          nullptr};
  writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_volumetricCloudCompositeSet,
                          15u,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &cloudHistoryDepthInfo,
                          nullptr,
                          nullptr};
  if (fogDynamicLightInfo.buffer != VK_NULL_HANDLE) {
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            30u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                            nullptr,
                            &fogDynamicLightInfo,
                            nullptr};
  }
  if (fogLightListInfo.buffer != VK_NULL_HANDLE &&
      fogLightGridInfo.buffer != VK_NULL_HANDLE) {
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            12u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                            nullptr,
                            &fogLightListInfo,
                            nullptr};
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            13u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                            nullptr,
                            &fogLightGridInfo,
                            nullptr};
    g_cloudFogLightSetBound = g_volumetricCloudRenderSet;
    g_cloudFogLightListBound = g_localLightGpuBuffer;
    g_cloudFogLightGridBound = g_localLightGridGpuBuffer;
    g_cloudFogLightDescriptorsReady.store(true);
  }
  // 2026-11-15：froxel 重构的 6 条新 binding。
  // （image info 必须声明在本函数作用域：vkUpdateDescriptorSets
  // 在后面才调用。）
  VkDescriptorImageInfo fogDensitySamplerInfo{};
  VkDescriptorImageInfo fogDensityStorageInfo{};
  VkDescriptorImageInfo fogColorStorageInfo{};
  VkDescriptorImageInfo fogDistStorageInfo{};
  VkDescriptorImageInfo fogColorSamplerInfo{};
  VkDescriptorImageInfo fogDistSamplerInfo{};
  VkDescriptorImageInfo fogShadowStorageInfo{};
  VkDescriptorImageInfo fogShadowSamplerInfo{};
  VkDescriptorImageInfo fogLightHistorySamplerInfo{};
  VkDescriptorImageInfo fogIntegratedStorageInfo{};
  VkDescriptorImageInfo fogIntegratedSamplerInfo{};

  if (g_fogFroxelDensityView != VK_NULL_HANDLE) {
    fogDensitySamplerInfo.sampler = g_volumetricCloudSampler;
    fogDensitySamplerInfo.imageView = g_fogFroxelDensityView;
    fogDensitySamplerInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    fogDensityStorageInfo.imageView = g_fogFroxelDensityView;
    fogDensityStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            17u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                            &fogDensitySamplerInfo,
                            nullptr,
                            nullptr};
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            18u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                            &fogDensityStorageInfo,
                            nullptr,
                            nullptr};
  }
  if (g_fogFroxelShadowView != VK_NULL_HANDLE) {
    fogShadowStorageInfo.imageView = g_fogFroxelShadowView;
    fogShadowStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    fogShadowSamplerInfo.sampler = g_volumetricCloudSampler;
    fogShadowSamplerInfo.imageView = g_fogFroxelShadowView;
    fogShadowSamplerInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            23u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                            &fogShadowStorageInfo,
                            nullptr,
                            nullptr};
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            25u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                            &fogShadowSamplerInfo,
                            nullptr,
                            nullptr};
  }
  if (g_fogFroxelLightHistoryView != VK_NULL_HANDLE) {
    fogLightHistorySamplerInfo.sampler = g_volumetricCloudSampler;
    fogLightHistorySamplerInfo.imageView = g_fogFroxelLightHistoryView;
    fogLightHistorySamplerInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            26u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                            &fogLightHistorySamplerInfo,
                            nullptr,
                            nullptr};
  }
  if (g_fogFroxelIntegratedView != VK_NULL_HANDLE) {
    fogIntegratedStorageInfo.imageView = g_fogFroxelIntegratedView;
    fogIntegratedStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    fogIntegratedSamplerInfo.sampler = g_volumetricCloudSampler;
    fogIntegratedSamplerInfo.imageView = g_fogFroxelIntegratedView;
    fogIntegratedSamplerInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            27u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                            &fogIntegratedStorageInfo,
                            nullptr,
                            nullptr};
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            28u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                            &fogIntegratedSamplerInfo,
                            nullptr,
                            nullptr};
  }
  if (g_fogScreenColorView != VK_NULL_HANDLE &&
      g_fogScreenDistView != VK_NULL_HANDLE) {
    fogColorStorageInfo.imageView = g_fogScreenColorView;
    fogColorStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    fogDistStorageInfo.imageView = g_fogScreenDistView;
    fogDistStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    fogColorSamplerInfo.sampler = g_volumetricCloudSampler;
    fogColorSamplerInfo.imageView = g_fogScreenColorView;
    fogColorSamplerInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    fogDistSamplerInfo.sampler = g_volumetricCloudSampler;
    fogDistSamplerInfo.imageView = g_fogScreenDistView;
    fogDistSamplerInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            19u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                            &fogColorStorageInfo,
                            nullptr,
                            nullptr};
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            20u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                            &fogDistStorageInfo,
                            nullptr,
                            nullptr};
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            21u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                            &fogColorSamplerInfo,
                            nullptr,
                            nullptr};
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            g_volumetricCloudRenderSet,
                            22u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                            &fogDistSamplerInfo,
                            nullptr,
                            nullptr};
  }
  VkAccelerationStructureKHR fogTlasInitHandle = g_tlas;
  VkWriteDescriptorSetAccelerationStructureKHR fogTlasInitInfo{
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
  fogTlasInitInfo.accelerationStructureCount = 1u;
  fogTlasInitInfo.pAccelerationStructures = &fogTlasInitHandle;
  if (kCLOUD_DESCRIPTOR_GENERATION_GUARD &&
      fogTlasInitHandle != VK_NULL_HANDLE) {
    writes.at(writeCount++) = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            &fogTlasInitInfo,
                            g_volumetricCloudRenderSet,
                            16u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
                            nullptr,
                            nullptr,
                            nullptr};
  }
  {
    uint32_t safeCount = 0u;

    for (uint32_t i = 0u; i < writeCount; ++i) {
      VkWriteDescriptorSet w = writes[i];

      if (w.sType != VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET ||
          w.descriptorType == 0u || w.descriptorCount == 0u) {
        RTLogFlushed("[VK GUARD] cloud: skip uninitialized slot " +
                     std::to_string(i));
        continue;
      }

      bool bad = false;

      if (w.pImageInfo != nullptr) {
        for (uint32_t k = 0u; k < w.descriptorCount; ++k) {
          if (w.pImageInfo[k].imageView == VK_NULL_HANDLE) {
            RTLogFlushed("[VK GUARD] cloud: binding " +
                         std::to_string(w.dstBinding) + " NULL imageView");
            bad = true;
          }

          if ((w.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
               w.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) &&
              w.pImageInfo[k].sampler == VK_NULL_HANDLE) {
            RTLogFlushed("[VK GUARD] cloud: binding " +
                         std::to_string(w.dstBinding) + " NULL sampler");
            bad = true;
          }
        }
      }

      if (bad) {
        continue;
      }

      writes[safeCount++] = w;
    }

    vkUpdateDescriptorSets(g_device, safeCount, writes.data(), 0u, nullptr);
    // 2026-11-15：把实际写入条数打出来。绑定数量必须与 writeCount 一致，
    // 否则就是又被数组上限截断了（上一轮 binding 23 就是这么丢的）。
    RTLogFlushed("[VOLCLOUD] render set descriptors written: " +
                 std::to_string(safeCount));
  }
  // 2026-12-11 Perf Round 3 #2: 填充 Ping-Pong Slot 1 描述符集（与 Slot 0 对称互换
  // Resolved <-> History 与 ResolvedDepth <-> HistoryDepth）。
  if (g_volumetricCloudResolveSetAlt != VK_NULL_HANDLE &&
      g_volumetricCloudCompositeSetAlt != VK_NULL_HANDLE) {
    VkDescriptorImageInfo cloudHistoryStorageInfo{};
    cloudHistoryStorageInfo.imageView = g_volumetricCloudHistoryView;
    cloudHistoryStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorImageInfo cloudHistoryDepthStorageInfo{};
    cloudHistoryDepthStorageInfo.imageView = g_volumetricCloudHistoryDepthView;
    cloudHistoryDepthStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    std::vector<VkWriteDescriptorSet> altWrites;
    altWrites.reserve(26u);
    auto pushImg = [&](VkDescriptorSet dst, uint32_t b, VkDescriptorType t,
                       const VkDescriptorImageInfo *info) {
      if (info->imageView == VK_NULL_HANDLE)
        return;
      if (t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER &&
          info->sampler == VK_NULL_HANDLE)
        return;
      altWrites.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dst,
                           b, 0u, 1u, t, info, nullptr, nullptr});
    };
    auto pushBuf = [&](VkDescriptorSet dst, uint32_t b, VkDescriptorType t,
                       const VkDescriptorBufferInfo *info) {
      if (info->buffer == VK_NULL_HANDLE)
        return;
      altWrites.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dst,
                           b, 0u, 1u, t, nullptr, info, nullptr});
    };
    // Resolve Alt (Slot 1): reads Resolved as history, writes History as resolved
    pushBuf(g_volumetricCloudResolveSetAlt, 0u,
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &cameraInfo);
    pushImg(g_volumetricCloudResolveSetAlt, 1u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cloudRawInfo);
    pushImg(g_volumetricCloudResolveSetAlt, 2u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cloudResolvedInfo);
    pushImg(g_volumetricCloudResolveSetAlt, 3u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cloudDepthInfo);
    pushImg(g_volumetricCloudResolveSetAlt, 4u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            &cloudResolvedDepthSamplerInfo);
    pushImg(g_volumetricCloudResolveSetAlt, 5u,
            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cloudHistoryStorageInfo);
    pushImg(g_volumetricCloudResolveSetAlt, 6u,
            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cloudHistoryDepthStorageInfo);
    pushBuf(g_volumetricCloudResolveSetAlt, 7u,
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &resolveNnWeightsInfo);
    // Composite Alt (Slot 1): reads History as current resolved, ResolvedDepth as prev depth
    pushImg(g_volumetricCloudCompositeSetAlt, 0u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cloudHistoryInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 1u,
            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &sceneStorageInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 2u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &depthInfo);
    pushBuf(g_volumetricCloudCompositeSetAlt, 3u,
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &cameraInfo);
    pushBuf(g_volumetricCloudCompositeSetAlt, 4u,
            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &aeStateInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 5u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cloudHistoryDepthInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 6u,
            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dlssOutputStorageInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 7u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &v3WeatherInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 8u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cloudBaseNoiseInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 9u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &v3CurlInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 10u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &skyLutInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 11u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hilTransLutInfo);
    pushBuf(g_volumetricCloudCompositeSetAlt, 12u,
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &srNnWeightsInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 13u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &srHistSamplerInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 14u,
            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &srCurStorageInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 15u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            &cloudResolvedDepthSamplerInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 17u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &dynamic2dPackInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 18u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &earthSurfaceInfo);
    pushImg(g_volumetricCloudCompositeSetAlt, 19u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &earthCloudInfo);
    if (!altWrites.empty()) {
      vkUpdateDescriptorSets(g_device, static_cast<uint32_t>(altWrites.size()),
                             altWrites.data(), 0u, nullptr);
    }
  }
  {
    VkDescriptorSetLayoutBinding atrousBindings[3]{};
    atrousBindings[0] = {0u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                         VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    atrousBindings[1] = {1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                         VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    atrousBindings[2] = {2u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                         VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo atrousSetLayoutInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    atrousSetLayoutInfo.bindingCount = 3u;
    atrousSetLayoutInfo.pBindings = atrousBindings;
    check(vkCreateDescriptorSetLayout(g_device, &atrousSetLayoutInfo, nullptr,
                                      &g_volumetricCloudAtrousSetLayout),
          "cloud atrous set layout failed");

    VkDescriptorPoolSize atrousPoolSizes[2] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4u},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2u}};
    VkDescriptorPoolCreateInfo atrousPoolInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    atrousPoolInfo.maxSets = 2u;
    atrousPoolInfo.poolSizeCount = 2u;
    atrousPoolInfo.pPoolSizes = atrousPoolSizes;
    check(vkCreateDescriptorPool(g_device, &atrousPoolInfo, nullptr,
                                 &g_volumetricCloudAtrousDescriptorPool),
          "cloud atrous descriptor pool failed");

    VkDescriptorSetLayout atrousSetLayouts[2] = {
        g_volumetricCloudAtrousSetLayout, g_volumetricCloudAtrousSetLayout};
    VkDescriptorSet atrousSets[2]{};
    VkDescriptorSetAllocateInfo atrousSetAllocation{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    atrousSetAllocation.descriptorPool = g_volumetricCloudAtrousDescriptorPool;
    atrousSetAllocation.descriptorSetCount = 2u;
    atrousSetAllocation.pSetLayouts = atrousSetLayouts;
    check(vkAllocateDescriptorSets(g_device, &atrousSetAllocation, atrousSets),
          "cloud atrous descriptor set allocation failed");
    g_volumetricCloudAtrousSetForward = atrousSets[0];
    g_volumetricCloudAtrousSetBackward = atrousSets[1];

    VkDescriptorImageInfo atrousResolvedInfo{};
    atrousResolvedInfo.sampler = g_volumetricCloudSampler;
    atrousResolvedInfo.imageView = g_volumetricCloudResolvedView;
    atrousResolvedInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorImageInfo atrousRawInfo{};
    atrousRawInfo.sampler = g_volumetricCloudSampler;
    atrousRawInfo.imageView = g_volumetricCloudView;
    atrousRawInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorImageInfo atrousDepthInfo{};
    atrousDepthInfo.sampler = g_volumetricCloudSampler;
    atrousDepthInfo.imageView = g_volumetricCloudDepthView;
    atrousDepthInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorImageInfo atrousResolvedStorageInfo{};
    atrousResolvedStorageInfo.imageView = g_volumetricCloudResolvedView;
    atrousResolvedStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorImageInfo atrousRawStorageInfo{};
    atrousRawStorageInfo.imageView = g_volumetricCloudView;
    atrousRawStorageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkWriteDescriptorSet atrousWrites[6]{};
    atrousWrites[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       nullptr,
                       g_volumetricCloudAtrousSetForward,
                       0u,
                       0u,
                       1u,
                       VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                       &atrousResolvedInfo,
                       nullptr,
                       nullptr};
    atrousWrites[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       nullptr,
                       g_volumetricCloudAtrousSetForward,
                       1u,
                       0u,
                       1u,
                       VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                       &atrousDepthInfo,
                       nullptr,
                       nullptr};
    atrousWrites[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       nullptr,
                       g_volumetricCloudAtrousSetForward,
                       2u,
                       0u,
                       1u,
                       VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                       &atrousRawStorageInfo,
                       nullptr,
                       nullptr};
    atrousWrites[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       nullptr,
                       g_volumetricCloudAtrousSetBackward,
                       0u,
                       0u,
                       1u,
                       VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                       &atrousRawInfo,
                       nullptr,
                       nullptr};
    atrousWrites[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       nullptr,
                       g_volumetricCloudAtrousSetBackward,
                       1u,
                       0u,
                       1u,
                       VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                       &atrousDepthInfo,
                       nullptr,
                       nullptr};
    atrousWrites[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       nullptr,
                       g_volumetricCloudAtrousSetBackward,
                       2u,
                       0u,
                       1u,
                       VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                       &atrousResolvedStorageInfo,
                       nullptr,
                       nullptr};
    vkUpdateDescriptorSets(g_device, 6u, atrousWrites, 0u, nullptr);
  }
  g_volumetricCloudWidth = cloudWidth;
  g_volumetricCloudHeight = cloudHeight;
  g_volumetricCloudBoundRenderWidth = g_rtOutputWidth;
  g_volumetricCloudBoundRenderHeight = g_rtOutputHeight;
  g_volumetricCloudBoundOutputWidth = g_dlssOutputWidth;
  g_volumetricCloudBoundOutputHeight = g_dlssOutputHeight;
  g_volumetricCloudLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  g_volumetricCloudHistoryLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  g_volumetricCloudResolvedLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  g_volumetricCloudDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  g_volumetricCloudResolvedDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  g_volumetricCloudHistoryDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  g_volumetricCloudHistoryNeedsClear.store(true);
  g_cloudFogLightSetBound = VK_NULL_HANDLE;
  g_cloudFogLightListBound = VK_NULL_HANDLE;
  g_cloudFogLightGridBound = VK_NULL_HANDLE;
  g_cloudFogLightDescriptorsReady.store(false);
  ++g_rrGuideViewGeneration;
}
void createVolumetricCloudPipeline(uint32_t width, uint32_t height) {
  const uint32_t cloudWidth = width;
  const uint32_t cloudHeight = height;
  if (g_volumetricCloudRenderPipelineLayout != VK_NULL_HANDLE &&
      volumetricCloudBindingsMatchCurrentSizes(cloudWidth, cloudHeight)) {
    return;
  }
  createSunShadowResources();
  createSunShadowFarResources();
  createTerrainHeightResources();
  createRRGuideRelaxResources();
  createVolumetricCloudResources(width, height);
  const std::vector<uint8_t> resolveCode =
      loadSpv("shaders/volumetric_cloud_resolve.comp.spv");
  const std::vector<uint8_t> compositeCode =
      loadSpv("shaders/volumetric_cloud_composite.comp.spv");
  const std::vector<uint8_t> lightCode =
      loadSpv("shaders/volumetric_light.comp.spv");
  VkShaderModule resolveShader = createShaderModule(g_device, resolveCode);
  VkShaderModule compositeShader = createShaderModule(g_device, compositeCode);
  VkShaderModule lightShader = createShaderModule(g_device, lightCode);
  try {
    VkPipelineLayoutCreateInfo renderLayoutInfo{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    renderLayoutInfo.setLayoutCount = 1u;
    renderLayoutInfo.pSetLayouts = &g_volumetricCloudRenderSetLayout;
    check(vkCreatePipelineLayout(g_device, &renderLayoutInfo, nullptr,
                                 &g_volumetricCloudRenderPipelineLayout),
          "volumetric cloud render pipeline layout failed");
    VkPipelineLayoutCreateInfo resolveLayoutInfo{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    resolveLayoutInfo.setLayoutCount = 1u;
    resolveLayoutInfo.pSetLayouts = &g_volumetricCloudResolveSetLayout;
    VkPushConstantRange prevFlash{VK_SHADER_STAGE_COMPUTE_BIT,0u,sizeof(float)};
    resolveLayoutInfo.pushConstantRangeCount = 1;
    resolveLayoutInfo.pPushConstantRanges = &prevFlash;
    check(vkCreatePipelineLayout(g_device, &resolveLayoutInfo, nullptr,
                                 &g_volumetricCloudResolvePipelineLayout),
          "volumetric cloud resolve pipeline layout failed");
    VkPipelineLayoutCreateInfo compositeLayoutInfo{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    compositeLayoutInfo.setLayoutCount = 1u;
    compositeLayoutInfo.pSetLayouts = &g_volumetricCloudCompositeSetLayout;
    VkPushConstantRange compositePushRange{};
    compositePushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    compositePushRange.offset = 0u;
    compositePushRange.size = sizeof(CloudCompositePush);
    compositeLayoutInfo.pushConstantRangeCount = 1u;
    compositeLayoutInfo.pPushConstantRanges = &compositePushRange;
    check(vkCreatePipelineLayout(g_device, &compositeLayoutInfo, nullptr,
                                 &g_volumetricCloudCompositePipelineLayout),
          "volumetric cloud composite pipeline layout failed");
    VkPipelineLayoutCreateInfo lightLayoutInfo{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    lightLayoutInfo.setLayoutCount = 1u;
    lightLayoutInfo.pSetLayouts = &g_volumetricLightSetLayout;
    check(vkCreatePipelineLayout(g_device, &lightLayoutInfo, nullptr,
                                 &g_volumetricLightPipelineLayout),
          "volumetric light pipeline layout failed");
    VkPipelineShaderStageCreateInfo renderStage{
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    renderStage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    renderStage.module = resolveShader;
    renderStage.pName = "main";
    if (g_cloudV4AtlasView != VK_NULL_HANDLE &&
        g_volumetricCloudRenderPipelineV3 == VK_NULL_HANDLE) {
      try {
        const std::vector<uint8_t> renderCodeV3 =
            loadSpv("shaders/volumetric_clouds_v5.comp.spv");
        VkShaderModule renderShaderV3 =
            createShaderModule(g_device, renderCodeV3);
        VkPipelineShaderStageCreateInfo renderStageV3{
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        renderStageV3.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        renderStageV3.module = renderShaderV3;
        renderStageV3.pName = "main";
        VkComputePipelineCreateInfo renderPipelineInfoV3{
            VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        renderPipelineInfoV3.stage = renderStageV3;
        renderPipelineInfoV3.layout = g_volumetricCloudRenderPipelineLayout;
        const VkResult v3Result = vkCreateComputePipelines(
            g_device, getSharedPipelineCache(), 1u, &renderPipelineInfoV3,
            nullptr, &g_volumetricCloudRenderPipelineV3);
        vkDestroyShaderModule(g_device, renderShaderV3, nullptr);
        if (v3Result != VK_SUCCESS) {
          g_volumetricCloudRenderPipelineV3 = VK_NULL_HANDLE;
          RTLog("[CLOUD V5] pipeline creation failed (" +
                std::to_string(static_cast<int>(v3Result)) +
                "), no cloud render pass this session");
        } else {
          RTLog("[CLOUD V5] v5 cloud pipeline created");
        }
      } catch (const std::exception &error) {
        g_volumetricCloudRenderPipelineV3 = VK_NULL_HANDLE;
        RTLog(std::string("[CLOUD V5] shader unavailable (") + error.what() +
              "), no cloud render pass this session");
      }
    }
    // =====================================================================
    // 2026-11-15：体积雾 froxel 重构的两个 compute pass。
    // 失败时保持句柄为 NULL ⇒ recordFogFroxelPasses() 直接跳过 ⇒
    // v5 采样的两张屏幕图未写入（雾消失）——开发期可接受，日志会说明原因。
    // =====================================================================
    if (g_fogFroxelDensityPipeline == VK_NULL_HANDLE) {
      try {
        const std::vector<uint8_t> densityCode =
            loadSpv("shaders/fog_froxel_density.comp.spv");
        VkShaderModule densityShader =
            createShaderModule(g_device, densityCode);

        VkPushConstantRange froxelPush{};
        froxelPush.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        froxelPush.offset = 0u;
        froxelPush.size = 16u;
        VkPipelineLayoutCreateInfo froxelLayoutInfo{
            VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        froxelLayoutInfo.setLayoutCount = 1u;
        froxelLayoutInfo.pSetLayouts = &g_volumetricCloudRenderSetLayout;
        froxelLayoutInfo.pushConstantRangeCount = 1u;
        froxelLayoutInfo.pPushConstantRanges = &froxelPush;
        check(vkCreatePipelineLayout(g_device, &froxelLayoutInfo, nullptr,
                                     &g_fogFroxelDensityPipelineLayout),
              "fog froxel density pipeline layout failed");

        VkPipelineShaderStageCreateInfo froxelStage{
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        froxelStage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        froxelStage.module = densityShader;
        froxelStage.pName = "main";
        VkComputePipelineCreateInfo froxelPipelineInfo{
            VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        froxelPipelineInfo.stage = froxelStage;
        froxelPipelineInfo.layout = g_fogFroxelDensityPipelineLayout;
        const VkResult densityResult = vkCreateComputePipelines(
            g_device, getSharedPipelineCache(), 1u, &froxelPipelineInfo,
            nullptr, &g_fogFroxelDensityPipeline);
        vkDestroyShaderModule(g_device, densityShader, nullptr);
        if (densityResult == VK_SUCCESS) {
          RTLog("[FOG FROXEL] density pass created");
          const auto rainCode = loadSpv("shaders/rain_ground.comp.spv");
          VkShaderModule rainShader = createShaderModule(g_device, rainCode);
          froxelPipelineInfo.stage.module = rainShader;
          const VkResult rainResult = vkCreateComputePipelines(
              g_device, getSharedPipelineCache(), 1, &froxelPipelineInfo,
              nullptr, &g_rainGroundPipeline);
          vkDestroyShaderModule(g_device, rainShader, nullptr);
          if (rainResult != VK_SUCCESS)
            RTLog("[FOG] ground rain simulation unavailable");
        } else {
          RTLog("[FOG FROXEL] density pass creation failed (" +
                std::to_string(static_cast<int>(densityResult)) + ")");
        }
      } catch (const std::exception &error) {
        RTLog(std::string("[FOG FROXEL] density pass unavailable (") +
              error.what() + ")");
      }
    }
    if (g_fogFroxelLightPipeline == VK_NULL_HANDLE) {
      try {
        const std::vector<uint8_t> lightCode =
            loadSpv("shaders/fog_froxel_light.comp.spv");
        VkShaderModule fogLightShader = createShaderModule(g_device, lightCode);

        VkPushConstantRange froxelPush{};
        froxelPush.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        froxelPush.offset = 0u;
        froxelPush.size = 16u;
        VkPipelineLayoutCreateInfo froxelLayoutInfo{
            VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        froxelLayoutInfo.setLayoutCount = 1u;
        froxelLayoutInfo.pSetLayouts = &g_volumetricCloudRenderSetLayout;
        froxelLayoutInfo.pushConstantRangeCount = 1u;
        froxelLayoutInfo.pPushConstantRanges = &froxelPush;
        check(vkCreatePipelineLayout(g_device, &froxelLayoutInfo, nullptr,
                                     &g_fogFroxelLightPipelineLayout),
              "fog froxel light pipeline layout failed");

        VkPipelineShaderStageCreateInfo froxelStage{
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        froxelStage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        froxelStage.module = fogLightShader;
        froxelStage.pName = "main";
        VkComputePipelineCreateInfo froxelPipelineInfo{
            VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        froxelPipelineInfo.stage = froxelStage;
        froxelPipelineInfo.layout = g_fogFroxelLightPipelineLayout;
        const VkResult lightResult = vkCreateComputePipelines(
            g_device, getSharedPipelineCache(), 1u, &froxelPipelineInfo,
            nullptr, &g_fogFroxelLightPipeline);
        vkDestroyShaderModule(g_device, fogLightShader, nullptr);
        if (lightResult == VK_SUCCESS) {
          RTLog("[FOG FROXEL] light pass created");
        } else {
          RTLog("[FOG FROXEL] light pass creation failed (" +
                std::to_string(static_cast<int>(lightResult)) + ")");
        }
      } catch (const std::exception &error) {
        RTLog(std::string("[FOG FROXEL] light pass unavailable (") +
              error.what() + ")");
      }
    }
    if (g_fogScreenApplyPipeline == VK_NULL_HANDLE) {
      try {
        const std::vector<uint8_t> applyCode =
            loadSpv("shaders/fog_screen_apply.comp.spv");
        VkShaderModule applyShader = createShaderModule(g_device, applyCode);

        VkPushConstantRange applyPush{};
        applyPush.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        applyPush.offset = 0u;
        applyPush.size = 32u;
        VkPipelineLayoutCreateInfo applyLayoutInfo{
            VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        applyLayoutInfo.setLayoutCount = 1u;
        applyLayoutInfo.pSetLayouts = &g_volumetricCloudRenderSetLayout;
        applyLayoutInfo.pushConstantRangeCount = 1u;
        applyLayoutInfo.pPushConstantRanges = &applyPush;
        check(vkCreatePipelineLayout(g_device, &applyLayoutInfo, nullptr,
                                     &g_fogScreenApplyPipelineLayout),
              "fog screen apply pipeline layout failed");

        VkPipelineShaderStageCreateInfo applyStage{
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        applyStage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        applyStage.module = applyShader;
        applyStage.pName = "main";
        VkComputePipelineCreateInfo applyPipelineInfo{
            VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        applyPipelineInfo.stage = applyStage;
        applyPipelineInfo.layout = g_fogScreenApplyPipelineLayout;
        const VkResult applyResult = vkCreateComputePipelines(
            g_device, getSharedPipelineCache(), 1u, &applyPipelineInfo, nullptr,
            &g_fogScreenApplyPipeline);
        vkDestroyShaderModule(g_device, applyShader, nullptr);
        if (applyResult == VK_SUCCESS) {
          RTLog("[FOG FROXEL] apply pass created");
        } else {
          RTLog("[FOG FROXEL] apply pass creation failed (" +
                std::to_string(static_cast<int>(applyResult)) + ")");
        }
      } catch (const std::exception &error) {
        RTLog(std::string("[FOG FROXEL] apply pass unavailable (") +
              error.what() + ")");
      }
    }
    if (g_fogScreenMarchPipeline == VK_NULL_HANDLE) {
      try {
        const std::vector<uint8_t> marchCode =
            loadSpv("shaders/fog_screen_march.comp.spv");
        VkShaderModule marchShader = createShaderModule(g_device, marchCode);

        VkPipelineLayoutCreateInfo marchLayoutInfo{
            VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        marchLayoutInfo.setLayoutCount = 1u;
        marchLayoutInfo.pSetLayouts = &g_volumetricCloudRenderSetLayout;
        check(vkCreatePipelineLayout(g_device, &marchLayoutInfo, nullptr,
                                     &g_fogScreenMarchPipelineLayout),
              "fog screen march pipeline layout failed");

        VkPipelineShaderStageCreateInfo marchStage{
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        marchStage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        marchStage.module = marchShader;
        marchStage.pName = "main";
        VkComputePipelineCreateInfo marchPipelineInfo{
            VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        marchPipelineInfo.stage = marchStage;
        marchPipelineInfo.layout = g_fogScreenMarchPipelineLayout;
        const VkResult marchResult = vkCreateComputePipelines(
            g_device, getSharedPipelineCache(), 1u, &marchPipelineInfo, nullptr,
            &g_fogScreenMarchPipeline);
        vkDestroyShaderModule(g_device, marchShader, nullptr);
        if (marchResult == VK_SUCCESS) {
          RTLog("[FOG FROXEL] screen march pass created");
        } else {
          RTLog("[FOG FROXEL] screen march pass creation failed (" +
                std::to_string(static_cast<int>(marchResult)) + ")");
        }
      } catch (const std::exception &error) {
        RTLog(std::string("[FOG FROXEL] screen march pass unavailable (") +
              error.what() + ")");
      }
    }
    if (g_fogFroxelCompositePipeline == VK_NULL_HANDLE) {
      try {
        const std::vector<uint8_t> compositeCode =
            loadSpv("shaders/fog_froxel_composite.comp.spv");
        VkShaderModule froxelCompositeShader =
            createShaderModule(g_device, compositeCode);

        VkPushConstantRange froxelPush{};
        froxelPush.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        froxelPush.offset = 0u;
        froxelPush.size = 16u;
        VkPipelineLayoutCreateInfo froxelLayoutInfo{
            VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        froxelLayoutInfo.setLayoutCount = 1u;
        froxelLayoutInfo.pSetLayouts = &g_volumetricCloudRenderSetLayout;
        froxelLayoutInfo.pushConstantRangeCount = 1u;
        froxelLayoutInfo.pPushConstantRanges = &froxelPush;
        check(vkCreatePipelineLayout(g_device, &froxelLayoutInfo, nullptr,
                                     &g_fogFroxelCompositePipelineLayout),
              "fog froxel composite pipeline layout failed");

        VkPipelineShaderStageCreateInfo froxelStage{
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        froxelStage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        froxelStage.module = froxelCompositeShader;
        froxelStage.pName = "main";
        VkComputePipelineCreateInfo froxelPipelineInfo{
            VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        froxelPipelineInfo.stage = froxelStage;
        froxelPipelineInfo.layout = g_fogFroxelCompositePipelineLayout;
        const VkResult compositeResult = vkCreateComputePipelines(
            g_device, getSharedPipelineCache(), 1u, &froxelPipelineInfo,
            nullptr, &g_fogFroxelCompositePipeline);
        vkDestroyShaderModule(g_device, froxelCompositeShader, nullptr);
        if (compositeResult == VK_SUCCESS) {
          RTLog("[FOG FROXEL] composite pass created");
        } else {
          RTLog("[FOG FROXEL] composite pass creation failed (" +
                std::to_string(static_cast<int>(compositeResult)) + ")");
        }
      } catch (const std::exception &error) {
        RTLog(std::string("[FOG FROXEL] composite pass unavailable (") +
              error.what() + ")");
      }
    }
    VkPipelineShaderStageCreateInfo resolveStage = renderStage;
    resolveStage.module = resolveShader;
    VkComputePipelineCreateInfo resolvePipelineInfo{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    resolvePipelineInfo.stage = resolveStage;
    resolvePipelineInfo.layout = g_volumetricCloudResolvePipelineLayout;
    check(vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u,
                                   &resolvePipelineInfo, nullptr,
                                   &g_volumetricCloudResolvePipeline),
          "volumetric cloud resolve pipeline failed");
    VkPipelineShaderStageCreateInfo compositeStage = renderStage;
    compositeStage.module = compositeShader;
    VkComputePipelineCreateInfo compositePipelineInfo{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    compositePipelineInfo.stage = compositeStage;
    compositePipelineInfo.layout = g_volumetricCloudCompositePipelineLayout;
    check(vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u,
                                   &compositePipelineInfo, nullptr,
                                   &g_volumetricCloudCompositePipeline),
          "volumetric cloud composite pipeline failed");
    VkPipelineShaderStageCreateInfo lightStage = renderStage;
    lightStage.module = lightShader;
    VkComputePipelineCreateInfo lightPipelineInfo{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    lightPipelineInfo.stage = lightStage;
    lightPipelineInfo.layout = g_volumetricLightPipelineLayout;
    check(vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u,
                                   &lightPipelineInfo, nullptr,
                                   &g_volumetricLightPipeline),
          "volumetric light pipeline failed");

    const std::vector<uint8_t> godRayCompositeCode =
        loadSpv("shaders/god_ray_composite.comp.spv");
    VkShaderModule godRayCompositeShader =
        createShaderModule(g_device, godRayCompositeCode);
    VkPipelineLayoutCreateInfo godRayLayoutInfo{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    godRayLayoutInfo.setLayoutCount = 1u;
    godRayLayoutInfo.pSetLayouts = &g_godRayCompositeSetLayout;
    check(vkCreatePipelineLayout(g_device, &godRayLayoutInfo, nullptr,
                                 &g_godRayCompositePipelineLayout),
          "god ray composite pipeline layout failed");
    VkPipelineShaderStageCreateInfo godRayStage{
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    godRayStage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    godRayStage.module = godRayCompositeShader;
    godRayStage.pName = "main";
    VkComputePipelineCreateInfo godRayPipelineInfo{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    godRayPipelineInfo.stage = godRayStage;
    godRayPipelineInfo.layout = g_godRayCompositePipelineLayout;
    const VkResult godRayPipelineResult = vkCreateComputePipelines(
        g_device, getSharedPipelineCache(), 1u, &godRayPipelineInfo, nullptr,
        &g_godRayCompositePipeline);
    vkDestroyShaderModule(g_device, godRayCompositeShader, nullptr);
    check(godRayPipelineResult, "god ray composite pipeline failed");

    {
      const std::vector<uint8_t> atrousCode =
          loadSpv("shaders/volumetric_cloud_atrous.comp.spv");
      VkShaderModule atrousShader = createShaderModule(g_device, atrousCode);
      VkPushConstantRange atrousPushRange{};
      atrousPushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
      atrousPushRange.offset = 0u;
      atrousPushRange.size = 16u;
      VkPipelineLayoutCreateInfo atrousPipelineLayoutInfo{
          VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      atrousPipelineLayoutInfo.setLayoutCount = 1u;
      atrousPipelineLayoutInfo.pSetLayouts = &g_volumetricCloudAtrousSetLayout;
      atrousPipelineLayoutInfo.pushConstantRangeCount = 1u;
      atrousPipelineLayoutInfo.pPushConstantRanges = &atrousPushRange;
      check(vkCreatePipelineLayout(g_device, &atrousPipelineLayoutInfo, nullptr,
                                   &g_volumetricCloudAtrousPipelineLayout),
            "cloud atrous pipeline layout failed");
      VkPipelineShaderStageCreateInfo atrousStage{
          VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
      atrousStage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      atrousStage.module = atrousShader;
      atrousStage.pName = "main";
      VkComputePipelineCreateInfo atrousPipelineInfo{
          VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      atrousPipelineInfo.stage = atrousStage;
      atrousPipelineInfo.layout = g_volumetricCloudAtrousPipelineLayout;
      const VkResult atrousPipelineResult = vkCreateComputePipelines(
          g_device, getSharedPipelineCache(), 1u, &atrousPipelineInfo, nullptr,
          &g_volumetricCloudAtrousPipeline);
      vkDestroyShaderModule(g_device, atrousShader, nullptr);
      check(atrousPipelineResult, "cloud atrous pipeline failed");
    }
  } catch (...) {
    vkDestroyShaderModule(g_device, resolveShader, nullptr);
    vkDestroyShaderModule(g_device, compositeShader, nullptr);
    vkDestroyShaderModule(g_device, lightShader, nullptr);
    destroyVolumetricCloudResources();
    throw;
  }
  vkDestroyShaderModule(g_device, resolveShader, nullptr);
  vkDestroyShaderModule(g_device, compositeShader, nullptr);
  vkDestroyShaderModule(g_device, lightShader, nullptr);
  RTLog("[CLOUD] full-resolution world-anchored render, temporal resolve, and "
        "composite pipelines created");
}

// ═══════════════════════════════════════════════════════════════════════════
// 2026-10-27 云着色器**热重载**：改完 SPV 不用再冷启游戏。
//
// 为什么原来必须重启：管线只在 createVolumetricCloudPipeline() 里建一次，而那个
// 函数被 volumetricCloudBindingsMatchCurrentSizes() 挡住（尺寸不变就直接
// return）。
//
// 这里的做法：每 ~20 帧 stat 一次这 4 个 SPV 的修改时间，一变就用**现有布局**
// 重建对应的 compute pipeline，并清掉云的时域历史（避免旧画面残留）。
//
// 覆盖范围：volumetric_clouds_v5 / cloud_resolve / cloud_composite /
// volumetric_light —— 也就是"改密度装配、廓形、受光、合成"这些都能即时看。
// 不覆盖：cloud_v5_noise（烘焙器）。改 hpRenderBase/Detail/Weather
// 这类**烘焙函数** 仍需要重启（3D 体积在启动时烘一次，重烘要重建 image +
// 描述符，风险大不值当）。
// ═══════════════════════════════════════════════════════════════════════════
uint64_t cloudSpvStampOf(const char *relative) {
  const std::string path = ResolveRTXRuntimePath(relative);
  WIN32_FILE_ATTRIBUTE_DATA data{};
  if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data)) {
    return 0ull;
  }
  return (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
         static_cast<uint64_t>(data.ftLastWriteTime.dwLowDateTime);
}
uint64_t cloudSpvStampAll() {
  // 2026-11-15：加入体积雾 froxel 的三个 pass（密度 / 光照 / 合成）。
  static const char *const kFiles[] = {
      "shaders/rain_ground.comp.spv",
      "shaders/cloud_shadow_cache.comp.spv",
      "shaders/volumetric_clouds_v5.comp.spv",
      "shaders/volumetric_cloud_resolve.comp.spv",
      "shaders/volumetric_cloud_composite.comp.spv",
      "shaders/volumetric_light.comp.spv",
      "shaders/fog_froxel_density.comp.spv",
      "shaders/fog_froxel_light.comp.spv",
      "shaders/fog_froxel_composite.comp.spv",
      "shaders/fog_screen_apply.comp.spv",
      "shaders/fog_screen_march.comp.spv",
  };
  uint64_t stamp = 1469598103934665603ull;
  for (const char *file : kFiles) {
    stamp ^= cloudSpvStampOf(file);
    stamp *= 1099511628211ull;
  }
  return stamp;
}
void hotReloadVolumetricCloudPipelines() {
  if (g_device == VK_NULL_HANDLE)
    return;
  if (g_volumetricCloudRenderPipelineLayout == VK_NULL_HANDLE)
    return;
  vkDeviceWaitIdle(g_device);

  bool any = false;
  auto replace = [&any](const char *spv, VkPipelineLayout layout,
                        VkPipeline *target, const char *tag) {
    // 2026-11-15：layout 为空时不能建管线（vkCreateComputePipelines 传 NULL
    // layout 会直接崩驱动）。云资源重建会把 froxel 的 layout 置 NULL 再重建，
    // 热重载若恰好撞进这个窗口就会闪退。
    if (layout == VK_NULL_HANDLE) {
      RTLog(std::string("[CLOUD HOT] skip ") + tag + " (layout null)");
      return;
    }
    try {
      const std::vector<uint8_t> code = loadSpv(spv);
      VkShaderModule module = createShaderModule(g_device, code);
      VkPipelineShaderStageCreateInfo stage{
          VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
      stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      stage.module = module;
      stage.pName = "main";
      VkComputePipelineCreateInfo info{
          VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      info.stage = stage;
      info.layout = layout;
      VkPipeline fresh = VK_NULL_HANDLE;
      const VkResult result = vkCreateComputePipelines(
          g_device, getSharedPipelineCache(), 1u, &info, nullptr, &fresh);
      vkDestroyShaderModule(g_device, module, nullptr);
      if (result == VK_SUCCESS && fresh != VK_NULL_HANDLE) {
        if (*target != VK_NULL_HANDLE) {
          vkDestroyPipeline(g_device, *target, nullptr);
        }
        *target = fresh;
        any = true;
        RTLog(std::string("[CLOUD HOT] reloaded ") + tag);
      } else {
        RTLog(std::string("[CLOUD HOT] create failed ") + tag + " (" +
              std::to_string(static_cast<int>(result)) + ")，保留旧管线");
      }
    } catch (const std::exception &error) {
      RTLog(std::string("[CLOUD HOT] ") + tag + " 读取失败: " + error.what());
    }
  };

  replace("shaders/volumetric_clouds_v5.comp.spv",
          g_volumetricCloudRenderPipelineLayout,
          &g_volumetricCloudRenderPipelineV3, "render");
  extern void hotReloadCloudV10ShadowCachePipeline();
  hotReloadCloudV10ShadowCachePipeline();
  replace("shaders/volumetric_cloud_resolve.comp.spv",
          g_volumetricCloudResolvePipelineLayout,
          &g_volumetricCloudResolvePipeline, "resolve");
  replace("shaders/volumetric_cloud_composite.comp.spv",
          g_volumetricCloudCompositePipelineLayout,
          &g_volumetricCloudCompositePipeline, "composite");
  replace("shaders/volumetric_light.comp.spv", g_volumetricLightPipelineLayout,
          &g_volumetricLightPipeline, "light");
  // 2026-11-15：froxel 三件套也支持热重载（调块状/噪点/漏光时不必重启）。
  replace("shaders/fog_froxel_density.comp.spv",
          g_fogFroxelDensityPipelineLayout, &g_fogFroxelDensityPipeline,
          "fogfroxel-density");
  replace("shaders/rain_ground.comp.spv", g_fogFroxelDensityPipelineLayout,
          &g_rainGroundPipeline, "rain-ground");
  replace("shaders/fog_froxel_light.comp.spv", g_fogFroxelLightPipelineLayout,
          &g_fogFroxelLightPipeline, "fogfroxel-light");
  replace("shaders/fog_froxel_composite.comp.spv",
          g_fogFroxelCompositePipelineLayout, &g_fogFroxelCompositePipeline,
          "fogfroxel-composite");
  replace("shaders/fog_screen_apply.comp.spv", g_fogScreenApplyPipelineLayout,
          &g_fogScreenApplyPipeline, "fogfroxel-apply");
  replace("shaders/fog_screen_march.comp.spv", g_fogScreenMarchPipelineLayout,
          &g_fogScreenMarchPipeline, "fog-screen-march");

  if (any) {
    g_volumetricCloudHistoryNeedsClear.store(true);
    RTLog("[CLOUD HOT] cloud history cleared");
  }
}
void maybeHotReloadVolumetricCloudShaders() {
  if (++g_cloudSpvWatchCountdown < 120)
    return;
  g_cloudSpvWatchCountdown = 0;
  const uint64_t now = cloudSpvStampAll();
  if (g_cloudSpvStampSeen == 0ull) {
    g_cloudSpvStampSeen = now;
    return;
  }
  if (now == g_cloudSpvStampSeen)
    return;
  g_cloudSpvStampSeen = now;
  hotReloadVolumetricCloudPipelines();
}
// ===========================================================================
// 2026-11-12：云影图（cloud shadow map）
//
// 供体积雾的"云隙光"查询：从云层沿太阳方向积分光学厚度，输出 exp(-τ)。
// 与主云 pass 用同一个密度函数（rt_cloud_shadow.comp 调
// hpEvaluateCloudProperties）， 所以光柱与真实云隙在位置上一致。
//
// 资源全部**懒创建**，并把结果挂到云 pass 描述符集的 binding 14 上
// （render set 可能比本 pass 晚创建，所以每次记录时检查是否需要重绑）。
// 任何一步失败都只让云隙光退化（binding 14 保持未绑定 → 雾侧回落到旧噪声），
// 不影响云/雾本身。
// ===========================================================================
namespace {
constexpr uint32_t CLOUD_SHADOW_RES = 256u;

VkImage g_cloudShadowImage = VK_NULL_HANDLE;
VkDeviceMemory g_cloudShadowMemory = VK_NULL_HANDLE;
VkImageView g_cloudShadowView = VK_NULL_HANDLE;
VkSampler g_cloudShadowSampler = VK_NULL_HANDLE;
VkDescriptorSetLayout g_cloudShadowSetLayout = VK_NULL_HANDLE;
VkDescriptorPool g_cloudShadowPool = VK_NULL_HANDLE;
VkDescriptorSet g_cloudShadowSet = VK_NULL_HANDLE;
VkPipelineLayout g_cloudShadowPipelineLayout = VK_NULL_HANDLE;
VkPipeline g_cloudShadowPipeline = VK_NULL_HANDLE;
bool g_cloudShadowFailed = false;
bool g_cloudShadowLayoutReady = false;
uint64_t s_lodCloudShadowFrame = UINT64_MAX;
VkDescriptorSet g_cloudShadowBoundSet = VK_NULL_HANDLE;
uint64_t g_cloudShadowBoundGen = 0u;
VkDescriptorSet g_cloudShadowLightBoundSet = VK_NULL_HANDLE;
uint64_t g_cloudShadowLightBoundGen = 0u;
uint64_t g_cloudPrepassDoneFrame = UINT64_MAX;

bool createCloudShadowPass() {
  if (g_cloudShadowPipeline != VK_NULL_HANDLE) {
    return true;
  }
  if (g_cloudShadowFailed || g_device == VK_NULL_HANDLE ||
      g_physicalDevice == VK_NULL_HANDLE ||
      g_cameraUboBuffer == VK_NULL_HANDLE ||
      g_cloudBaseNoiseView == VK_NULL_HANDLE) {
    return false;
  }

  try {
    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imageInfo.extent = {CLOUD_SHADOW_RES, CLOUD_SHADOW_RES, 1u};
    imageInfo.mipLevels = 1u;
    imageInfo.arrayLayers = 1u;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateImage(g_device, &imageInfo, nullptr, &g_cloudShadowImage),
          "cloud shadow image create failed");

    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(g_device, g_cloudShadowImage, &requirements);
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex =
        findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(
        vkAllocateMemory(g_device, &allocation, nullptr, &g_cloudShadowMemory),
        "cloud shadow memory allocate failed");
    check(vkBindImageMemory(g_device, g_cloudShadowImage, g_cloudShadowMemory,
                            0u),
          "cloud shadow image bind failed");

    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = g_cloudShadowImage;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = 1u;
    viewInfo.subresourceRange.layerCount = 1u;
    check(vkCreateImageView(g_device, &viewInfo, nullptr, &g_cloudShadowView),
          "cloud shadow view create failed");

    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.maxLod = 0.0f;
    check(
        vkCreateSampler(g_device, &samplerInfo, nullptr, &g_cloudShadowSampler),
        "cloud shadow sampler create failed");

    VkDescriptorSetLayoutBinding bindings[6]{};
    bindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    for (uint32_t i = 1u; i < 4u; ++i) {
      bindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    }
    bindings[4] = {4u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[5] = {5u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo layoutInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = 6u;
    layoutInfo.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(g_device, &layoutInfo, nullptr,
                                      &g_cloudShadowSetLayout),
          "cloud shadow set layout failed");

    VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4u},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u}};
    VkDescriptorPoolCreateInfo poolInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 1u;
    poolInfo.poolSizeCount = 3u;
    poolInfo.pPoolSizes = poolSizes;
    check(vkCreateDescriptorPool(g_device, &poolInfo, nullptr,
                                 &g_cloudShadowPool),
          "cloud shadow pool failed");

    VkDescriptorSetAllocateInfo setAllocation{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    setAllocation.descriptorPool = g_cloudShadowPool;
    setAllocation.descriptorSetCount = 1u;
    setAllocation.pSetLayouts = &g_cloudShadowSetLayout;
    check(vkAllocateDescriptorSets(g_device, &setAllocation, &g_cloudShadowSet),
          "cloud shadow set allocate failed");

    VkDescriptorBufferInfo cameraInfo{};
    cameraInfo.buffer = g_cameraUboBuffer;
    cameraInfo.range = sizeof(CameraUBO);

    VkDescriptorImageInfo weatherInfo{};
    weatherInfo.sampler =
        g_cloudV4AtlasView ? g_cloudV4AtlasSampler : g_cloudBaseNoiseSampler;
    weatherInfo.imageView =
        g_cloudV4AtlasView ? g_cloudV4AtlasView : g_cloudBaseNoiseView;
    weatherInfo.imageLayout = g_cloudV4AtlasView
                                  ? VK_IMAGE_LAYOUT_GENERAL
                                  : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    const bool useDynamic =
        (g_dynamicSkyCloudMode.load() == 1) && ensureCloudDynamicResources();
    VkDescriptorImageInfo baseInfo{};
    baseInfo.sampler = useDynamic ? g_cloudDynamicFormationSampler
                              : (g_cloudV4BaseView ? g_cloudV4BaseSampler
                                                   : g_cloudBaseNoiseSampler);
    baseInfo.imageView =
        useDynamic ? g_cloudDynamicFormationView
               : (g_cloudV4BaseView ? g_cloudV4BaseView : g_cloudBaseNoiseView);
    baseInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkDescriptorImageInfo erosionInfo{};
    erosionInfo.sampler =
        useDynamic ? g_cloudDynamicCellsSampler
               : (g_cloudV4WorleyView
                      ? g_cloudV4WorleySampler
                      : (g_cloudV3CurlView ? g_cloudV3CurlSampler
                                           : g_cloudBaseNoiseSampler));
    erosionInfo.imageView =
        useDynamic ? g_cloudDynamicCellsView
               : (g_cloudV4WorleyView
                      ? g_cloudV4WorleyView
                      : (g_cloudV3CurlView ? g_cloudV3CurlView
                                           : g_cloudBaseNoiseView));
    erosionInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkDescriptorImageInfo storageInfo{};
    storageInfo.imageView = g_cloudShadowView;
    storageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkDescriptorImageInfo profile2dInfo{};
    const bool useProf2d = (useDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE &&
                            g_cloudDynamicProfile2dSampler != VK_NULL_HANDLE);
    profile2dInfo.sampler =
        useProf2d ? g_cloudDynamicProfile2dSampler : weatherInfo.sampler;
    profile2dInfo.imageView =
        useProf2d ? g_cloudDynamicProfile2dView : weatherInfo.imageView;
    profile2dInfo.imageLayout =
        useProf2d ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                  : weatherInfo.imageLayout;

    VkWriteDescriptorSet writes[6]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudShadowSet,
                 0u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                 nullptr,
                 &cameraInfo,
                 nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudShadowSet,
                 1u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &weatherInfo,
                 nullptr,
                 nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudShadowSet,
                 2u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &baseInfo,
                 nullptr,
                 nullptr};
    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudShadowSet,
                 3u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &erosionInfo,
                 nullptr,
                 nullptr};
    writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudShadowSet,
                 4u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 &storageInfo,
                 nullptr,
                 nullptr};
    writes[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudShadowSet,
                 5u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &profile2dInfo,
                 nullptr,
                 nullptr};
    vkUpdateDescriptorSets(g_device, 6u, writes, 0u, nullptr);

    const std::vector<uint8_t> code =
        loadSpv("shaders/rt_cloud_shadow.comp.spv");
    VkShaderModule shader = createShaderModule(g_device, code);

    VkPipelineLayoutCreateInfo pipelineLayoutInfo{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipelineLayoutInfo.setLayoutCount = 1u;
    pipelineLayoutInfo.pSetLayouts = &g_cloudShadowSetLayout;
    check(vkCreatePipelineLayout(g_device, &pipelineLayoutInfo, nullptr,
                                 &g_cloudShadowPipelineLayout),
          "cloud shadow pipeline layout failed");

    VkPipelineShaderStageCreateInfo stage{
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stage.module = shader;
    stage.pName = "main";

    VkComputePipelineCreateInfo pipelineInfo{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipelineInfo.stage = stage;
    pipelineInfo.layout = g_cloudShadowPipelineLayout;
    check(vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u,
                                   &pipelineInfo, nullptr,
                                   &g_cloudShadowPipeline),
          "cloud shadow pipeline failed");

    vkDestroyShaderModule(g_device, shader, nullptr);

    RTLog("[CLOUD SHADOW] map ready (256x256, extent 512)");
    return true;
  } catch (...) {
    RTLog("[CLOUD SHADOW] creation failed; cloud gap light stays off");
    g_cloudShadowFailed = true;
    return false;
  }
}

void syncCloudShadowDescriptors() {
  if (g_cloudShadowView == VK_NULL_HANDLE ||
      g_cloudShadowSampler == VK_NULL_HANDLE) {
    return;
  }
  if ((g_cloudShadowBoundSet != g_volumetricCloudRenderSet ||
       (kCLOUD_DESCRIPTOR_GENERATION_GUARD &&
        g_cloudShadowBoundGen != g_volumetricCloudSetGeneration)) &&
      g_volumetricCloudRenderSet != VK_NULL_HANDLE) {
    VkDescriptorImageInfo info{};
    info.sampler = g_cloudShadowSampler;
    info.imageView = g_cloudShadowView;
    info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = g_volumetricCloudRenderSet;
    write.dstBinding = 14u;
    write.descriptorCount = 1u;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vkUpdateDescriptorSets(g_device, 1u, &write, 0u, nullptr);

    g_cloudShadowBoundSet = g_volumetricCloudRenderSet;
    g_cloudShadowBoundGen = g_volumetricCloudSetGeneration;
  }
  if ((g_cloudShadowLightBoundSet != g_volumetricLightSet ||
       (kCLOUD_DESCRIPTOR_GENERATION_GUARD &&
        g_cloudShadowLightBoundGen != g_volumetricCloudSetGeneration)) &&
      g_volumetricLightSet != VK_NULL_HANDLE) {
    VkDescriptorImageInfo info{};
    info.sampler = g_cloudShadowSampler;
    info.imageView = g_cloudShadowView;
    info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = g_volumetricLightSet;
    write.dstBinding = 1u;
    write.descriptorCount = 1u;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vkUpdateDescriptorSets(g_device, 1u, &write, 0u, nullptr);

    g_cloudShadowLightBoundSet = g_volumetricLightSet;
    g_cloudShadowLightBoundGen = g_volumetricCloudSetGeneration;
  }
}

// 记录云影图。每帧一次，256² / 8 = 32×32 组。
bool recordCloudShadowMapInternal(VkCommandBuffer cmd, bool deferTrailingBarrier) {
  if (cmd == VK_NULL_HANDLE || !createCloudShadowPass()) {
    return false;
  }

  syncCloudShadowDescriptors();

  // 2026-11-18：**恢复消费方**。雾的太阳项现在真的按这张图做云隙光
  // （fog_screen_march.comp 里按像素采样 binding 14）。云关着时 shader 会
  // 直接用 1.0（cloudParams1.w < 0.5），所以不必为"云关"清图。
  // 回退：ORION_CLOUD_SHADOW_OFF=1 跳过 dispatch（雾退回无云遮挡）。
  static const bool consumerEnabled = []() {
    const char *raw = std::getenv("ORION_CLOUD_SHADOW_OFF");

    return !(raw != nullptr && raw[0] == '1');
  }();
  if (!consumerEnabled) {
    return false;
  }

  // The map is camera-relative and sampled with the current frame's sun.
  // Reusing it for several frames makes moving cloud edges jump on receivers.
  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.oldLayout = g_cloudShadowLayoutReady ? VK_IMAGE_LAYOUT_GENERAL
                                               : VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = g_cloudShadowImage;
  barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  barrier.subresourceRange.levelCount = 1u;
  barrier.subresourceRange.layerCount = 1u;
  barrier.srcAccessMask =
      g_cloudShadowLayoutReady ? VK_ACCESS_SHADER_READ_BIT : 0u;
  barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd,
                       g_cloudShadowLayoutReady
                           ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                              VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR)
                           : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_cloudShadowPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_cloudShadowPipelineLayout, 0u, 1u,
                          &g_cloudShadowSet, 0u, nullptr);
  vkCmdDispatch(cmd, (CLOUD_SHADOW_RES + 7u) / 8u, (CLOUD_SHADOW_RES + 7u) / 8u,
                1u);

  if (!deferTrailingBarrier) {
    barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                         0u, 0u, nullptr, 0u, nullptr, 1u, &barrier);
  }

  g_cloudShadowLayoutReady = true;
  s_lodCloudShadowFrame = g_perfL10FrameSerial;
  return true;
}

void recordCloudShadowMap(VkCommandBuffer cmd) {
  recordCloudShadowMapInternal(cmd, false);
}

// =======================================================================
// 2026-11-12：太阳可见性体积（S1）
//
// 与云影图同一个套路：懒创建 + 每帧 dispatch + 挂到云 pass 的 binding 15。
// 尺寸固定 64×64×32（相机视锥对齐，深度覆盖 [near, 32] 格）。
// 每 texel 一条朝太阳的 ray query ⇒ 近场太阳遮挡是**真值**，不再依赖
// 阴影图的 PCF 与"无数据"判据（那是洞穴漏光的来源）。
// =======================================================================
constexpr uint32_t SUN_VIS_W = 64u;
constexpr uint32_t SUN_VIS_H = 64u;
constexpr uint32_t SUN_VIS_D = 32u;

VkImage g_sunVisImage = VK_NULL_HANDLE;
VkDeviceMemory g_sunVisMemory = VK_NULL_HANDLE;
VkImageView g_sunVisView = VK_NULL_HANDLE;
VkSampler g_sunVisSampler = VK_NULL_HANDLE;
VkDescriptorSetLayout g_sunVisSetLayout = VK_NULL_HANDLE;
VkDescriptorPool g_sunVisPool = VK_NULL_HANDLE;
VkDescriptorSet g_sunVisSet = VK_NULL_HANDLE;
VkPipelineLayout g_sunVisPipelineLayout = VK_NULL_HANDLE;
VkPipeline g_sunVisPipeline = VK_NULL_HANDLE;
bool g_sunVisFailed = false;
bool g_sunVisLayoutReady = false;
VkDescriptorSet g_sunVisBoundSet = VK_NULL_HANDLE;

// 2026-11-14：binding 1（TLAS）当前写进去的是哪个 g_tlas。
// 与 g_sunShadowTlasHandle / g_terrainHeightTlasHandle 同一套约定。
VkAccelerationStructureKHR g_sunVisTlasHandle = VK_NULL_HANDLE;

bool createSunVisibilityPass() {
  if (g_sunVisPipeline != VK_NULL_HANDLE) {
    return true;
  }
  if (g_sunVisFailed || g_device == VK_NULL_HANDLE ||
      g_physicalDevice == VK_NULL_HANDLE ||
      g_cameraUboBuffer == VK_NULL_HANDLE || g_tlas == VK_NULL_HANDLE) {
    return false;
  }

  try {
    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_3D;
    imageInfo.format = VK_FORMAT_R8_UNORM;
    imageInfo.extent = {SUN_VIS_W, SUN_VIS_H, SUN_VIS_D};
    imageInfo.mipLevels = 1u;
    imageInfo.arrayLayers = 1u;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateImage(g_device, &imageInfo, nullptr, &g_sunVisImage),
          "sun visibility image create failed");

    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(g_device, g_sunVisImage, &requirements);
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex =
        findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(g_device, &allocation, nullptr, &g_sunVisMemory),
          "sun visibility memory allocate failed");
    check(vkBindImageMemory(g_device, g_sunVisImage, g_sunVisMemory, 0u),
          "sun visibility image bind failed");

    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = g_sunVisImage;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_3D;
    viewInfo.format = VK_FORMAT_R8_UNORM;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = 1u;
    viewInfo.subresourceRange.layerCount = 1u;
    check(vkCreateImageView(g_device, &viewInfo, nullptr, &g_sunVisView),
          "sun visibility view create failed");

    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.maxLod = 0.0f;
    check(vkCreateSampler(g_device, &samplerInfo, nullptr, &g_sunVisSampler),
          "sun visibility sampler create failed");

    VkDescriptorSetLayoutBinding bindings[3]{};
    bindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[1] = {1u, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[2] = {2u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo layoutInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = 3u;
    layoutInfo.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(g_device, &layoutInfo, nullptr,
                                      &g_sunVisSetLayout),
          "sun visibility set layout failed");

    VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u},
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u}};
    VkDescriptorPoolCreateInfo poolInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 1u;
    poolInfo.poolSizeCount = 3u;
    poolInfo.pPoolSizes = poolSizes;
    check(vkCreateDescriptorPool(g_device, &poolInfo, nullptr, &g_sunVisPool),
          "sun visibility pool failed");

    VkDescriptorSetAllocateInfo setAllocation{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    setAllocation.descriptorPool = g_sunVisPool;
    setAllocation.descriptorSetCount = 1u;
    setAllocation.pSetLayouts = &g_sunVisSetLayout;
    check(vkAllocateDescriptorSets(g_device, &setAllocation, &g_sunVisSet),
          "sun visibility set allocate failed");

    VkDescriptorBufferInfo cameraInfo{};
    cameraInfo.buffer = g_cameraUboBuffer;
    cameraInfo.range = sizeof(CameraUBO);

    VkDescriptorImageInfo storageInfo{};
    storageInfo.imageView = g_sunVisView;
    storageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkWriteDescriptorSetAccelerationStructureKHR tlasInfo{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    tlasInfo.accelerationStructureCount = 1u;
    tlasInfo.pAccelerationStructures = &g_tlas;

    VkWriteDescriptorSet writes[3]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_sunVisSet,
                 0u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                 nullptr,
                 &cameraInfo,
                 nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_sunVisSet,
                 1u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
                 nullptr,
                 nullptr,
                 nullptr};
    writes[1].pNext = &tlasInfo;
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_sunVisSet,
                 2u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 &storageInfo,
                 nullptr,
                 nullptr};
    vkUpdateDescriptorSets(g_device, 3u, writes, 0u, nullptr);

    const std::vector<uint8_t> code = loadSpv("shaders/rt_sun_volume.comp.spv");
    VkShaderModule shader = createShaderModule(g_device, code);

    VkPipelineLayoutCreateInfo pipelineLayoutInfo{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipelineLayoutInfo.setLayoutCount = 1u;
    pipelineLayoutInfo.pSetLayouts = &g_sunVisSetLayout;
    check(vkCreatePipelineLayout(g_device, &pipelineLayoutInfo, nullptr,
                                 &g_sunVisPipelineLayout),
          "sun visibility pipeline layout failed");

    VkPipelineShaderStageCreateInfo stage{
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stage.module = shader;
    stage.pName = "main";

    VkComputePipelineCreateInfo pipelineInfo{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipelineInfo.stage = stage;
    pipelineInfo.layout = g_sunVisPipelineLayout;
    check(vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u,
                                   &pipelineInfo, nullptr, &g_sunVisPipeline),
          "sun visibility pipeline failed");

    vkDestroyShaderModule(g_device, shader, nullptr);

    RTLog("[SUN VIS] volume ready (64x64x32, near..32 blocks)");
    return true;
  } catch (...) {
    RTLog("[SUN VIS] creation failed; sun term keeps using the shadow map");
    g_sunVisFailed = true;
    return false;
  }
}

void recordSunVisibilityVolume(VkCommandBuffer cmd) {
  if (cmd == VK_NULL_HANDLE) {
    return;
  }

  // 2026-11-15：S1 太阳可见性体积已被 froxel 光照 pass（ray query）取代，
  // v5 / 雾都不再采样它 —— 下面直接跳过这个 pass，省掉每帧一次
  // 64×64×32 的 TLAS 射线烘制（约 131k 条射线）。
  // 但 fogTlas（binding 16）的懒绑定必须仍然执行：froxel 光照 pass 要用它。
  // 回退：把 kEnableSunVisibilityVolume 改成 true。
  constexpr bool kEnableSunVisibilityVolume = false;

  // 2026-11-15：**立刻返回**。S1 停用后 createSunVisibilityPass() 不再被调用，
  // g_sunVisSet / g_sunVisPipeline 全是 NULL；而下面紧跟的
  // `if(g_sunVisTlasHandle != g_tlas)` 分支会 vkUpdateDescriptorSets 写 NULL
  // set ⇒ 驱动 AV（hs_err: nvoglv64 ← vulkan-1 ← rtx_backend，注入点
  // renderItemInHand 的 injectRtBeforeGui，三次崩溃都紧跟 rt_cloud_shadow
  // 之后）。 回退 S1：把 kEnableSunVisibilityVolume 改 true，并恢复
  // createSunVisibilityPass 调用。
  if (!kEnableSunVisibilityVolume) {
    return;
  }

  // 2026-11-14 TDR 根因修复：binding 1 必须跟随 g_tlas。
  //
  // 原实现只在 createSunVisibilityPass() 里写过一次 binding 1，而 g_tlas
  // 会随实例容量增长被销毁重建（parkTlasStorage / releaseRetirementSlot
  // → destroyAS）⇒ 描述符指向已销毁的 AS ⇒ rt_sun_volume.comp 的
  // inline ray query 遍历已释放的 BVH 内存 ⇒ GPU 挂死、且因为内存仍在
  // 驱动堆里映射着而不报 page fault（实测 vkGetDeviceFaultInfoEXT 只回
  // -13 DEVICE_LOST）。
  //
  // 流式加载（实例数 4165→4364）期间每涨一次就重建一次 TLAS，
  // 所以表现为"边走边崩"。
  if (g_tlas == VK_NULL_HANDLE) {
    return;
  }

  if (g_sunVisTlasHandle != g_tlas) {
    VkAccelerationStructureKHR tlasHandle = g_tlas;

    VkWriteDescriptorSetAccelerationStructureKHR tlasInfo{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    tlasInfo.accelerationStructureCount = 1u;
    tlasInfo.pAccelerationStructures = &tlasHandle;

    VkWriteDescriptorSet tlasWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    tlasWrite.dstSet = g_sunVisSet;
    tlasWrite.dstBinding = 1u;
    tlasWrite.descriptorCount = 1u;
    tlasWrite.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    tlasWrite.pNext = &tlasInfo;

    vkUpdateDescriptorSets(g_device, 1u, &tlasWrite, 0u, nullptr);

    g_sunVisTlasHandle = g_tlas;
  }

  // 2026-11-15：体积雾的 binding 16（TLAS）同样必须跟随 g_tlas ——
  // ray query 遍历已销毁的 BVH 会和 S1 那条一样直接 TDR（见上面注释）。
  if (g_volumetricCloudRenderSet != VK_NULL_HANDLE) {
    static VkAccelerationStructureKHR boundFogTlas = VK_NULL_HANDLE;
    static VkDescriptorSet boundFogTlasSet = VK_NULL_HANDLE;
    static uint64_t boundFogTlasGen = 0u;

    if (boundFogTlas != g_tlas ||
        boundFogTlasSet != g_volumetricCloudRenderSet ||
        (kCLOUD_DESCRIPTOR_GENERATION_GUARD &&
         boundFogTlasGen != g_volumetricCloudSetGeneration)) {
      VkAccelerationStructureKHR tlasHandle = g_tlas;

      VkWriteDescriptorSetAccelerationStructureKHR tlasInfo{
          VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
      tlasInfo.accelerationStructureCount = 1u;
      tlasInfo.pAccelerationStructures = &tlasHandle;

      VkWriteDescriptorSet tlasWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      tlasWrite.dstSet = g_volumetricCloudRenderSet;
      tlasWrite.dstBinding = 16u;
      tlasWrite.descriptorCount = 1u;
      tlasWrite.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
      tlasWrite.pNext = &tlasInfo;

      vkUpdateDescriptorSets(g_device, 1u, &tlasWrite, 0u, nullptr);

      boundFogTlas = g_tlas;
      boundFogTlasSet = g_volumetricCloudRenderSet;
      boundFogTlasGen = g_volumetricCloudSetGeneration;

      RTLogFlushed("[FOG RAY] TLAS bound to cloud render set binding 16 gen=" +
                   std::to_string(boundFogTlasGen));
    }
  }

  if (!kEnableSunVisibilityVolume) {
    return; // S1 体积停用（froxel 光照 pass 已用 ray query 取代）
  }

  if (g_sunVisBoundSet != g_volumetricCloudRenderSet &&
      g_volumetricCloudRenderSet != VK_NULL_HANDLE) {
    VkDescriptorImageInfo info{};
    info.sampler = g_sunVisSampler;
    info.imageView = g_sunVisView;
    info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = g_volumetricCloudRenderSet;
    write.dstBinding = 15u;
    write.descriptorCount = 1u;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vkUpdateDescriptorSets(g_device, 1u, &write, 0u, nullptr);

    g_sunVisBoundSet = g_volumetricCloudRenderSet;
  }

  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.oldLayout =
      g_sunVisLayoutReady ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = g_sunVisImage;
  barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  barrier.subresourceRange.levelCount = 1u;
  barrier.subresourceRange.layerCount = 1u;
  barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_sunVisPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_sunVisPipelineLayout, 0u, 1u, &g_sunVisSet, 0u,
                          nullptr);
  vkCmdDispatch(cmd, (SUN_VIS_W + 7u) / 8u, (SUN_VIS_H + 7u) / 8u, SUN_VIS_D);

  barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &barrier);

  g_sunVisLayoutReady = true;
}
} // namespace

// =====================================================================
// 2026-11-15：体积雾 froxel 重构（Pass 1 密度 → Pass 3 合成）。
// 在云 pass 之前录：v5 里 evaluateAnalyticFog 已被替换为采样两张屏幕图。
// 依赖：g_volumetricCloudRenderSet 的 binding 17..22 已写入。
// =====================================================================
namespace {
// 2026-11-20：体积光/雾链路的**数值探针**（ORION_FOG_PROBE=1）。
// 目的：不再靠"看着黑/亮"猜。每 240 帧把三样东西回读一次并打印统计：
//   ① fogScreenColor（合成输出：RGB = 内散射，A = 透射率）
//   ② froxel 密度体中间层（R = 雾消光，G = 体积光介质）
//   ③ froxel 太阳可见性体中间层（R = 0/1，线性插值后 0..1）
// 这三组数就能唯一确定"全黑"是透射率被杀、散射为 0、还是密度体是垃圾。
bool fogProbeEnabled() {
  static int cached = -1;
  if (cached < 0) {
    const char *env = std::getenv("ORION_FOG_PROBE");
    cached = (env != nullptr && env[0] == '1') ? 1 : 0;
  }
  return cached == 1;
}

float fogProbeHalf(uint16_t h) {
  const uint32_t sign = (static_cast<uint32_t>(h) & 0x8000u) << 16;
  uint32_t expo = (static_cast<uint32_t>(h) >> 10) & 0x1Fu;
  uint32_t mant = static_cast<uint32_t>(h) & 0x3FFu;
  uint32_t bits;
  if (expo == 0x1Fu) {
    bits = sign | 0x7F800000u | (mant << 13);
  } else if (expo == 0u) {
    if (mant == 0u) {
      bits = sign;
    } else {
      expo = 113u;
      while ((mant & 0x400u) == 0u) {
        mant <<= 1;
        --expo;
      }
      mant &= 0x3FFu;
      bits = sign | (expo << 23) | (mant << 13);
    }
  } else {
    bits = sign | ((expo + 112u) << 23) | (mant << 13);
  }
  float out;
  std::memcpy(&out, &bits, sizeof(out));
  return out;
}

VkBuffer s_fogProbeBuffer = VK_NULL_HANDLE;
VkDeviceMemory s_fogProbeMemory = VK_NULL_HANDLE;
uint8_t *s_fogProbeMapped = nullptr;
VkDeviceSize s_fogProbeBytes = 0u;
uint32_t s_fogProbeCounter = 0u;
bool s_fogProbePending = false;
uint32_t s_fogProbeScreenPixels = 0u;
uint32_t s_fogProbeSlicePixels = 0u;

void fogProbeLog() {
  if (!fogProbeEnabled() || !s_fogProbePending || s_fogProbeMapped == nullptr) {
    return;
  }
  s_fogProbePending = false;

  auto readHalf = [](const uint8_t *base, size_t index) {
    uint16_t raw;
    std::memcpy(&raw, base + index * 2u, sizeof(raw));
    return fogProbeHalf(raw);
  };

  float rgbSum = 0.0f;
  float rgbMax = 0.0f;
  float minT = 1.0e30f;
  float maxT = -1.0e30f;
  float tSum = 0.0f;
  uint32_t nonFinite = 0u;
  const uint8_t *screen = s_fogProbeMapped;
  for (uint32_t i = 0u; i < s_fogProbeScreenPixels; ++i) {
    const float r = readHalf(screen, i * 4u + 0u);
    const float g = readHalf(screen, i * 4u + 1u);
    const float b = readHalf(screen, i * 4u + 2u);
    const float a = readHalf(screen, i * 4u + 3u);
    if (!(r == r) || !(g == g) || !(b == b) || !(a == a)) {
      ++nonFinite;
      continue;
    }
    const float lum = r + g + b;
    rgbSum += lum;
    rgbMax = std::max(rgbMax, lum);
    minT = std::min(minT, a);
    maxT = std::max(maxT, a);
    tSum += a;
  }

  const uint8_t *density = s_fogProbeMapped + s_fogProbeScreenPixels * 8u;
  float hazeSum = 0.0f, hazeMax = 0.0f, shaftSum = 0.0f, shaftMax = 0.0f;
  uint32_t hazeBig = 0u;
  for (uint32_t i = 0u; i < s_fogProbeSlicePixels; ++i) {
    const float r = readHalf(density, i * 4u + 0u);
    const float g = readHalf(density, i * 4u + 1u);
    if (r == r && g == g) {
      hazeSum += r;
      hazeMax = std::max(hazeMax, r);
      shaftSum += g;
      shaftMax = std::max(shaftMax, g);
      if (r > 0.05f) {
        ++hazeBig;
      }
    }
  }

  const uint8_t *shadow = s_fogProbeMapped + s_fogProbeScreenPixels * 8u +
                          static_cast<size_t>(s_fogProbeSlicePixels) * 8u;
  float visSum = 0.0f, visMin = 1.0e30f, visMax = -1.0e30f;
  float shadowGSum = 0.0f;
  float shadowSamplerSum = 0.0f;
  for (uint32_t i = 0u; i < s_fogProbeSlicePixels; ++i) {
    const float v = readHalf(shadow, i * 4u + 0u);
    const float gv = readHalf(shadow, i * 4u + 1u);
    const float bv = readHalf(shadow, i * 4u + 2u);
    if (v == v) {
      visSum += v;
      visMin = std::min(visMin, v);
      visMax = std::max(visMax, v);
    }
    if (gv == gv && bv == bv) {
      shadowGSum += gv;
      shadowSamplerSum += bv;
    }
  }

  const float pixels =
      float(s_fogProbeScreenPixels > 0u ? s_fogProbeScreenPixels : 1u);
  const float slicePixels =
      float(s_fogProbeSlicePixels > 0u ? s_fogProbeSlicePixels : 1u);
  char buffer[512];
  std::snprintf(
      buffer, sizeof(buffer),
      "[FOG PROBE] screen rgbMean=%.3f rgbMax=%.3f T[min=%.4f mean=%.4f "
      "max=%.4f] "
      "nan=%u | medium sigmaT mean=%.4f max=%.4f sigmaS mean=%.4f max=%.4f "
      "over05=%u | vis mean=%.3f min=%.3f max=%.3f "
      "| shadow sigmaS=%.4f sunT=%.3f",
      double(rgbSum / pixels), double(rgbMax), double(minT),
      double(tSum / pixels), double(maxT), nonFinite,
      double(hazeSum / slicePixels), double(hazeMax),
      double(shaftSum / slicePixels), double(shaftMax), hazeBig,
      double(visSum / slicePixels), double(visMin), double(visMax),
      double(shadowGSum / slicePixels), double(shadowSamplerSum / slicePixels));
  RTLogFlushed(buffer);
}
} // namespace

// Keep both ping-pong slots in sync across LOD and scene image recreation.
// Both split and unsplit composite paths need a valid sampled image even
// when no cloud shadow was produced. Freshness is per frame, binding is not.
static float bindCompositeCloudShadow() {
  const bool ready = g_cloudShadowLayoutReady && g_cloudShadowView && g_cloudShadowSampler;
  VkDescriptorImageInfo image{ready ? g_cloudShadowSampler : volDepthSampler(),
                              ready ? g_cloudShadowView : g_dlssDepthView,
                              VK_IMAGE_LAYOUT_GENERAL};
  static VkDescriptorImageInfo bound{};
  static uint64_t generation = UINT64_MAX;
  if (generation != g_volumetricCloudSetGeneration ||
      bound.imageView != image.imageView || bound.sampler != image.sampler) {
    VkWriteDescriptorSet writes[2]{};
    uint32_t count = 0;
    for (auto set : {g_volumetricCloudCompositeSet, g_volumetricCloudCompositeSetAlt}) {
      if (set)
        writes[count++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set,
                           21u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                           &image, nullptr, nullptr};
    }
    vkUpdateDescriptorSets(g_device, count, writes, 0, nullptr);
    bound = image;
    generation = g_volumetricCloudSetGeneration;
  }
  return ready && s_lodCloudShadowFrame == g_perfL10FrameSerial ? 1.0f : 0.0f;
}

void syncCloudLodDepth(VkImageView view) {
  if (!view) view = g_dlssDepthView;
  static VkImageView bound = VK_NULL_HANDLE, scene = VK_NULL_HANDLE;
  static uint64_t generation = 0;
  if (!view || !g_dlssDepthView || !g_volumetricCloudRenderSet ||
      !g_volumetricCloudCompositeSet || !g_volumetricCloudCompositeSetAlt ||
      !g_volumetricCloudResolveSet || !g_volumetricCloudResolveSetAlt ||
      (bound == view && scene == g_dlssDepthView && generation == g_volumetricCloudSetGeneration)) return;
  VkDescriptorImageInfo image{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo depth{volDepthSampler(), g_dlssDepthView, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorSet sets[] = {g_volumetricCloudRenderSet, g_volumetricCloudCompositeSet,
                            g_volumetricCloudCompositeSetAlt, g_volumetricCloudResolveSet,
                            g_volumetricCloudResolveSetAlt};
  VkWriteDescriptorSet writes[7]{};
  const uint32_t slots[] = {39,20,20,8,8};
  for (unsigned i = 0; i < 5; ++i)
    writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[i],
                 slots[i], 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &image, nullptr, nullptr};
  for (unsigned i = 3; i < 5; ++i)
    writes[i+2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[i],
                  9u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &depth, nullptr, nullptr};
  vkUpdateDescriptorSets(g_device, 7, writes, 0, nullptr);
  bound = view;
  scene = g_dlssDepthView;
  generation = g_volumetricCloudSetGeneration;
}

// Use the allocation stride, including when SPP changes without a resize.
static uint32_t fogGlassSlots() {
  return k1k2SplitEnabled() && g_k1LandingBuffer && g_glassHandoffBuffer &&
         g_k1LandingWidth == g_rtOutputWidth && g_k1LandingHeight == g_rtOutputHeight &&
         g_glassHandoffWidth == g_rtOutputWidth && g_glassHandoffHeight == g_rtOutputHeight &&
         g_k1LandingSlots == g_glassHandoffSlots ? g_k1LandingSlots : 0u;
}

void syncFogRenderTargets() {
  if (g_rtOutputView == VK_NULL_HANDLE || g_dlssDepthView == VK_NULL_HANDLE ||
      g_volumetricCloudRenderSet == VK_NULL_HANDLE) {
    return;
  }

  // Keep binding 24 (g_rtOutputView) and binding 5 (g_dlssDepthView) strictly
  // synchronized across resizes and descriptor set recreation (generation guard
  // prevents ABA reuse bugs).
  static VkImageView boundApplyTarget = VK_NULL_HANDLE;
  static VkImageView boundApplyDepth = VK_NULL_HANDLE;
  static VkDescriptorSet boundApplySet = VK_NULL_HANDLE;
  static uint64_t boundApplyGen = 0u;
  static VkBuffer boundLanding = VK_NULL_HANDLE, boundGlass = VK_NULL_HANDLE;
  static uint32_t boundSlots = 0u;
  const uint32_t slots = fogGlassSlots();
  const VkBuffer landing = slots ? g_k1LandingBuffer : g_lodFogShadowBuffer;
  const VkBuffer glass = slots ? g_glassHandoffBuffer : g_lodFogShadowBuffer;
  if (boundSlots != slots || boundLanding != landing || boundGlass != glass ||
      boundApplyTarget != g_rtOutputView ||
      boundApplyDepth != g_dlssDepthView ||
      boundApplySet != g_volumetricCloudRenderSet ||
      (kCLOUD_DESCRIPTOR_GENERATION_GUARD &&
       boundApplyGen != g_volumetricCloudSetGeneration)) {
    VkDescriptorImageInfo targetInfo{};
    targetInfo.imageView = g_rtOutputView;
    targetInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkDescriptorImageInfo depthInfo{};
    depthInfo.sampler = volDepthSampler();
    depthInfo.imageView = g_dlssDepthView;
    depthInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkWriteDescriptorSet writes[4]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = g_volumetricCloudRenderSet;
    writes[0].dstBinding = 24u;
    writes[0].descriptorCount = 1u;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[0].pImageInfo = &targetInfo;

    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = g_volumetricCloudRenderSet;
    writes[1].dstBinding = 5u;
    writes[1].descriptorCount = 1u;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[1].pImageInfo = &depthInfo;

    VkDescriptorBufferInfo paths[2] = {{landing, 0, VK_WHOLE_SIZE},
                                       {glass, 0, VK_WHOLE_SIZE}};
    for (uint32_t i = 0; i < 2; ++i)
      writes[2+i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                     g_volumetricCloudRenderSet, 48u+i, 0u, 1u,
                     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &paths[i], nullptr};
    vkUpdateDescriptorSets(g_device, 4u, writes, 0u, nullptr);
    boundSlots = slots;
    boundLanding = landing;
    boundGlass = glass;
    boundApplyTarget = g_rtOutputView;
    boundApplyDepth = g_dlssDepthView;
    boundApplySet = g_volumetricCloudRenderSet;
    boundApplyGen = g_volumetricCloudSetGeneration;
    RTLogFlushed("[FOG APPLY] bound rtOutputView + dlssDepthView " +
                 std::to_string(g_rtOutputWidth) + "x" +
                 std::to_string(g_rtOutputHeight) +
                 " gen=" + std::to_string(boundApplyGen));
  }
}

// Return 0 when disabled, otherwise the one-based bank for density sampling.
static float recordRainGround(VkCommandBuffer cmd) {
  using Clock = std::chrono::steady_clock;
  static Clock::time_point last;
  static float remainder = 0;
  const auto &cam = g_cameraUboHost;
  if (!g_rainGroundPipeline || !g_tlas || cam.surfacePrecipitation[0] <= 0.001f ||
      std::fabs(cam.weatherParams[2] - 1.f) >= 0.25f || cam.cloudParams[28] < 0.5f) {
    g_rainGroundBank = -1;
    return 0;
  }
  const auto now = Clock::now();
  const float elapsed = std::chrono::duration<float>(now - last).count();
  const bool reset = g_rainGroundBank < 0 || elapsed > 0.25f;
  constexpr float step = 1.f / 30.f;
  if (!reset && elapsed + remainder < step)
    return float(g_rainGroundBank + 1);
  last = now;
  remainder = reset ? 0.f : std::fmod(elapsed + remainder, step);
  g_rainGroundBank = reset ? 0 : 1 - g_rainGroundBank;
  ScopedVkDebugLabel label(cmd, "Rain-Ground");
  auto sync = [&](VkAccessFlags dst) {
    VkBufferMemoryBarrier b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = dst;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.buffer = g_rainGroundBuffer;
    b.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                         0, nullptr, 1, &b, 0, nullptr);
  };
  sync(VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_rainGroundPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_fogFroxelDensityPipelineLayout, 0, 1,
                          &g_volumetricCloudRenderSet, 0, nullptr);
  for (int pass = 0; pass < 2; ++pass) {
    const float push[] = {float(g_rainGroundBank), reset ? step : std::min(elapsed, 0.08f),
                          reset ? 1.f : 0.f, float(pass)};
    vkCmdPushConstants(cmd, g_fogFroxelDensityPipelineLayout,
                       VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
    const uint32_t groups = pass == 0 ? 4u : 16u;
    vkCmdDispatch(cmd, groups, groups, 1);
    sync(VK_ACCESS_SHADER_READ_BIT);
  }
  return float(g_rainGroundBank + 1);
}

// Called after binding the froxel lighting pipeline and before restoring
// its normal push constants. Negative layer count selects the cache kernel.
static void prepareWorldFog(VkCommandBuffer cmd, float (&push)[4]) {
  const auto *cam=static_cast<const CameraUBO *>(g_cameraUboMapped);
  if(!cam || !s_worldFog || cam->godRayParams[0]<0.5f ||
     cam->godRayParams[3]<=0.001f || std::abs(cam->weatherParams[2]-1.f)>0.25f ||
     std::sin(cam->historyParamsPadding1*6.28318530718f)<=0.f) {
    s_worldFogWarm=false;
    return;
  }
  const uint32_t id=cam->frameCount;
  const bool cold=!s_worldFogWarm || id!=s_worldFogLast+1u || !cam->historyValid;
  const float update[4]={-1.f,push[1],cold?0.f:1.f,push[3]};
  VkBufferMemoryBarrier bar{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
  bar.srcQueueFamilyIndex=bar.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
  bar.buffer=s_worldFog;
  bar.size=VK_WHOLE_SIZE;
  bar.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
  bar.dstAccessMask=VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       0,0,nullptr,1,&bar,0,nullptr);
  const bool timed=s_worldFogTimer.begin(cmd,id,!s_worldFogWarm);
  vkCmdPushConstants(cmd,g_fogFroxelLightPipelineLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(update),update);
  vkCmdDispatch(cmd,12,6,24);
  bar.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;
  bar.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       0,0,nullptr,1,&bar,0,nullptr);
  if(timed) s_worldFogTimer.end(cmd);
  s_worldFogWarm=true;
  s_worldFogLast=id;
  push[0]+=1024.f;
}

void recordFogFroxelPasses(VkCommandBuffer cmd) {
  ScopedVkDebugLabel fogFroxelLabel(cmd, "Fog-Froxel");
  fogProbeLog();
  if (!airVolumetricFogOrGodRayActive()) {
    return;
  }

  const bool fogFroxelReady =
      cmd != VK_NULL_HANDLE && g_fogFroxelDensityPipeline != VK_NULL_HANDLE &&
      g_fogFroxelLightPipeline != VK_NULL_HANDLE &&
      g_fogFroxelCompositePipeline != VK_NULL_HANDLE &&
      g_fogFroxelDensityPipelineLayout != VK_NULL_HANDLE &&
      g_fogFroxelLightPipelineLayout != VK_NULL_HANDLE &&
      g_fogFroxelCompositePipelineLayout != VK_NULL_HANDLE &&
      g_fogFroxelDensityView != VK_NULL_HANDLE &&
      g_fogFroxelShadowView != VK_NULL_HANDLE &&
      g_fogFroxelLightHistoryView != VK_NULL_HANDLE &&
      g_fogFroxelIntegratedView != VK_NULL_HANDLE && g_fogFroxelWidth > 0u &&
      g_fogFroxelHeight > 0u && g_volumetricCloudRenderSet != VK_NULL_HANDLE;
  if (!fogFroxelReady) {
    static uint32_t fogSkipLogCounter = 0u;
    if ((fogSkipLogCounter++ % 300u) == 0u) {
      auto bit = [](bool value) {
        return value ? std::string("1") : std::string("0");
      };
      RTLogFlushed(
          std::string("[FOG FROXEL] skipped: ") +
          "denPipe=" + bit(g_fogFroxelDensityPipeline != VK_NULL_HANDLE) +
          " litPipe=" + bit(g_fogFroxelLightPipeline != VK_NULL_HANDLE) +
          " cmpPipe=" + bit(g_fogFroxelCompositePipeline != VK_NULL_HANDLE) +
          " denView=" + bit(g_fogFroxelDensityView != VK_NULL_HANDLE) +
          " litView=" + bit(g_fogFroxelShadowView != VK_NULL_HANDLE) +
          " histView=" + bit(g_fogFroxelLightHistoryView != VK_NULL_HANDLE) +
          " intView=" + bit(g_fogFroxelIntegratedView != VK_NULL_HANDLE) +
          " set=" + bit(g_volumetricCloudRenderSet != VK_NULL_HANDLE));
    }
    return;
  }

  if (kCLOUD_DESCRIPTOR_GENERATION_GUARD) {
    syncFogRenderTargets();
  }

  const uint32_t froxelWidth = g_fogFroxelWidth;
  const uint32_t froxelHeight = g_fogFroxelHeight;
  const float maxDistance = effectiveFogFroxelMaxDistance();

  // Clear 3D temporal history once after creation/resize/settings change.
  bool historyValid = true;
  if (g_fogFroxelHistoryNeedsClear.exchange(false)) {
    historyValid = false;
    VkImageMemoryBarrier histClearBarrier{
        VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    histClearBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    histClearBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    histClearBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    histClearBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    histClearBarrier.srcAccessMask = 0u;
    histClearBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    histClearBarrier.image = g_fogFroxelLightHistoryImage;
    histClearBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                         1u};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                         nullptr, 1u, &histClearBarrier);

    const VkClearColorValue zeroVal{{0.0f, 0.0f, 0.0f, 0.0f}};
    vkCmdClearColorImage(cmd, g_fogFroxelLightHistoryImage,
                         VK_IMAGE_LAYOUT_GENERAL, &zeroVal, 1u,
                         &histClearBarrier.subresourceRange);

    histClearBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    histClearBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    histClearBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 1u, &histClearBarrier);
  }

  // Transition 3D write targets to GENERAL (discard previous frame contents).
  VkImageMemoryBarrier fogTargets[3]{};
  for (uint32_t i = 0u; i < 3u; ++i) {
    fogTargets[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    fogTargets[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    fogTargets[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    fogTargets[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    fogTargets[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    fogTargets[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                      1u};
    fogTargets[i].srcAccessMask = 0u;
    fogTargets[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  }
  fogTargets[0].image = g_fogFroxelDensityImage;
  fogTargets[1].image = g_fogFroxelShadowImage;
  fogTargets[2].image = g_fogFroxelIntegratedImage;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 3u, fogTargets);

  {
    static uint32_t fogFroxelLogCounter = 0u;
    if ((fogFroxelLogCounter++ % 600u) == 0u) {
      RTLogFlushed("[FOG FROXEL] grid=" + std::to_string(froxelWidth) + "x" +
                   std::to_string(froxelHeight) + "x" +
                   std::to_string(FOG_FROXEL_DEPTH) +
                   " rt=" + std::to_string(g_rtOutputWidth) + "x" +
                   std::to_string(g_rtOutputHeight) +
                   " maxDist=" + std::to_string(maxDistance) + " cloudShadow=" +
                   std::to_string(g_cloudShadowLayoutReady ? 1 : 0));
    }
  }

  // Pass 1: Decoupled 3D medium evaluation (haze + shaft aerosol + cave
  // openness).
  const float rainBank = recordRainGround(cmd);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    g_fogFroxelDensityPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_fogFroxelDensityPipelineLayout, 0u, 1u,
                          &g_volumetricCloudRenderSet, 0u, nullptr);
  const uint64_t netherFog = netherFogSnapshot.load();
  const float densityPush[4] = {float(FOG_FROXEL_DEPTH), maxDistance, rainBank,
                                float(netherFog & 0xffffffu)};
  vkCmdPushConstants(cmd, g_fogFroxelDensityPipelineLayout,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(densityPush),
                     densityPush);
  vkCmdDispatch(cmd, (froxelWidth + 3u) / 4u, (froxelHeight + 3u) / 4u,
                (FOG_FROXEL_DEPTH + 3u) / 4u);

  {
    VkImageMemoryBarrier densityToLight{
        VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    densityToLight.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    densityToLight.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    densityToLight.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    densityToLight.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    densityToLight.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    densityToLight.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    densityToLight.image = g_fogFroxelDensityImage;
    densityToLight.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                       1u};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 1u, &densityToLight);
  }

  // Pass 1b: Online Fog Residual Calibration (16x8x16 sparse RT probes)
  // 2026-12-16 Batch 7: Skip solar online residual calibration & froxel solar rays
  // when completely enclosed indoors with 0 sky, 0 glass/water, and 0 sunlit pixels.
  void recordFogOnlineResidual(VkCommandBuffer cmd, float maxDistance);
  if (!g_sceneSkipCloudPrepassThisFrame) {
    recordFogOnlineResidual(cmd, maxDistance);
  }

  // Pass 2: Volumetric lighting (exact RT ray query + cloud shadow + local
  // lights + 3D temporal EMA).
  const float cloudShadowValid =
      (g_cloudEnabled.load() && !g_sceneSkipCloudPrepassThisFrame &&
       g_cloudShadowLayoutReady &&
       g_cloudShadowBoundSet == g_volumetricCloudRenderSet &&
       (!kCLOUD_DESCRIPTOR_GENERATION_GUARD ||
        g_cloudShadowBoundGen == g_volumetricCloudSetGeneration))
          ? 1.0f
          : 0.0f;
  const float fogLightFlagsW =
      cloudShadowValid + (g_sceneSkipCloudPrepassThisFrame ? 2.0f : 0.0f);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    g_fogFroxelLightPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_fogFroxelLightPipelineLayout, 0u, 1u,
                          &g_volumetricCloudRenderSet, 0u, nullptr);
  float lightPush[4] = {float(FOG_FROXEL_DEPTH), maxDistance,
                              historyValid ? 1.0f : 0.0f, fogLightFlagsW + 4.0f * float(netherFog >> 24)};
  prepareWorldFog(cmd, lightPush);
  vkCmdPushConstants(cmd, g_fogFroxelLightPipelineLayout,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(lightPush),
                     lightPush);
  vkCmdDispatch(cmd, (froxelWidth + 3u) / 4u, (froxelHeight + 3u) / 4u,
                (FOG_FROXEL_DEPTH + 3u) / 4u);

  // Copy current lit 3D froxel volume into history 3D volume for next frame's
  // reprojection, and ensure Pass 3 can read g_fogFroxelShadowImage
  // concurrently.
  // 2026-12-14 Perf Round 2: Overlap 2.3 MB 3D history copy concurrently with Pass 3
  // (Pass 3 only reads g_fogFroxelShadowImage, never g_fogFroxelLightHistoryImage)
  // and fuse postCopy + integratedReady into 1 pipeline barrier (false = rollback).
  static constexpr bool kFOG_COPY_OVERLAP_COMPOSITE = true;
  {
    VkImageMemoryBarrier preCopy[2]{};
    preCopy[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    preCopy[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    preCopy[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    preCopy[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preCopy[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preCopy[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    preCopy[0].dstAccessMask =
        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    preCopy[0].image = g_fogFroxelShadowImage;
    preCopy[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};

    preCopy[1] = preCopy[0];
    preCopy[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    preCopy[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    preCopy[1].image = g_fogFroxelLightHistoryImage;

    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0u, 0u, nullptr, 0u, nullptr, 2u, preCopy);

    VkImageCopy copyRegion{};
    copyRegion.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    copyRegion.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    copyRegion.extent = {froxelWidth, froxelHeight, FOG_FROXEL_DEPTH};
    vkCmdCopyImage(cmd, g_fogFroxelShadowImage, VK_IMAGE_LAYOUT_GENERAL,
                   g_fogFroxelLightHistoryImage, VK_IMAGE_LAYOUT_GENERAL, 1u,
                   &copyRegion);

    if (!kFOG_COPY_OVERLAP_COMPOSITE) {
      VkImageMemoryBarrier postCopy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      postCopy.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      postCopy.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      postCopy.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      postCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      postCopy.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      postCopy.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      postCopy.image = g_fogFroxelLightHistoryImage;
      postCopy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                           0u, nullptr, 1u, &postCopy);
    }
  }

  // Pass 3: Front-to-back analytical accumulation into 3D integrated LUT
  // (binding 27).
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    g_fogFroxelCompositePipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_fogFroxelCompositePipelineLayout, 0u, 1u,
                          &g_volumetricCloudRenderSet, 0u, nullptr);
  const float compositePush[4] = {float(FOG_FROXEL_DEPTH), maxDistance, 0.0f,
                                  0.0f};
  vkCmdPushConstants(cmd, g_fogFroxelCompositePipelineLayout,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(compositePush),
                     compositePush);
  vkCmdDispatch(cmd, (froxelWidth + 7u) / 8u, (froxelHeight + 7u) / 8u, 1u);

  {
    VkImageMemoryBarrier postBarriers[2]{};
    postBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    postBarriers[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    postBarriers[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    postBarriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    postBarriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    postBarriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                        1u};
    postBarriers[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    postBarriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    postBarriers[0].image = g_fogFroxelIntegratedImage;

    uint32_t postCount = 1u;
    VkPipelineStageFlags srcStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    if (kFOG_COPY_OVERLAP_COMPOSITE) {
      postBarriers[1] = postBarriers[0];
      postBarriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      postBarriers[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      postBarriers[1].image = g_fogFroxelLightHistoryImage;
      postCount = 2u;
      srcStage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    vkCmdPipelineBarrier(cmd, srcStage, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0u, 0u, nullptr, 0u, nullptr, postCount, postBarriers);
  }
  g_fogFroxelFrameSerial = g_perfL10FrameSerial;
}

// Pass 4: Full RT-resolution exact-depth apply of the integrated 3D froxel
// volume onto g_rtOutputImage.
static void recordFogScreenApplyImpl(VkCommandBuffer cmd, bool skipPreBarrier) {
  if (!airVolumetricFogOrGodRayActive()) {
    return;
  }
  if (cmd == VK_NULL_HANDLE || g_fogScreenApplyPipeline == VK_NULL_HANDLE ||
      g_fogScreenApplyPipelineLayout == VK_NULL_HANDLE ||
      g_fogFroxelIntegratedView == VK_NULL_HANDLE ||
      g_rtOutputView == VK_NULL_HANDLE || g_dlssDepthView == VK_NULL_HANDLE ||
      g_volumetricCloudRenderSet == VK_NULL_HANDLE || g_rtOutputWidth == 0u ||
      g_rtOutputHeight == 0u) {
    return;
  }

  syncFogRenderTargets();

  if (!skipPreBarrier) {
    VkImageMemoryBarrier sceneBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    sceneBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    sceneBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    sceneBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    sceneBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    sceneBarrier.srcAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    sceneBarrier.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    sceneBarrier.image = g_rtOutputImage;
    sceneBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 1u, &sceneBarrier);
  }

  const float maxDistance = effectiveFogFroxelMaxDistance();
  const float farVisScale = std::max(g_fogMaxDistance.load(), 64.0f);
  const float lodStartDist = effectiveFogLodStartDistance();
  const float tlasMaxTopY =
      g_tlasMaxSectionTopYValid.load(std::memory_order_relaxed)
          ? g_tlasMaxSectionTopY.load(std::memory_order_relaxed)
          : 320.0f;
  const float applyPush[8] = {float(FOG_FROXEL_DEPTH), maxDistance, farVisScale,
                              lodStartDist, tlasMaxTopY,
                              (g_cloudShadowLayoutReady &&
                               s_lodCloudShadowFrame == g_perfL10FrameSerial &&
                               g_cloudShadowBoundSet == g_volumetricCloudRenderSet &&
                               (!kCLOUD_DESCRIPTOR_GENERATION_GUARD ||
                                g_cloudShadowBoundGen == g_volumetricCloudSetGeneration))
                                  ? 1.0f : 0.0f,
                              float(fogGlassSlots()), 0.0f};
  // K1 writes transmission misses, K2 consumes the same records for near hits.
  VkMemoryBarrier pathsReady{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  pathsReady.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  pathsReady.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       0, 1, &pathsReady, 0, nullptr, 0, nullptr);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    g_fogScreenApplyPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_fogScreenApplyPipelineLayout, 0u, 1u,
                          &g_volumetricCloudRenderSet, 0u, nullptr);
  vkCmdPushConstants(cmd, g_fogScreenApplyPipelineLayout,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(applyPush),
                     applyPush);
  vkCmdDispatch(cmd, (g_rtOutputWidth + 7u) / 8u, (g_rtOutputHeight + 7u) / 8u,
                1u);
}

void recordFogScreenApply(VkCommandBuffer cmd) {
  recordFogScreenApplyImpl(cmd, false);
}

namespace {
// binding 1 / 6 是 g_rtOutputView / g_dlssOutputView，两者都会在分辨率
// 变化时被重建；set 虽然跟着云资源一起重建，但这里再跟踪一次，避免重蹈
// "描述符冻死指向已销毁视图" 的覆辙（11-14 太阳可见性 / ReSTIR 合成两次）。
VkImageView g_cloudCompositeBoundNear = VK_NULL_HANDLE;
VkImageView g_cloudCompositeBoundFar = VK_NULL_HANDLE;

// 2026-11-16：本帧云链是否真的产出了 g_volumetricCloudResolvedImage。
// 远带合成必须确认这一点，否则云被关掉 / 管线缺失的帧会把上一帧的云
// 再合成一遍（画面表现为云"冻结"或双份亮度）。
uint64_t g_cloudCompositeFrameSerial = ~0ull;

void refreshCloudCompositeTargets() {
  if (g_volumetricCloudCompositeSet == VK_NULL_HANDLE) {
    return;
  }

  if (g_cloudCompositeBoundNear == g_rtOutputView &&
      g_cloudCompositeBoundFar == g_dlssOutputView) {
    return;
  }

  if (g_rtOutputView == VK_NULL_HANDLE || g_dlssOutputView == VK_NULL_HANDLE) {
    return;
  }

  VkDescriptorImageInfo nearInfo{};
  nearInfo.imageView = g_rtOutputView;
  nearInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

  VkDescriptorImageInfo farInfo{};
  farInfo.imageView = g_dlssOutputView;
  farInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

  VkWriteDescriptorSet writes[4]{};
  uint32_t writeCount = 0u;
  auto pushTarget = [&](VkDescriptorSet set) {
    if (set == VK_NULL_HANDLE)
      return;
    writes[writeCount++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            set,
                            1u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                            &nearInfo,
                            nullptr,
                            nullptr};
    writes[writeCount++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            nullptr,
                            set,
                            6u,
                            0u,
                            1u,
                            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                            &farInfo,
                            nullptr,
                            nullptr};
  };
  pushTarget(g_volumetricCloudCompositeSet);
  pushTarget(g_volumetricCloudCompositeSetAlt);

  if (writeCount > 0u) {
    vkUpdateDescriptorSets(g_device, writeCount, writes, 0u, nullptr);
  }

  g_cloudCompositeBoundNear = g_rtOutputView;
  g_cloudCompositeBoundFar = g_dlssOutputView;
}

VkImageView g_cloudSkyLutBoundView = VK_NULL_HANDLE;
VkDescriptorSet g_cloudSkyLutBoundSet = VK_NULL_HANDLE;
uint64_t g_cloudSkyLutBoundGen = 0u;

void syncCloudSkyLutDescriptor() {
  if (g_volumetricCloudRenderSet == VK_NULL_HANDLE ||
      g_skyScatteringView == VK_NULL_HANDLE ||
      g_skyAtmosphereSampler == VK_NULL_HANDLE ||
      g_skyScatteringLayout != VK_IMAGE_LAYOUT_GENERAL ||
      g_hilTransmittanceView == VK_NULL_HANDLE ||
      g_skyAerialView == VK_NULL_HANDLE ||
      g_skyAerialLayout != VK_IMAGE_LAYOUT_GENERAL ||
      g_hilLutSampler == VK_NULL_HANDLE) {
    return;
  }
  if (g_cloudSkyLutBoundSet == g_volumetricCloudRenderSet &&
      g_cloudSkyLutBoundView == g_skyScatteringView &&
      (!kCLOUD_DESCRIPTOR_GENERATION_GUARD ||
       g_cloudSkyLutBoundGen == g_volumetricCloudSetGeneration)) {
    return;
  }

  VkDescriptorImageInfo skyLutInfo{};
  skyLutInfo.sampler = g_skyAtmosphereSampler;
  skyLutInfo.imageView = g_skyScatteringView;
  skyLutInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

  VkDescriptorImageInfo transInfo{};
  transInfo.sampler = g_hilLutSampler;
  transInfo.imageView = g_hilTransmittanceView;
  transInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

  VkDescriptorImageInfo aerialInfo{};
  aerialInfo.sampler = g_hilLutSampler;
  aerialInfo.imageView = g_skyAerialView;
  aerialInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

  VkWriteDescriptorSet skyWrites[3]{};
  skyWrites[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  g_volumetricCloudRenderSet,
                  29u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                  &skyLutInfo,
                  nullptr,
                  nullptr};
  skyWrites[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  g_volumetricCloudRenderSet,
                  31u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                  &transInfo,
                  nullptr,
                  nullptr};
  skyWrites[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  g_volumetricCloudRenderSet,
                  32u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                  &aerialInfo,
                  nullptr,
                  nullptr};
  vkUpdateDescriptorSets(g_device, 3u, skyWrites, 0u, nullptr);

  if (g_volumetricCloudCompositeSet != VK_NULL_HANDLE) {
    VkWriteDescriptorSet compSkyWrites[4]{};
    uint32_t compSkyCount = 0u;
    auto pushCompSky = [&](VkDescriptorSet set) {
      if (set == VK_NULL_HANDLE)
        return;
      compSkyWrites[compSkyCount++] = {
          VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
          nullptr,
          set,
          10u,
          0u,
          1u,
          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
          &skyLutInfo,
          nullptr,
          nullptr};
      compSkyWrites[compSkyCount++] = {
          VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
          nullptr,
          set,
          11u,
          0u,
          1u,
          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
          &transInfo,
          nullptr,
          nullptr};
    };
    pushCompSky(g_volumetricCloudCompositeSet);
    pushCompSky(g_volumetricCloudCompositeSetAlt);
    vkUpdateDescriptorSets(g_device, compSkyCount, compSkyWrites, 0u, nullptr);
  }

  g_cloudSkyLutBoundSet = g_volumetricCloudRenderSet;
  g_cloudSkyLutBoundView = g_skyScatteringView;
  g_cloudSkyLutBoundGen = g_volumetricCloudSetGeneration;
}
} // namespace

// 2026-11-16：雾的独立屏幕 march（与云开关解耦）。
// 输出两张屏幕图：19=rgba16f scattering+transmittance、20=rg16f (first,mean)。
// 云开着：v5 采样（binding 21/22）；云关着：fog_screen_apply 合成到场景图。
//
// 2026-11-20（用户裁决）：**已停用，不再有任何调用点**。雾的唯一实现是
// recordFogFroxelPasses（fog_froxel_density/light/composite）。这里保留函数体
// 仅作 A/B 回退：要恢复就把它接回 recordVolumetricClouds 里 froxel 的位置，
// 并同时停掉 froxel，避免两条链对同一批像素重复积分。
void recordFogScreenMarch(VkCommandBuffer cmd) {
  constexpr bool kEnableFogScreenMarch = true;
  if (!kEnableFogScreenMarch) {
    return;
  }
  if (cmd == VK_NULL_HANDLE || g_fogScreenMarchPipeline == VK_NULL_HANDLE ||
      g_fogScreenMarchPipelineLayout == VK_NULL_HANDLE ||
      g_fogScreenColorView == VK_NULL_HANDLE ||
      g_fogScreenDistView == VK_NULL_HANDLE ||
      g_volumetricCloudRenderSet == VK_NULL_HANDLE ||
      g_volumetricCloudWidth == 0u || g_volumetricCloudHeight == 0u) {
    return;
  }

  VkImageMemoryBarrier fogBarriers[2]{};
  for (uint32_t i = 0u; i < 2u; ++i) {
    fogBarriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    fogBarriers[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    fogBarriers[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    fogBarriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    fogBarriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    fogBarriers[i].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    fogBarriers[i].subresourceRange.levelCount = 1u;
    fogBarriers[i].subresourceRange.layerCount = 1u;
    fogBarriers[i].srcAccessMask = 0u;
    fogBarriers[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  }
  fogBarriers[0].image = g_fogScreenColorImage;
  fogBarriers[1].image = g_fogScreenDistImage;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 2u, fogBarriers);

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    g_fogScreenMarchPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_fogScreenMarchPipelineLayout, 0u, 1u,
                          &g_volumetricCloudRenderSet, 0u, nullptr);
  {
    static uint32_t marchLogCounter = 0u;
    if ((marchLogCounter++ % 300u) == 0u) {
      RTLogFlushed("[FOG MARCH] dispatch " +
                   std::to_string(g_volumetricCloudWidth) + "x" +
                   std::to_string(g_volumetricCloudHeight));
    }
  }
  vkCmdDispatch(cmd, (g_volumetricCloudWidth + 7u) / 8u,
                (g_volumetricCloudHeight + 7u) / 8u, 1u);

  {
    VkImageMemoryBarrier done[2]{};
    for (uint32_t i = 0u; i < 2u; ++i) {
      done[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      done[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      done[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
      done[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      done[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      done[i].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      done[i].subresourceRange.levelCount = 1u;
      done[i].subresourceRange.layerCount = 1u;
      done[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      done[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    }
    done[0].image = g_fogScreenColorImage;
    done[1].image = g_fogScreenDistImage;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 2u, done);
  }
}

// 2026-11-20：[GODRAY PROBE] 把体积光中间图回读成数字。
// 目的：判断"看不见"是断在 march 输出（rgb≈0 / a≈1），还是断在合成之后。
// 每 120 帧录一次 copy，下一次统计上一帧的内容（不做全设备等待）。
static float godRayHalfToFloat(uint16_t value) {
  const uint32_t exponent = (value >> 10) & 0x1Fu;
  const uint32_t mantissa = value & 0x3FFu;
  const float sign = (value & 0x8000u) ? -1.0f : 1.0f;

  if (exponent == 0u) {
    return sign * (float(mantissa) / 1024.0f) * 6.103515625e-05f;
  }
  if (exponent == 0x1Fu) {
    return mantissa != 0u ? 0.0f : sign * 65504.0f;
  }
  return sign * (1.0f + float(mantissa) / 1024.0f) *
         powf(2.0f, float(int(exponent) - 15));
}

static void godRayProbe(VkCommandBuffer cmd) {
  static VkBuffer probeBuffer = VK_NULL_HANDLE;
  static VkDeviceMemory probeMemory = VK_NULL_HANDLE;
  static uint16_t *probeMapped = nullptr;
  static uint32_t probeFrame = 0u;
  static bool probeCopyPending = false;

  if (cmd == VK_NULL_HANDLE || g_godRayTargetImage == VK_NULL_HANDLE ||
      g_godRayWidth == 0u || g_godRayHeight == 0u) {
    return;
  }

  if ((probeFrame++ % 120u) != 0u) {
    return;
  }

  const VkDeviceSize bytes =
      VkDeviceSize(g_godRayWidth) * VkDeviceSize(g_godRayHeight) * 8u;

  if (probeBuffer == VK_NULL_HANDLE) {
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = bytes;
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(g_device, &info, nullptr, &probeBuffer) != VK_SUCCESS) {
      return;
    }
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(g_device, probeBuffer, &requirements);
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex =
        findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (vkAllocateMemory(g_device, &allocation, nullptr, &probeMemory) !=
        VK_SUCCESS) {
      vkDestroyBuffer(g_device, probeBuffer, nullptr);
      probeBuffer = VK_NULL_HANDLE;
      return;
    }
    vkBindBufferMemory(g_device, probeBuffer, probeMemory, 0u);
    vkMapMemory(g_device, probeMemory, 0u, VK_WHOLE_SIZE, 0u,
                reinterpret_cast<void **>(&probeMapped));
  }

  if (probeMapped == nullptr) {
    return;
  }

  // 统计上一帧拷贝下来的内容。
  if (probeCopyPending) {
    double rgbSum = 0.0;
    double aSum = 0.0;
    float rgbMax = 0.0f;
    float aMin = 1.0e30f;
    const uint32_t pixels = g_godRayWidth * g_godRayHeight;
    for (uint32_t i = 0u; i < pixels; ++i) {
      const uint16_t *texel = probeMapped + size_t(i) * 4u;
      const float r = godRayHalfToFloat(texel[0]);
      const float g = godRayHalfToFloat(texel[1]);
      const float b = godRayHalfToFloat(texel[2]);
      const float a = godRayHalfToFloat(texel[3]);
      const float lum = (r + g + b) * (1.0f / 3.0f);
      rgbSum += double(lum);
      rgbMax = std::max(rgbMax, lum);
      aSum += double(a);
      aMin = std::min(aMin, a);
    }
    RTLogFlushed(std::string("[GODRAY PROBE] rgb mean=") +
                 std::to_string(rgbSum / double(pixels)) +
                 " max=" + std::to_string(rgbMax) +
                 " a mean=" + std::to_string(aSum / double(pixels)) +
                 " min=" + std::to_string(aMin));
    probeCopyPending = false;
  }

  VkImageMemoryBarrier toSrc{};
  toSrc.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  toSrc.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  toSrc.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  toSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  toSrc.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  toSrc.image = g_godRayTargetImage;
  toSrc.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  toSrc.subresourceRange.levelCount = 1u;
  toSrc.subresourceRange.layerCount = 1u;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                       nullptr, 1u, &toSrc);

  VkBufferImageCopy region{};
  region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  region.imageSubresource.layerCount = 1u;
  region.imageExtent = {g_godRayWidth, g_godRayHeight, 1u};
  vkCmdCopyImageToBuffer(cmd, g_godRayTargetImage, VK_IMAGE_LAYOUT_GENERAL,
                         probeBuffer, 1u, &region);

  VkImageMemoryBarrier back{};
  back.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  back.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  back.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  back.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  back.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  back.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
  back.image = g_godRayTargetImage;
  back.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  back.subresourceRange.levelCount = 1u;
  back.subresourceRange.layerCount = 1u;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &back);

  probeCopyPending = true;
}

// =============================================================================
// 2026-11-18：`volumetric_light.comp` 这条"独立均匀雾"光柱在雾开启时跳过。
//
// 2026-11-20 事实订正（原注释写错了，别再据此推断）：
//   该着色器第 17 行是 `#define VL_AIR_GODRAYS 0`（自 0.42 起，从未改成 1），
//   而整块 march 都包在 `#if VL_AIR_GODRAYS` 里，所以宏为 0 时 main
//   唯一执行到的 是 709 行 `#else storeGodRayNeutral(pixel); #endif` ——
//   逐像素写 (0,0,0,1)。 实测：[GODRAY] dispatch=1 但 [GODRAY PROBE] rgb=0 /
//   a=1。 也就是说这条老链**从来不是**雾或光柱的来源，它一直在空转。
//
// 因此现阶段（2026-11-20 用户裁决）：
//   · 体积雾/体积光 = froxel 链（recordFogFroxelPasses）独占，与本函数无关；
//   · 本函数只保留给老链的 dispatch/composite 与 ReSTIR 体积光路径（后者
//     由 vol_restir_* 写 g_godRayTargetImage，需要 god_ray_composite 消费）。
//   · 老链这条空转的 march 每次全屏写一遍中性值，画面无影响；要彻底省掉就
//     把下面返回值改成 false，但要确认 volRestirEnabled() == 0 或另找消费者。
// =============================================================================
static bool godRayHazePassEnabled() {
  // 2026-11-20（用户裁决：回到早期路线）：这一遍重新设为**主路径**。
  //
  // ⚠ 上述"主路径"的前提不成立（见上方订正）：老链在 VL_AIR_GODRAYS=0 下
  // 只写中性值。保留 true 仅是为了维持 god_ray_composite 的调度与 ReSTIR
  // 体积光的消费链，不作为雾的来源。
  //
  // 保留环境变量做 A/B：ORION_GODRAY_LEGACY=0 可强制关掉。
  static const bool legacy = []() {
    const char *raw = std::getenv("ORION_GODRAY_LEGACY");

    if (raw != nullptr && raw[0] == '0') {
      return false;
    }
    return true;
  }();

  return legacy;
}

namespace {
constexpr uint32_t NC_CLIP_XZ = 96u;
constexpr uint32_t NC_CLIP_Y = 24u;
constexpr uint32_t NC_CLIP_Y2 = 48u;
constexpr uint32_t NC_RES_XZ = 48u;
constexpr uint32_t NC_RES_Y = 12u;
constexpr uint32_t NC_RES_Y2 = 24u;
constexpr uint32_t NC_RES_VOXELS_PER_CASCADE = NC_RES_XZ * NC_RES_Y * NC_RES_XZ;

struct CloudClipmapPush {
  uint32_t sliceStartZ;
  uint32_t sliceCountZ;
  uint32_t cascadeMask;
  uint32_t pad0;
};

struct CloudResidualPush {
  uint32_t batchOffset;
  uint32_t totalVoxels;
  uint32_t frameSeed;
  uint32_t pad0;
};

VkDescriptorSetLayout g_cloudNcMapSetLayout = VK_NULL_HANDLE;
VkDescriptorPool g_cloudNcMapPool = VK_NULL_HANDLE;
VkDescriptorSet g_cloudNcMapSet = VK_NULL_HANDLE;
VkPipelineLayout g_cloudNcMapPipelineLayout = VK_NULL_HANDLE;
VkPipeline g_cloudNcMapPipeline = VK_NULL_HANDLE;
bool g_cloudNcMapFailed = false;

VkImage g_cloudMsCacheImage = VK_NULL_HANDLE;
VkDeviceMemory g_cloudMsCacheMemory = VK_NULL_HANDLE;
VkImageView g_cloudMsCacheView = VK_NULL_HANDLE;
VkImage g_cloudFroxel1Image = VK_NULL_HANDLE;
VkDeviceMemory g_cloudFroxel1Memory = VK_NULL_HANDLE;
VkImageView g_cloudFroxel1View = VK_NULL_HANDLE;
VkSampler g_cloudMsCacheSampler = VK_NULL_HANDLE;
VkBuffer g_cloudNeuralMsWeightsBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_cloudNeuralMsWeightsMemory = VK_NULL_HANDLE;
VkDescriptorSetLayout g_cloudMsCacheSetLayout = VK_NULL_HANDLE;
VkDescriptorPool g_cloudMsCachePool = VK_NULL_HANDLE;
VkDescriptorSet g_cloudMsCacheSet = VK_NULL_HANDLE;
VkPipelineLayout g_cloudMsCachePipelineLayout = VK_NULL_HANDLE;
VkPipeline g_cloudMsCachePipeline = VK_NULL_HANDLE;
bool g_cloudMsCacheFailed = false;
bool g_cloudMsCacheLayoutReady = false;
VkDescriptorSet g_cloudMsCacheBoundSet = VK_NULL_HANDLE;
uint64_t g_cloudMsCacheBoundGen = 0u;

} // namespace

VkImage g_fogOnlineResidualImage = VK_NULL_HANDLE;
VkDeviceMemory g_fogOnlineResidualMemory = VK_NULL_HANDLE;
VkImageView g_fogOnlineResidualView = VK_NULL_HANDLE;
VkDescriptorSetLayout g_fogOnlineResidualSetLayout = VK_NULL_HANDLE;
VkDescriptorPool g_fogOnlineResidualPool = VK_NULL_HANDLE;
VkDescriptorSet g_fogOnlineResidualSet = VK_NULL_HANDLE;
VkPipelineLayout g_fogOnlineResidualPipelineLayout = VK_NULL_HANDLE;
VkPipeline g_fogOnlineResidualPipeline = VK_NULL_HANDLE;
bool g_fogOnlineResidualFailed = false;
std::atomic<bool> g_fogOnlineResidualNeedsClear{true};
VkBuffer g_fogOnlineResidualBoundCam = VK_NULL_HANDLE;
VkAccelerationStructureKHR g_fogOnlineResidualBoundTlas = VK_NULL_HANDLE;
VkImageView g_fogOnlineResidualBoundCloudShadow = VK_NULL_HANDLE;
VkImageView g_fogOnlineResidualBoundDensity = VK_NULL_HANDLE;
VkImageView g_fogOnlineResidualBoundSky = VK_NULL_HANDLE;
VkImageView g_fogOnlineResidualBoundOut = VK_NULL_HANDLE;
uint32_t g_fogOnlineResidualFrameSeed = 0u;

void ensureFogOnlineResidualResources() {
  if (g_fogOnlineResidualFailed || g_device == VK_NULL_HANDLE) {
    return;
  }
  if (g_fogOnlineResidualPipeline != VK_NULL_HANDLE &&
      g_fogOnlineResidualView != VK_NULL_HANDLE &&
      g_fogOnlineResidualSet != VK_NULL_HANDLE) {
    return;
  }
  try {
    if (g_fogOnlineResidualImage == VK_NULL_HANDLE) {
      VkImageCreateInfo imgInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      imgInfo.imageType = VK_IMAGE_TYPE_3D;
      imgInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
      imgInfo.extent = {16u, 8u, 16u};
      imgInfo.mipLevels = 1u;
      imgInfo.arrayLayers = 1u;
      imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
      imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
      imgInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      check(
          vkCreateImage(g_device, &imgInfo, nullptr, &g_fogOnlineResidualImage),
          "fog online residual image create failed");

      VkMemoryRequirements req{};
      vkGetImageMemoryRequirements(g_device, g_fogOnlineResidualImage, &req);
      VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      alloc.allocationSize = req.size;
      alloc.memoryTypeIndex =
          findMemoryType(g_physicalDevice, req.memoryTypeBits,
                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      check(vkAllocateMemory(g_device, &alloc, nullptr,
                             &g_fogOnlineResidualMemory),
            "fog online residual alloc failed");
      check(vkBindImageMemory(g_device, g_fogOnlineResidualImage,
                              g_fogOnlineResidualMemory, 0u),
            "fog online residual bind failed");

      VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      viewInfo.image = g_fogOnlineResidualImage;
      viewInfo.viewType = VK_IMAGE_VIEW_TYPE_3D;
      viewInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
      viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      check(vkCreateImageView(g_device, &viewInfo, nullptr,
                              &g_fogOnlineResidualView),
            "fog online residual view failed");
      g_fogOnlineResidualNeedsClear.store(true);
    }

    if (g_fogOnlineResidualSetLayout == VK_NULL_HANDLE) {
      VkDescriptorSetLayoutBinding bindings[6]{};
      bindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      bindings[1] = {1u, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      bindings[2] = {2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      bindings[3] = {3u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      bindings[4] = {4u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      bindings[5] = {5u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      VkDescriptorSetLayoutCreateInfo dsl{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      dsl.bindingCount = 6u;
      dsl.pBindings = bindings;
      check(vkCreateDescriptorSetLayout(g_device, &dsl, nullptr,
                                        &g_fogOnlineResidualSetLayout),
            "fog online residual set layout failed");
    }

    if (g_fogOnlineResidualPool == VK_NULL_HANDLE) {
      VkDescriptorPoolSize sizes[4] = {
          {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u},
          {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u},
          {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3u},
          {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u}};
      VkDescriptorPoolCreateInfo pi{
          VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      pi.maxSets = 1u;
      pi.poolSizeCount = 4u;
      pi.pPoolSizes = sizes;
      check(vkCreateDescriptorPool(g_device, &pi, nullptr,
                                   &g_fogOnlineResidualPool),
            "fog online residual pool failed");

      VkDescriptorSetAllocateInfo ai{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      ai.descriptorPool = g_fogOnlineResidualPool;
      ai.descriptorSetCount = 1u;
      ai.pSetLayouts = &g_fogOnlineResidualSetLayout;
      check(vkAllocateDescriptorSets(g_device, &ai, &g_fogOnlineResidualSet),
            "fog online residual set alloc failed");
    }

    if (g_fogOnlineResidualPipelineLayout == VK_NULL_HANDLE) {
      VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0u, 16u};
      VkPipelineLayoutCreateInfo pli{
          VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      pli.setLayoutCount = 1u;
      pli.pSetLayouts = &g_fogOnlineResidualSetLayout;
      pli.pushConstantRangeCount = 1u;
      pli.pPushConstantRanges = &pr;
      check(vkCreatePipelineLayout(g_device, &pli, nullptr,
                                   &g_fogOnlineResidualPipelineLayout),
            "fog online residual pipeline layout failed");
    }

    if (g_fogOnlineResidualPipeline == VK_NULL_HANDLE) {
      const std::vector<uint8_t> code =
          loadSpv("shaders/fog_online_residual.comp.spv");
      VkShaderModule mod = createShaderModule(g_device, code);
      VkPipelineShaderStageCreateInfo st{
          VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
      st.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      st.module = mod;
      st.pName = "main";
      VkComputePipelineCreateInfo ci{
          VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.stage = st;
      ci.layout = g_fogOnlineResidualPipelineLayout;
      const VkResult res =
          vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u, &ci,
                                   nullptr, &g_fogOnlineResidualPipeline);
      vkDestroyShaderModule(g_device, mod, nullptr);
      check(res, "fog online residual pipeline failed");
      RTLog("[FOG ONLINE RES] pipeline ready (16x8x16)");
    }
  } catch (const std::exception &e) {
    g_fogOnlineResidualFailed = true;
    RTLog(std::string("[FOG ONLINE RES] disabled: ") + e.what());
  }
}

void recordFogOnlineResidual(VkCommandBuffer cmd, float maxDistance) {
  extern VkImageView g_fogOnlineResidualView;
  void ensureFogOnlineResidualResources();
  ensureFogOnlineResidualResources();
  if (g_fogOnlineResidualFailed ||
      g_fogOnlineResidualPipeline == VK_NULL_HANDLE ||
      g_fogOnlineResidualSet == VK_NULL_HANDLE ||
      g_fogOnlineResidualView == VK_NULL_HANDLE ||
      g_cameraUboBuffer == VK_NULL_HANDLE || g_tlas == VK_NULL_HANDLE ||
      g_fogFroxelDensityView == VK_NULL_HANDLE ||
      g_volumetricCloudSampler == VK_NULL_HANDLE) {
    return;
  }

  bool histValid = true;
  if (g_fogOnlineResidualNeedsClear.exchange(false)) {
    histValid = false;
    VkImageMemoryBarrier toClr{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    toClr.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    toClr.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    toClr.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toClr.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toClr.srcAccessMask = 0u;
    toClr.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toClr.image = g_fogOnlineResidualImage;
    toClr.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                         nullptr, 1u, &toClr);
    const VkClearColorValue zeroVal{{0.0f, 0.0f, 0.0f, 0.0f}};
    vkCmdClearColorImage(cmd, g_fogOnlineResidualImage, VK_IMAGE_LAYOUT_GENERAL,
                         &zeroVal, 1u, &toClr.subresourceRange);
    toClr.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    toClr.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toClr.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 1u, &toClr);
  } else {
    // 2026-12-13 R10-2: 雾残差校准本就是慢速时间 EMA（16x8x16x3=6144 条 RT 探针），
    // 稳态隔帧更新（偶数帧执行），无观感损失减半 RT 探针开销。回退：置 false。
    constexpr bool kFogOnlineResSkipAltR10 = true;
    if (kFogOnlineResSkipAltR10 && ((g_perfL10FrameSerial & 1u) != 0u)) {
      return;
    }
  }

  const bool cloudShadowValid =
      (g_cloudEnabled.load() && g_cloudShadowLayoutReady &&
       g_cloudShadowView != VK_NULL_HANDLE);
  VkImageView cloudShadowView =
      cloudShadowValid ? g_cloudShadowView : g_fogFroxelDensityView;
  const bool skyReady = (g_skyScatteringView != VK_NULL_HANDLE &&
                         g_skyAtmosphereSampler != VK_NULL_HANDLE &&
                         g_skyScatteringLayout == VK_IMAGE_LAYOUT_GENERAL);
  VkImageView skyView = skyReady ? g_skyScatteringView : g_fogFroxelDensityView;
  VkSampler skySampler =
      skyReady ? g_skyAtmosphereSampler : g_volumetricCloudSampler;

  if (g_fogOnlineResidualBoundCam != g_cameraUboBuffer ||
      g_fogOnlineResidualBoundTlas != g_tlas ||
      g_fogOnlineResidualBoundCloudShadow != cloudShadowView ||
      g_fogOnlineResidualBoundDensity != g_fogFroxelDensityView ||
      g_fogOnlineResidualBoundSky != skyView ||
      g_fogOnlineResidualBoundOut != g_fogOnlineResidualView) {
    VkDescriptorBufferInfo camInfo{g_cameraUboBuffer, 0u, sizeof(CameraUBO)};
    VkWriteDescriptorSetAccelerationStructureKHR tlasInfo{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    tlasInfo.accelerationStructureCount = 1u;
    tlasInfo.pAccelerationStructures = &g_tlas;
    VkDescriptorImageInfo cloudShInfo{g_volumetricCloudSampler, cloudShadowView,
                                      VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo densInfo{g_volumetricCloudSampler,
                                   g_fogFroxelDensityView,
                                   VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo skyInfo{skySampler, skyView, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo outInfo{VK_NULL_HANDLE, g_fogOnlineResidualView,
                                  VK_IMAGE_LAYOUT_GENERAL};

    VkWriteDescriptorSet w[6]{};
    w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            nullptr,
            g_fogOnlineResidualSet,
            0u,
            0u,
            1u,
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            nullptr,
            &camInfo,
            nullptr};
    w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            &tlasInfo,
            g_fogOnlineResidualSet,
            1u,
            0u,
            1u,
            VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
            nullptr,
            nullptr,
            nullptr};
    w[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            nullptr,
            g_fogOnlineResidualSet,
            2u,
            0u,
            1u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            &cloudShInfo,
            nullptr,
            nullptr};
    w[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            nullptr,
            g_fogOnlineResidualSet,
            3u,
            0u,
            1u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            &densInfo,
            nullptr,
            nullptr};
    w[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            nullptr,
            g_fogOnlineResidualSet,
            4u,
            0u,
            1u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            &skyInfo,
            nullptr,
            nullptr};
    w[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            nullptr,
            g_fogOnlineResidualSet,
            5u,
            0u,
            1u,
            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            &outInfo,
            nullptr,
            nullptr};
    vkUpdateDescriptorSets(g_device, 6u, w, 0u, nullptr);

    g_fogOnlineResidualBoundCam = g_cameraUboBuffer;
    g_fogOnlineResidualBoundTlas = g_tlas;
    g_fogOnlineResidualBoundCloudShadow = cloudShadowView;
    g_fogOnlineResidualBoundDensity = g_fogFroxelDensityView;
    g_fogOnlineResidualBoundSky = skyView;
    g_fogOnlineResidualBoundOut = g_fogOnlineResidualView;
  }

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    g_fogOnlineResidualPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_fogOnlineResidualPipelineLayout, 0u, 1u,
                          &g_fogOnlineResidualSet, 0u, nullptr);
  const float push[4] = {maxDistance, histValid ? 1.0f : 0.0f,
                         cloudShadowValid ? 1.0f : 0.0f,
                         float(++g_fogOnlineResidualFrameSeed & 0xFFFFu)};
  vkCmdPushConstants(cmd, g_fogOnlineResidualPipelineLayout,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(push), push);
  vkCmdDispatch(cmd, 4u, 2u, 4u);

  VkMemoryBarrier postRes{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  postRes.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  postRes.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u, &postRes,
                       0u, nullptr, 0u, nullptr);
}

namespace {

VkImage g_cloudOnlineResidualImage = VK_NULL_HANDLE;
VkDeviceMemory g_cloudOnlineResidualMemory = VK_NULL_HANDLE;
VkImageView g_cloudOnlineResidualView = VK_NULL_HANDLE;
VkImage g_cloudOnlineResidualShImage = VK_NULL_HANDLE;
VkDeviceMemory g_cloudOnlineResidualShMemory = VK_NULL_HANDLE;
VkImageView g_cloudOnlineResidualShView = VK_NULL_HANDLE;
VkSampler g_cloudOnlineResidualSampler = VK_NULL_HANDLE;
VkDescriptorSetLayout g_cloudOnlineResidualSetLayout = VK_NULL_HANDLE;
VkDescriptorPool g_cloudOnlineResidualPool = VK_NULL_HANDLE;
VkDescriptorSet g_cloudOnlineResidualSet = VK_NULL_HANDLE;
VkPipelineLayout g_cloudOnlineResidualPipelineLayout = VK_NULL_HANDLE;
VkPipeline g_cloudOnlineResidualPipeline = VK_NULL_HANDLE;
bool g_cloudOnlineResidualFailed = false;
bool g_cloudOnlineResidualLayoutReady = false;
std::atomic<bool> g_cloudOnlineResidualNeedsClear{true};
uint32_t g_cloudOnlineResidualBatchOffset = 0u;

constexpr uint32_t NC_REFL_DOME_SIZE = 384u;
constexpr uint32_t NC_REFL_DOME_MIPS = 4u;
constexpr uint32_t NC_GI_DOME_SIZE = NC_REFL_DOME_SIZE >> 3u;
// Layer 0 remains a normal 2D sampler for all consumers. Only the compute
// pass sees the two private interpolation endpoints in layers 1 and 2.
constexpr uint32_t NC_DOME_LAYERS = 3u;
constexpr uint32_t NC_DOME_PHASES = 12u;
static_assert(NC_REFL_DOME_SIZE % (8u * NC_DOME_PHASES) == 0u);
struct CloudReflDomePush {
  uint32_t rowStart;
  uint32_t rowCount;
  uint32_t phase;
  uint32_t phaseCount;
};
VkImage g_cloudReflDomeImage = VK_NULL_HANDLE;
VkDeviceMemory g_cloudReflDomeMemory = VK_NULL_HANDLE;
VkImageView g_cloudReflDomeView = VK_NULL_HANDLE;
VkImageView g_cloudReflDomeMip0View = VK_NULL_HANDLE;
VkImageView g_cloudReflDomeStorageView = VK_NULL_HANDLE;
VkImageView g_cloudReflDomeMip3View = VK_NULL_HANDLE;
VkSampler g_cloudReflDomeSampler = VK_NULL_HANDLE;
VkDescriptorSetLayout g_cloudReflDomeSetLayout = VK_NULL_HANDLE;
VkDescriptorPool g_cloudReflDomePool = VK_NULL_HANDLE;
VkDescriptorSet g_cloudReflDomeSet = VK_NULL_HANDLE;
VkPipelineLayout g_cloudReflDomePipelineLayout = VK_NULL_HANDLE;
VkPipeline g_cloudReflDomePipeline = VK_NULL_HANDLE;
VkDescriptorSetLayout g_cloudGiDomeFilterSetLayout = VK_NULL_HANDLE;
VkDescriptorPool g_cloudGiDomeFilterPool = VK_NULL_HANDLE;
VkDescriptorSet g_cloudGiDomeFilterSet = VK_NULL_HANDLE;
VkPipelineLayout g_cloudGiDomeFilterPipelineLayout = VK_NULL_HANDLE;
VkPipeline g_cloudGiDomeFilterPipeline = VK_NULL_HANDLE;
bool g_cloudReflDomeFailed = false;
bool g_cloudReflDomeLayoutReady = false;
std::atomic<bool> g_cloudReflDomeNeedsFullRebuild{true};
VkImageView g_cloudReflDomeSkyBoundView = VK_NULL_HANDLE;
float g_cloudReflDomeLastCamX = 0.0f;
float g_cloudReflDomeLastCamY = 0.0f;
float g_cloudReflDomeLastCamZ = 0.0f;
float g_cloudReflDomeLastSunY = -99.0f;
uint32_t g_cloudReflDomeSliceIdx = 0u;
// 2026-12-13 R9-1a: 大位移/调时触发云反穹顶重建改为 4 帧各 96 行扫频（消除单帧 384 行 6.36ms rtpipe 尖峰）。
// 回退：置 kCloudReflDomeBigJumpSweepR9 = false 恢复单帧 384 行全量重建。
constexpr bool kCloudReflDomeBigJumpSweepR9 = true;
uint32_t g_cloudReflDomeFastSweepRemaining = 0u;

bool createCloudNcMapPass() {
  if (g_cloudNcMapPipeline != VK_NULL_HANDLE) {
    return true;
  }
  if (g_cloudNcMapFailed || g_device == VK_NULL_HANDLE ||
      g_cameraUboBuffer == VK_NULL_HANDLE ||
      g_cloudV4AtlasView == VK_NULL_HANDLE) {
    return false;
  }
  try {
    if (g_cloudWeatherNeuralWeightsBuffer == VK_NULL_HANDLE) {
      const CloudWeatherNeuralWeightsUbo wWeights =
          getTrainedWeatherNeuralWeights();
      uploadDeviceLocalBufferOnce(
          &wWeights, sizeof(CloudWeatherNeuralWeightsUbo),
          VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, g_cloudWeatherNeuralWeightsBuffer,
          g_cloudWeatherNeuralWeightsMemory);
    }

    VkDescriptorSetLayoutBinding bindings[4]{};
    bindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[1] = {1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[2] = {2u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[3] = {3u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo layoutInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = 4u;
    layoutInfo.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(g_device, &layoutInfo, nullptr,
                                      &g_cloudNcMapSetLayout),
          "nc cloud map set layout failed");

    VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2u},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u}};
    VkDescriptorPoolCreateInfo poolInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 1u;
    poolInfo.poolSizeCount = 3u;
    poolInfo.pPoolSizes = poolSizes;
    check(
        vkCreateDescriptorPool(g_device, &poolInfo, nullptr, &g_cloudNcMapPool),
        "nc cloud map pool failed");

    VkDescriptorSetAllocateInfo allocInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocInfo.descriptorPool = g_cloudNcMapPool;
    allocInfo.descriptorSetCount = 1u;
    allocInfo.pSetLayouts = &g_cloudNcMapSetLayout;
    check(vkAllocateDescriptorSets(g_device, &allocInfo, &g_cloudNcMapSet),
          "nc cloud map set allocate failed");

    const bool useDynamic =
        (g_dynamicSkyCloudMode.load() == 1) && ensureCloudDynamicResources();
    VkDescriptorBufferInfo camInfo{g_cameraUboBuffer, 0u, sizeof(CameraUBO)};
    VkDescriptorImageInfo outInfo{VK_NULL_HANDLE, g_cloudV4AtlasView,
                                  VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo weatherNnInfo{
        useDynamic ? g_cloudWeatherNeuralWeightsDynamicBuffer
               : g_cloudWeatherNeuralWeightsBuffer,
        0u, sizeof(CloudWeatherNeuralWeightsUbo)};
    VkDescriptorImageInfo dynamic2dPackInfo{
        (g_cloudDynamic2dPackView != VK_NULL_HANDLE) ? g_cloudDynamic2dPackSampler
                                                 : g_cloudV4AtlasSampler,
        (g_cloudDynamic2dPackView != VK_NULL_HANDLE) ? g_cloudDynamic2dPackView
                                                 : g_cloudV4AtlasView,
        (g_cloudDynamic2dPackView != VK_NULL_HANDLE)
            ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
            : VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[4]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudNcMapSet,
                 0u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                 nullptr,
                 &camInfo,
                 nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudNcMapSet,
                 1u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 &outInfo,
                 nullptr,
                 nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudNcMapSet,
                 2u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                 nullptr,
                 &weatherNnInfo,
                 nullptr};
    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudNcMapSet,
                 3u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &dynamic2dPackInfo,
                 nullptr,
                 nullptr};
    vkUpdateDescriptorSets(g_device, 4u, writes, 0u, nullptr);

    const std::vector<uint8_t> code =
        loadSpv("shaders/cloud_neural_map.comp.spv");
    VkShaderModule shader = createShaderModule(g_device, code);

    VkPipelineLayoutCreateInfo plInfo{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plInfo.setLayoutCount = 1u;
    plInfo.pSetLayouts = &g_cloudNcMapSetLayout;
    check(vkCreatePipelineLayout(g_device, &plInfo, nullptr,
                                 &g_cloudNcMapPipelineLayout),
          "nc cloud map pipeline layout failed");

    VkComputePipelineCreateInfo cpInfo{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpInfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    nullptr,
                    0u,
                    VK_SHADER_STAGE_COMPUTE_BIT,
                    shader,
                    "main",
                    nullptr};
    cpInfo.layout = g_cloudNcMapPipelineLayout;
    check(vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u,
                                   &cpInfo, nullptr, &g_cloudNcMapPipeline),
          "nc cloud map pipeline failed");
    vkDestroyShaderModule(g_device, shader, nullptr);

    RTLog("[CLOUD NC] dynamic CloudMap pass ready (512x512)");
    return true;
  } catch (...) {
    RTLog("[CLOUD NC] dynamic CloudMap pass creation failed");
    g_cloudNcMapFailed = true;
    return false;
  }
}

struct CloudNcMapSignature {
  std::array<float, 8> yunjing{};
  float coverage = -1.0f;
  float clusterBreakup = -1.0f;
  float weatherScale = -1.0f;
  float profileCurve = -1.0f;
  float cloudType = -1.0f;
  float weatherCoupling = -1.0f;
  float rain = -1.0f;
  int morphMode = -1;
  float anvilStrength = -1.0f;
  float waveDeckStrength = -1.0f;
  bool valid = false;
};
CloudNcMapSignature g_cloudNcMapSignature{};

void invalidateCloudV10ShadowCacheForDynamicSwap();
void markCloudV10ShadowCacheDirty();
void syncCloudDynamicModeDescriptorsIfNeeded() {
  int wantDynamic = (g_dynamicSkyCloudMode.load() == 1) ? 1 : 0;
  if (wantDynamic == g_cloudAppliedDynamicMode) {
    return;
  }
  if (wantDynamic == 1 && !ensureCloudDynamicResources()) {
    wantDynamic = 0;
  }
  if (wantDynamic == g_cloudAppliedDynamicMode) {
    return;
  }
  FGDeviceWaitIdle(g_device);

  std::vector<VkWriteDescriptorSet> writes;
  VkDescriptorBufferInfo weatherNnInfo{
      (wantDynamic && g_cloudWeatherNeuralWeightsDynamicBuffer != VK_NULL_HANDLE)
          ? g_cloudWeatherNeuralWeightsDynamicBuffer
          : g_cloudWeatherNeuralWeightsBuffer,
      0u, sizeof(CloudWeatherNeuralWeightsUbo)};
  VkDescriptorBufferInfo msNnInfo{
      (wantDynamic && g_cloudNeuralMsWeightsDynamicBuffer != VK_NULL_HANDLE)
          ? g_cloudNeuralMsWeightsDynamicBuffer
          : g_cloudNeuralMsWeightsBuffer,
      0u, sizeof(CloudFroxelNeuralWeightsUbo)};
  VkDescriptorImageInfo baseInfo{
      (wantDynamic && g_cloudDynamicFormationView != VK_NULL_HANDLE)
          ? g_cloudDynamicFormationSampler
          : g_cloudV4BaseSampler,
      (wantDynamic && g_cloudDynamicFormationView != VK_NULL_HANDLE)
          ? g_cloudDynamicFormationView
          : g_cloudV4BaseView,
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkDescriptorImageInfo cellsInfo{
      (wantDynamic && g_cloudDynamicCellsView != VK_NULL_HANDLE)
          ? g_cloudDynamicCellsSampler
          : g_cloudV4WorleySampler,
      (wantDynamic && g_cloudDynamicCellsView != VK_NULL_HANDLE) ? g_cloudDynamicCellsView
                                                         : g_cloudV4WorleyView,
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

  if (g_cloudNcMapSet != VK_NULL_HANDLE &&
      weatherNnInfo.buffer != VK_NULL_HANDLE) {
    writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                      g_cloudNcMapSet, 2u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr,
                      &weatherNnInfo, nullptr});
  }
  VkDescriptorImageInfo dynamic2dPackInfo{
      (wantDynamic && g_cloudDynamic2dPackView != VK_NULL_HANDLE)
          ? g_cloudDynamic2dPackSampler
          : g_cloudV4AtlasSampler,
      (wantDynamic && g_cloudDynamic2dPackView != VK_NULL_HANDLE) ? g_cloudDynamic2dPackView
                                                          : g_cloudV4AtlasView,
      (wantDynamic && g_cloudDynamic2dPackView != VK_NULL_HANDLE)
          ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
          : VK_IMAGE_LAYOUT_GENERAL};
  if (g_cloudNcMapSet != VK_NULL_HANDLE &&
      dynamic2dPackInfo.imageView != VK_NULL_HANDLE) {
    writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                      g_cloudNcMapSet, 3u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &dynamic2dPackInfo,
                      nullptr, nullptr});
  }
  VkDescriptorImageInfo dynamicProfile2dInfo{
      (wantDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE)
          ? g_cloudDynamicProfile2dSampler
          : g_cloudV4AtlasSampler,
      (wantDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE)
          ? g_cloudDynamicProfile2dView
          : g_cloudV4AtlasView,
      (wantDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE)
          ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
          : VK_IMAGE_LAYOUT_GENERAL};
  if (g_cloudMsCacheSet != VK_NULL_HANDLE &&
      baseInfo.imageView != VK_NULL_HANDLE &&
      cellsInfo.imageView != VK_NULL_HANDLE &&
      msNnInfo.buffer != VK_NULL_HANDLE) {
    writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                      g_cloudMsCacheSet, 2u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &baseInfo,
                      nullptr, nullptr});
    writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                      g_cloudMsCacheSet, 3u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cellsInfo,
                      nullptr, nullptr});
    writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                      g_cloudMsCacheSet, 6u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &msNnInfo,
                      nullptr});
    if (dynamicProfile2dInfo.imageView != VK_NULL_HANDLE) {
      writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                        g_cloudMsCacheSet, 9u, 0u, 1u,
                        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                        &dynamicProfile2dInfo, nullptr, nullptr});
    }
  }
  if (g_cloudOnlineResidualSet != VK_NULL_HANDLE &&
      baseInfo.imageView != VK_NULL_HANDLE &&
      cellsInfo.imageView != VK_NULL_HANDLE &&
      msNnInfo.buffer != VK_NULL_HANDLE) {
    writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                      g_cloudOnlineResidualSet, 2u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &baseInfo,
                      nullptr, nullptr});
    writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                      g_cloudOnlineResidualSet, 3u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cellsInfo,
                      nullptr, nullptr});
    writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                      g_cloudOnlineResidualSet, 5u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &msNnInfo,
                      nullptr});
    if (dynamicProfile2dInfo.imageView != VK_NULL_HANDLE) {
      writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                        g_cloudOnlineResidualSet, 9u, 0u, 1u,
                        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                        &dynamicProfile2dInfo, nullptr, nullptr});
    }
  }
  if (g_volumetricCloudRenderSet != VK_NULL_HANDLE &&
      baseInfo.imageView != VK_NULL_HANDLE &&
      cellsInfo.imageView != VK_NULL_HANDLE) {
    writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                      g_volumetricCloudRenderSet, 9u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &baseInfo,
                      nullptr, nullptr});
    writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                      g_volumetricCloudRenderSet, 10u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cellsInfo,
                      nullptr, nullptr});
    if (dynamicProfile2dInfo.imageView != VK_NULL_HANDLE) {
      writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                        g_volumetricCloudRenderSet, 37u, 0u, 1u,
                        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                        &dynamicProfile2dInfo, nullptr, nullptr});
    }
  }
  if (g_volumetricCloudCompositeSet != VK_NULL_HANDLE &&
      baseInfo.imageView != VK_NULL_HANDLE &&
      cellsInfo.imageView != VK_NULL_HANDLE) {
    VkDescriptorSet compSets[2] = {g_volumetricCloudCompositeSet,
                                   g_volumetricCloudCompositeSetAlt};
    for (VkDescriptorSet cs : compSets) {
      if (cs == VK_NULL_HANDLE)
        continue;
      writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, cs, 8u,
                        0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                        &baseInfo, nullptr, nullptr});
      writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, cs, 9u,
                        0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                        &cellsInfo, nullptr, nullptr});
      if (dynamic2dPackInfo.imageView != VK_NULL_HANDLE) {
        writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, cs,
                          17u, 0u, 1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &dynamic2dPackInfo, nullptr, nullptr});
      }
    }
  }
  if (g_cloudReflDomeSet != VK_NULL_HANDLE &&
      baseInfo.imageView != VK_NULL_HANDLE &&
      cellsInfo.imageView != VK_NULL_HANDLE) {
    writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                      g_cloudReflDomeSet, 2u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &baseInfo,
                      nullptr, nullptr});
    writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                      g_cloudReflDomeSet, 3u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cellsInfo,
                      nullptr, nullptr});
    if (dynamicProfile2dInfo.imageView != VK_NULL_HANDLE) {
      writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                        g_cloudReflDomeSet, 10u, 0u, 1u,
                        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                        &dynamicProfile2dInfo, nullptr, nullptr});
    }
  }
  if (g_cloudShadowSet != VK_NULL_HANDLE &&
      baseInfo.imageView != VK_NULL_HANDLE &&
      cellsInfo.imageView != VK_NULL_HANDLE) {
    writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                      g_cloudShadowSet, 2u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &baseInfo,
                      nullptr, nullptr});
    writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                      g_cloudShadowSet, 3u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cellsInfo,
                      nullptr, nullptr});
    if (dynamicProfile2dInfo.imageView != VK_NULL_HANDLE) {
      writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                        g_cloudShadowSet, 5u, 0u, 1u,
                        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                        &dynamicProfile2dInfo, nullptr, nullptr});
    }
  }

  if (!writes.empty()) {
    vkUpdateDescriptorSets(g_device, static_cast<uint32_t>(writes.size()),
                           writes.data(), 0u, nullptr);
  }
  g_cloudAppliedDynamicMode = wantDynamic;
  g_cloudNcMapSignature.valid = false;
  g_cloudMsCacheNeedsFullRebuild.store(true, std::memory_order_relaxed);
  g_cloudReflDomeNeedsFullRebuild.store(true, std::memory_order_relaxed);
  invalidateCloudV10ShadowCacheForDynamicSwap();
}

void recordCloudNcMap(VkCommandBuffer cmd) {
  if (cmd == VK_NULL_HANDLE || !createCloudNcMapPass()) {
    return;
  }
  syncCloudDynamicModeDescriptorsIfNeeded();

  CloudNcMapSignature cur{};
  // Track the actual frame UBO. Disabled profiles leave an all-zero key.
  if (g_cameraUboHost.skyModelParams[0] > 0.5f &&
      g_cameraUboHost.ueCloudB[3] <= -300.0f) {
    std::copy_n(g_cameraUboHost.ueCloudA, 4, cur.yunjing.begin());
    std::copy_n(g_cameraUboHost.ueCloudB, 4, cur.yunjing.begin() + 4);
  }
  const bool shapeChanged = cur.yunjing != g_cloudNcMapSignature.yunjing;
  if (shapeChanged) {
    g_volumetricCloudHistoryNeedsClear.store(true, std::memory_order_relaxed);
    g_cloudOnlineResidualNeedsClear.store(true, std::memory_order_relaxed);
    g_cloudSrHistoryNeedsClear.store(true, std::memory_order_relaxed);
  }
  cur.coverage = g_cameraUboHost.cloudParams[2];
  cur.clusterBreakup = g_cloudClusterBreakup.load();
  cur.weatherScale = g_cloudWeatherScale.load();
  cur.profileCurve = g_cloudProfileCurve.load();
  cur.cloudType = g_cloudType.load();
  cur.weatherCoupling = g_cloudWeatherCoupling.load();
  cur.rain = g_cameraUboHost.weatherParams[0];
  cur.morphMode = g_cloudMorphMode.load();
  cur.anvilStrength = g_cloudAnvilStrength.load();
  cur.waveDeckStrength = g_cloudWaveDeckStrength.load();
  cur.valid = true;

  auto diffF = [](float a, float b) { return std::abs(a - b) > 1.0e-4f; };
  // 2026-12-16 无损消峰：雨强渐变每 tick 递增 0.01，原 1e-4 阈值导致起雨/停雨期间连帧
  // 触发 100 次全量 CloudNcMap + 24 片 MS Cache + ReflDome 重烘（rtpipe 峰值 9.86ms）。
  // 改为 0.015 量化步进（同时保留 0.0 / 1.0 端点即时触发），观感完全一致。
  const bool rainBoundaryCross =
      ((cur.rain <= 1.0e-4f) != (g_cloudNcMapSignature.rain <= 1.0e-4f)) ||
      ((cur.rain >= 0.9999f) != (g_cloudNcMapSignature.rain >= 0.9999f));
  const bool rainDirty =
      rainBoundaryCross || (std::abs(cur.rain - g_cloudNcMapSignature.rain) >= 0.015f);
  const bool dirty =
      shapeChanged || !g_cloudNcMapSignature.valid ||
      diffF(cur.coverage, g_cloudNcMapSignature.coverage) ||
      diffF(cur.clusterBreakup, g_cloudNcMapSignature.clusterBreakup) ||
      diffF(cur.weatherScale, g_cloudNcMapSignature.weatherScale) ||
      diffF(cur.profileCurve, g_cloudNcMapSignature.profileCurve) ||
      diffF(cur.cloudType, g_cloudNcMapSignature.cloudType) ||
      diffF(cur.weatherCoupling, g_cloudNcMapSignature.weatherCoupling) ||
      rainDirty ||
      (cur.morphMode != g_cloudNcMapSignature.morphMode) ||
      diffF(cur.anvilStrength, g_cloudNcMapSignature.anvilStrength) ||
      diffF(cur.waveDeckStrength, g_cloudNcMapSignature.waveDeckStrength);

  if (!dirty) {
    return;
  }
  g_cloudNcMapSignature = cur;
  g_cloudMsCacheNeedsFullRebuild.store(true, std::memory_order_relaxed);
  markCloudV10ShadowCacheDirty();

  VkImageMemoryBarrier preBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  preBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  preBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  preBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  preBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  preBarrier.image = g_cloudV4AtlasImage;
  preBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
  preBarrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
  preBarrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &preBarrier);

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_cloudNcMapPipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_cloudNcMapPipelineLayout, 0u, 1u, &g_cloudNcMapSet,
                          0u, nullptr);
  vkCmdDispatch(cmd, (CLOUD_V4_ATLAS_SIZE + 7u) / 8u,
                (CLOUD_V4_ATLAS_SIZE + 7u) / 8u, 1u);

  preBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  preBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                       0u, 0u, nullptr, 0u, nullptr, 1u, &preBarrier);
}

bool createCloudMsCachePass() {
  if (g_cloudMsCachePipeline != VK_NULL_HANDLE) {
    return true;
  }
  if (g_cloudMsCacheFailed || g_device == VK_NULL_HANDLE ||
      g_cameraUboBuffer == VK_NULL_HANDLE ||
      g_cloudV4AtlasView == VK_NULL_HANDLE ||
      g_cloudV4BaseView == VK_NULL_HANDLE ||
      g_cloudV4WorleyView == VK_NULL_HANDLE) {
    return false;
  }
  try {
    auto allocBind3D = [](VkImage img, VkDeviceMemory &mem, VkImageView &view,
                          const char *label) {
      VkMemoryRequirements req{};
      vkGetImageMemoryRequirements(g_device, img, &req);
      VkMemoryAllocateInfo memAlloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      memAlloc.allocationSize = req.size;
      memAlloc.memoryTypeIndex =
          findMemoryType(g_physicalDevice, req.memoryTypeBits,
                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      check(vkAllocateMemory(g_device, &memAlloc, nullptr, &mem), label);
      check(vkBindImageMemory(g_device, img, mem, 0u), label);

      VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      viewInfo.image = img;
      viewInfo.viewType = VK_IMAGE_VIEW_TYPE_3D;
      viewInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
      viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      check(vkCreateImageView(g_device, &viewInfo, nullptr, &view), label);
    };

    VkImageCreateInfo imgInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imgInfo.imageType = VK_IMAGE_TYPE_3D;
    imgInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    imgInfo.extent = {NC_CLIP_XZ, NC_CLIP_Y2, NC_CLIP_XZ};
    imgInfo.mipLevels = 1u;
    imgInfo.arrayLayers = 1u;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    check(vkCreateImage(g_device, &imgInfo, nullptr, &g_cloudMsCacheImage),
          "clipmap light0 image failed");
    check(vkCreateImage(g_device, &imgInfo, nullptr, &g_cloudFroxel1Image),
          "clipmap light1 image failed");
    allocBind3D(g_cloudMsCacheImage, g_cloudMsCacheMemory, g_cloudMsCacheView,
                "clipmap light0");
    allocBind3D(g_cloudFroxel1Image, g_cloudFroxel1Memory, g_cloudFroxel1View,
                "clipmap light1");

    VkImageCreateInfo resInfo = imgInfo;
    resInfo.extent = {NC_RES_XZ, NC_RES_Y2, NC_RES_XZ};
    resInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    check(
        vkCreateImage(g_device, &resInfo, nullptr, &g_cloudOnlineResidualImage),
        "online residual image failed");
    allocBind3D(g_cloudOnlineResidualImage, g_cloudOnlineResidualMemory,
                g_cloudOnlineResidualView, "online residual");
    check(vkCreateImage(g_device, &resInfo, nullptr,
                        &g_cloudOnlineResidualShImage),
          "online residual sh image failed");
    allocBind3D(g_cloudOnlineResidualShImage, g_cloudOnlineResidualShMemory,
                g_cloudOnlineResidualShView, "online residual sh");

    VkSamplerCreateInfo sampInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampInfo.magFilter = VK_FILTER_LINEAR;
    sampInfo.minFilter = VK_FILTER_LINEAR;
    sampInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampInfo.maxLod = 1.0f;
    check(vkCreateSampler(g_device, &sampInfo, nullptr, &g_cloudMsCacheSampler),
          "clipmap light sampler failed");
    check(vkCreateSampler(g_device, &sampInfo, nullptr,
                          &g_cloudOnlineResidualSampler),
          "online residual sampler failed");

    const CloudFroxelNeuralWeightsUbo nnWeights =
        getTrainedFroxelNeuralWeights();
    uploadDeviceLocalBufferOnce(&nnWeights, sizeof(CloudFroxelNeuralWeightsUbo),
                                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                g_cloudNeuralMsWeightsBuffer,
                                g_cloudNeuralMsWeightsMemory);

    VkDescriptorSetLayoutBinding bindings[10]{};
    bindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[1] = {1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[2] = {2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[3] = {3u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[4] = {4u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[5] = {5u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[6] = {6u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[7] = {7u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[8] = {8u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[9] = {9u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo layoutInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = 10u;
    layoutInfo.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(g_device, &layoutInfo, nullptr,
                                      &g_cloudMsCacheSetLayout),
          "clipmap light set layout failed");

    VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2u},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 6u},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2u}};
    VkDescriptorPoolCreateInfo poolInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 1u;
    poolInfo.poolSizeCount = 3u;
    poolInfo.pPoolSizes = poolSizes;
    check(vkCreateDescriptorPool(g_device, &poolInfo, nullptr,
                                 &g_cloudMsCachePool),
          "clipmap light pool failed");

    VkDescriptorSetAllocateInfo allocInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocInfo.descriptorPool = g_cloudMsCachePool;
    allocInfo.descriptorSetCount = 1u;
    allocInfo.pSetLayouts = &g_cloudMsCacheSetLayout;
    check(vkAllocateDescriptorSets(g_device, &allocInfo, &g_cloudMsCacheSet),
          "clipmap light set allocate failed");

    const bool useDynamic =
        (g_dynamicSkyCloudMode.load() == 1) && ensureCloudDynamicResources();
    VkDescriptorBufferInfo camInfo{g_cameraUboBuffer, 0u, sizeof(CameraUBO)};
    VkDescriptorImageInfo mapInfo{g_cloudV4AtlasSampler, g_cloudV4AtlasView,
                                  VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo baseInfo{
        useDynamic ? g_cloudDynamicFormationSampler : g_cloudV4BaseSampler,
        useDynamic ? g_cloudDynamicFormationView : g_cloudV4BaseView,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo detailInfo{
        useDynamic ? g_cloudDynamicCellsSampler : g_cloudV4WorleySampler,
        useDynamic ? g_cloudDynamicCellsView : g_cloudV4WorleyView,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo out0Info{VK_NULL_HANDLE, g_cloudMsCacheView,
                                   VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo out1Info{VK_NULL_HANDLE, g_cloudFroxel1View,
                                   VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo nnWeightsInfo{
        useDynamic ? g_cloudNeuralMsWeightsDynamicBuffer : g_cloudNeuralMsWeightsBuffer,
        0u, sizeof(CloudFroxelNeuralWeightsUbo)};
    VkDescriptorImageInfo resTexInfo{g_cloudOnlineResidualSampler,
                                     g_cloudOnlineResidualView,
                                     VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo resShTexInfo{g_cloudOnlineResidualSampler,
                                       g_cloudOnlineResidualShView,
                                       VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo prof2dInfo{
        (useDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE)
            ? g_cloudDynamicProfile2dSampler
            : g_cloudV4AtlasSampler,
        (useDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE)
            ? g_cloudDynamicProfile2dView
            : g_cloudV4AtlasView,
        (useDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE)
            ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
            : VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[10]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudMsCacheSet,
                 0u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                 nullptr,
                 &camInfo,
                 nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudMsCacheSet,
                 1u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &mapInfo,
                 nullptr,
                 nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudMsCacheSet,
                 2u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &baseInfo,
                 nullptr,
                 nullptr};
    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudMsCacheSet,
                 3u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &detailInfo,
                 nullptr,
                 nullptr};
    writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudMsCacheSet,
                 4u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 &out0Info,
                 nullptr,
                 nullptr};
    writes[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudMsCacheSet,
                 5u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 &out1Info,
                 nullptr,
                 nullptr};
    writes[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudMsCacheSet,
                 6u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                 nullptr,
                 &nnWeightsInfo,
                 nullptr};
    writes[7] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudMsCacheSet,
                 7u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &resTexInfo,
                 nullptr,
                 nullptr};
    writes[8] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudMsCacheSet,
                 8u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &resShTexInfo,
                 nullptr,
                 nullptr};
    writes[9] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudMsCacheSet,
                 9u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &prof2dInfo,
                 nullptr,
                 nullptr};
    vkUpdateDescriptorSets(g_device, 10u, writes, 0u, nullptr);

    const std::vector<uint8_t> code =
        loadSpv("shaders/cloud_neural_ms_cache.comp.spv");
    VkShaderModule shader = createShaderModule(g_device, code);

    VkPushConstantRange pushRange{VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                                  sizeof(CloudClipmapPush)};
    VkPipelineLayoutCreateInfo plInfo{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plInfo.setLayoutCount = 1u;
    plInfo.pSetLayouts = &g_cloudMsCacheSetLayout;
    plInfo.pushConstantRangeCount = 1u;
    plInfo.pPushConstantRanges = &pushRange;
    check(vkCreatePipelineLayout(g_device, &plInfo, nullptr,
                                 &g_cloudMsCachePipelineLayout),
          "clipmap light pipeline layout failed");

    VkComputePipelineCreateInfo cpInfo{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpInfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    nullptr,
                    0u,
                    VK_SHADER_STAGE_COMPUTE_BIT,
                    shader,
                    "main",
                    nullptr};
    cpInfo.layout = g_cloudMsCachePipelineLayout;
    check(vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u,
                                   &cpInfo, nullptr, &g_cloudMsCachePipeline),
          "clipmap light pipeline failed");
    vkDestroyShaderModule(g_device, shader, nullptr);

    // Online Monte Carlo Residual Correction pass (48x24x48, 4,096
    // voxels/frame)
    try {
      VkDescriptorSetLayoutBinding resBindings[10]{};
      resBindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      resBindings[1] = {1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      resBindings[2] = {2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      resBindings[3] = {3u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      resBindings[4] = {4u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      resBindings[5] = {5u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      resBindings[6] = {6u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      resBindings[7] = {7u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      resBindings[8] = {8u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      resBindings[9] = {9u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      VkDescriptorSetLayoutCreateInfo resLayoutInfo{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      resLayoutInfo.bindingCount = 10u;
      resLayoutInfo.pBindings = resBindings;
      check(vkCreateDescriptorSetLayout(g_device, &resLayoutInfo, nullptr,
                                        &g_cloudOnlineResidualSetLayout),
            "online residual set layout failed");

      VkDescriptorPoolSize resPoolSizes[3] = {
          {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2u},
          {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 6u},
          {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2u}};
      VkDescriptorPoolCreateInfo resPoolInfo{
          VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      resPoolInfo.maxSets = 1u;
      resPoolInfo.poolSizeCount = 3u;
      resPoolInfo.pPoolSizes = resPoolSizes;
      check(vkCreateDescriptorPool(g_device, &resPoolInfo, nullptr,
                                   &g_cloudOnlineResidualPool),
            "online residual pool failed");

      VkDescriptorSetAllocateInfo resAllocInfo{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      resAllocInfo.descriptorPool = g_cloudOnlineResidualPool;
      resAllocInfo.descriptorSetCount = 1u;
      resAllocInfo.pSetLayouts = &g_cloudOnlineResidualSetLayout;
      check(vkAllocateDescriptorSets(g_device, &resAllocInfo,
                                     &g_cloudOnlineResidualSet),
            "online residual set allocate failed");

      VkDescriptorImageInfo resStorageInfo{
          VK_NULL_HANDLE, g_cloudOnlineResidualView, VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo clip0Info{g_cloudMsCacheSampler, g_cloudMsCacheView,
                                      VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo clip1Info{g_cloudMsCacheSampler, g_cloudFroxel1View,
                                      VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo resShStorageInfo{
          VK_NULL_HANDLE, g_cloudOnlineResidualShView, VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet resWrites[10]{};
      resWrites[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                      nullptr,
                      g_cloudOnlineResidualSet,
                      0u,
                      0u,
                      1u,
                      VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                      nullptr,
                      &camInfo,
                      nullptr};
      resWrites[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                      nullptr,
                      g_cloudOnlineResidualSet,
                      1u,
                      0u,
                      1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                      &mapInfo,
                      nullptr,
                      nullptr};
      resWrites[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                      nullptr,
                      g_cloudOnlineResidualSet,
                      2u,
                      0u,
                      1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                      &baseInfo,
                      nullptr,
                      nullptr};
      resWrites[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                      nullptr,
                      g_cloudOnlineResidualSet,
                      3u,
                      0u,
                      1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                      &detailInfo,
                      nullptr,
                      nullptr};
      resWrites[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                      nullptr,
                      g_cloudOnlineResidualSet,
                      4u,
                      0u,
                      1u,
                      VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                      &resStorageInfo,
                      nullptr,
                      nullptr};
      resWrites[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                      nullptr,
                      g_cloudOnlineResidualSet,
                      5u,
                      0u,
                      1u,
                      VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                      nullptr,
                      &nnWeightsInfo,
                      nullptr};
      resWrites[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                      nullptr,
                      g_cloudOnlineResidualSet,
                      6u,
                      0u,
                      1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                      &clip0Info,
                      nullptr,
                      nullptr};
      resWrites[7] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                      nullptr,
                      g_cloudOnlineResidualSet,
                      7u,
                      0u,
                      1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                      &clip1Info,
                      nullptr,
                      nullptr};
      resWrites[8] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                      nullptr,
                      g_cloudOnlineResidualSet,
                      8u,
                      0u,
                      1u,
                      VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                      &resShStorageInfo,
                      nullptr,
                      nullptr};
      resWrites[9] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                      nullptr,
                      g_cloudOnlineResidualSet,
                      9u,
                      0u,
                      1u,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                      &prof2dInfo,
                      nullptr,
                      nullptr};
      vkUpdateDescriptorSets(g_device, 10u, resWrites, 0u, nullptr);

      const std::vector<uint8_t> resCode =
          loadSpv("shaders/cloud_online_residual.comp.spv");
      VkShaderModule resShader = createShaderModule(g_device, resCode);
      VkPushConstantRange resPushRange{VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                                       sizeof(CloudResidualPush)};
      VkPipelineLayoutCreateInfo resPlInfo{
          VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      resPlInfo.setLayoutCount = 1u;
      resPlInfo.pSetLayouts = &g_cloudOnlineResidualSetLayout;
      resPlInfo.pushConstantRangeCount = 1u;
      resPlInfo.pPushConstantRanges = &resPushRange;
      check(vkCreatePipelineLayout(g_device, &resPlInfo, nullptr,
                                   &g_cloudOnlineResidualPipelineLayout),
            "online residual pipeline layout failed");

      VkComputePipelineCreateInfo resCpInfo{
          VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      resCpInfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                         nullptr,
                         0u,
                         VK_SHADER_STAGE_COMPUTE_BIT,
                         resShader,
                         "main",
                         nullptr};
      resCpInfo.layout = g_cloudOnlineResidualPipelineLayout;
      check(vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u,
                                     &resCpInfo, nullptr,
                                     &g_cloudOnlineResidualPipeline),
            "online residual pipeline failed");
      vkDestroyShaderModule(g_device, resShader, nullptr);

      g_cloudOnlineResidualLayoutReady = false;
      g_cloudOnlineResidualNeedsClear.store(true, std::memory_order_relaxed);
      RTLog("[CLOUD ONLINE] 48x24x48 MC Residual EMA pass ready (4096 "
            "voxels/frame x 2 rays)");
    } catch (...) {
      RTLog("[CLOUD ONLINE] residual pass creation failed; continuing with "
            "offline MLP only");
      g_cloudOnlineResidualFailed = true;
    }

    g_cloudMsCacheLayoutReady = false;
    g_cloudMsCacheReady.store(false, std::memory_order_relaxed);
    g_cloudMsCacheNeedsFullRebuild.store(true, std::memory_order_relaxed);
    RTLog("[CLOUD CLIPMAP] 96x48x96 World-Space 2-Cascade Light Field ready "
          "(160m/640m, 0 rotation slide)");
    return true;
  } catch (...) {
    RTLog("[CLOUD NC] 3D Multi-Scattering Cache creation failed");
    g_cloudMsCacheFailed = true;
    return false;
  }
}

void syncCloudMsCacheDescriptor() {
  if (g_cloudMsCacheView == VK_NULL_HANDLE ||
      g_cloudFroxel1View == VK_NULL_HANDLE ||
      g_cloudMsCacheSampler == VK_NULL_HANDLE ||
      g_volumetricCloudRenderSet == VK_NULL_HANDLE) {
    return;
  }
  if (g_cloudMsCacheBoundSet != g_volumetricCloudRenderSet ||
      g_cloudMsCacheBoundGen != g_volumetricCloudSetGeneration) {
    VkDescriptorImageInfo info0{g_cloudMsCacheSampler, g_cloudMsCacheView,
                                VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo info1{g_cloudMsCacheSampler, g_cloudFroxel1View,
                                VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[2]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_volumetricCloudRenderSet,
                 33u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &info0,
                 nullptr,
                 nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_volumetricCloudRenderSet,
                 34u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &info1,
                 nullptr,
                 nullptr};
    vkUpdateDescriptorSets(g_device, 2u, writes, 0u, nullptr);
    g_cloudMsCacheBoundSet = g_volumetricCloudRenderSet;
    g_cloudMsCacheBoundGen = g_volumetricCloudSetGeneration;
  }
}

void recordCloudNcMsCache(VkCommandBuffer cmd) {
  if (cmd == VK_NULL_HANDLE || !createCloudMsCachePass()) {
    return;
  }
  syncCloudMsCacheDescriptor();

  if (g_cloudOnlineResidualImage != VK_NULL_HANDLE) {
    if (!g_cloudOnlineResidualLayoutReady ||
        g_cloudOnlineResidualNeedsClear.exchange(false)) {
      VkImageMemoryBarrier resClearBars[2]{};
      for (uint32_t i = 0u; i < 2u; ++i) {
        resClearBars[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        resClearBars[i].oldLayout = g_cloudOnlineResidualLayoutReady
                                        ? VK_IMAGE_LAYOUT_GENERAL
                                        : VK_IMAGE_LAYOUT_UNDEFINED;
        resClearBars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        resClearBars[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        resClearBars[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        resClearBars[i].image = (i == 0u) ? g_cloudOnlineResidualImage
                                          : g_cloudOnlineResidualShImage;
        resClearBars[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u,
                                            0u, 1u};
        resClearBars[i].srcAccessMask =
            g_cloudOnlineResidualLayoutReady ? VK_ACCESS_SHADER_READ_BIT : 0u;
        resClearBars[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      }
      vkCmdPipelineBarrier(cmd,
                           g_cloudOnlineResidualLayoutReady
                               ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                               : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                           nullptr, 2u, resClearBars);

      const VkClearColorValue zeroColor{{0.0f, 0.0f, 0.0f, 0.0f}};
      vkCmdClearColorImage(cmd, g_cloudOnlineResidualImage,
                           VK_IMAGE_LAYOUT_GENERAL, &zeroColor, 1u,
                           &resClearBars[0].subresourceRange);
      if (g_cloudOnlineResidualShImage != VK_NULL_HANDLE) {
        vkCmdClearColorImage(cmd, g_cloudOnlineResidualShImage,
                             VK_IMAGE_LAYOUT_GENERAL, &zeroColor, 1u,
                             &resClearBars[1].subresourceRange);
      }

      for (uint32_t i = 0u; i < 2u; ++i) {
        resClearBars[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        resClearBars[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        resClearBars[i].dstAccessMask =
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      }
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                           nullptr, 0u, nullptr, 2u, resClearBars);
      g_cloudOnlineResidualLayoutReady = true;
    }

    const bool residualActive = (g_cloudOnlineResidual.load() > 0.001f);
    // 2026-12-11 Perf Round 3 #4: 在线 MC 残差 EMA 每 8 帧步进（配合既有 EMA 无闪烁）。
    const bool runResidualThisFrame =
        residualActive && ((g_perfL10FrameSerial & 7u) == 0u);
    if (runResidualThisFrame && !g_cloudOnlineResidualFailed &&
        g_cloudOnlineResidualPipeline != VK_NULL_HANDLE) {
      VkImageMemoryBarrier resWriteBars[2]{};
      for (uint32_t i = 0u; i < 2u; ++i) {
        resWriteBars[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        resWriteBars[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        resWriteBars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        resWriteBars[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        resWriteBars[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        resWriteBars[i].image = (i == 0u) ? g_cloudOnlineResidualImage
                                          : g_cloudOnlineResidualShImage;
        resWriteBars[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u,
                                            0u, 1u};
        resWriteBars[i].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        resWriteBars[i].dstAccessMask =
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      }
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                           nullptr, 0u, nullptr, 2u, resWriteBars);

      CloudResidualPush resPush{};
      resPush.batchOffset = g_cloudOnlineResidualBatchOffset;
      resPush.totalVoxels = NC_RES_VOXELS_PER_CASCADE;
      resPush.frameSeed =
          static_cast<uint32_t>(g_perfL10FrameSerial * 1664525u + 1013904223u);
      resPush.pad0 = g_cloudMsCacheLayoutReady ? 1u : 0u;
      g_cloudOnlineResidualBatchOffset =
          (g_cloudOnlineResidualBatchOffset + 2048u) %
          NC_RES_VOXELS_PER_CASCADE;

      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                        g_cloudOnlineResidualPipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                              g_cloudOnlineResidualPipelineLayout, 0u, 1u,
                              &g_cloudOnlineResidualSet, 0u, nullptr);
      vkCmdPushConstants(cmd, g_cloudOnlineResidualPipelineLayout,
                         VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(resPush),
                         &resPush);
      vkCmdDispatch(cmd, 64u, 1u, 1u);

      for (uint32_t i = 0u; i < 2u; ++i) {
        resWriteBars[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        resWriteBars[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      }
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                           nullptr, 0u, nullptr, 2u, resWriteBars);
    }
  }

  // 2026-12-16 无损消峰：仅首次初始化（!g_cloudMsCacheLayoutReady）单帧全烘 24 片；
  // 运行期气候/参数触发的重烘改按 6 帧 × 4 片平滑刷完（并在最后一片再触发 ReflDome，
  // 避免同一帧把 24 片 MS Cache + 全量 ReflDome 堆在一起打出 rtpipe 3.5~9.86ms 尖峰）。
  static uint32_t s_msCacheFastRefreshRemaining = 0u;
  const bool initFullRebuild = !g_cloudMsCacheLayoutReady;
  const bool requestedRebuild =
      g_cloudMsCacheNeedsFullRebuild.exchange(false, std::memory_order_relaxed);
  if (initFullRebuild) {
    s_msCacheFastRefreshRemaining = 0u;
    g_cloudReflDomeNeedsFullRebuild.store(true, std::memory_order_relaxed);
  } else if (requestedRebuild) {
    s_msCacheFastRefreshRemaining = 24u;
  }
  const bool fullRebuild = initFullRebuild;
  const bool fastRefresh = !fullRebuild && (s_msCacheFastRefreshRemaining > 0u);
  // 2026-12-13 R2-4: 稳态隔帧在奇数帧推进 1/24 切片（与偶数帧 ReflDome / &7==0 Residual 错峰）。
  if (!fullRebuild && !fastRefresh && ((g_perfL10FrameSerial & 1u) == 0u)) {
    return;
  }

  VkImageMemoryBarrier barriers[2]{};
  barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barriers[0].oldLayout = g_cloudMsCacheLayoutReady ? VK_IMAGE_LAYOUT_GENERAL
                                                    : VK_IMAGE_LAYOUT_UNDEFINED;
  barriers[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
  barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barriers[0].image = g_cloudMsCacheImage;
  barriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
  barriers[0].srcAccessMask =
      g_cloudMsCacheLayoutReady ? VK_ACCESS_SHADER_READ_BIT : 0u;
  barriers[0].dstAccessMask =
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  barriers[1] = barriers[0];
  barriers[1].image = g_cloudFroxel1Image;
  vkCmdPipelineBarrier(cmd,
                       g_cloudMsCacheLayoutReady
                           ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                              VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR)
                           : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 2u, barriers);
  static uint32_t s_msCacheSliceIdx = 0u;
  CloudClipmapPush push{};
  if (fullRebuild) {
    push.sliceCountZ = NC_CLIP_XZ;
    push.sliceStartZ = 0u;
  } else if (fastRefresh) {
    constexpr uint32_t kFastSlicesPerFrame = 4u;
    const uint32_t stepSlices =
        std::min(kFastSlicesPerFrame, s_msCacheFastRefreshRemaining);
    const uint32_t unitZ = NC_CLIP_XZ / 24u;
    const uint32_t batchStartIdx = 24u - s_msCacheFastRefreshRemaining;
    push.sliceStartZ = batchStartIdx * unitZ;
    push.sliceCountZ = stepSlices * unitZ;
    s_msCacheFastRefreshRemaining -= stepSlices;
    if (s_msCacheFastRefreshRemaining == 0u) {
      g_cloudReflDomeNeedsFullRebuild.store(true, std::memory_order_relaxed);
    }
  } else {
    push.sliceCountZ = NC_CLIP_XZ / 24u;
    push.sliceStartZ = s_msCacheSliceIdx * push.sliceCountZ;
    s_msCacheSliceIdx = (s_msCacheSliceIdx + 1u) % 24u;
  }
  push.cascadeMask = 3u;
  push.pad0 = (fullRebuild || fastRefresh) ? 1u : 0u;

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    g_cloudMsCachePipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_cloudMsCachePipelineLayout, 0u, 1u,
                          &g_cloudMsCacheSet, 0u, nullptr);
  vkCmdPushConstants(cmd, g_cloudMsCachePipelineLayout,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(push), &push);

  vkCmdDispatch(cmd, NC_CLIP_XZ / 4u, NC_CLIP_Y2 / 4u,
                (push.sliceCountZ + 3u) / 4u);

  for (uint32_t i = 0u; i < 2u; ++i) {
    barriers[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barriers[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  }
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                       0u, 0u, nullptr, 0u, nullptr, 2u, barriers);

  g_cloudMsCacheLayoutReady = true;
  g_cloudMsCacheReady.store(true, std::memory_order_relaxed);
}

// =============================================================================
// Orion V10 2-Tier Dynamic Streaming Cloud Shadow Density Cache (23.0 MiB R8)
//   Tier 1: 512 x 640 x 64 R8_UNORM rolling-Z-slice frustum (20.0 MiB, 0..32.1 km)
//   Tier 2: 256 x 256 x 48 R8_UNORM 360-deg toroidal clipmap (3.0 MiB, +/-36 km)
//   Encoding: log2(1 + 350 * min(rho, 0.032)) / log2(12.2)
// =============================================================================
constexpr uint32_t kCloudV10T1W = 512u;
constexpr uint32_t kCloudV10T1H = 640u;
constexpr uint32_t kCloudV10T1D = 64u;
constexpr uint32_t kCloudV10T2W = 256u;
constexpr uint32_t kCloudV10T2H = 256u;
constexpr uint32_t kCloudV10T2D = 48u;
constexpr float kCloudV10T2SpanM = 72000.0f;
constexpr float kCloudV10T2CellM = kCloudV10T2SpanM / static_cast<float>(kCloudV10T2W); // 281.25 m
constexpr uint32_t kCloudV10SlicesPerFrame = 4u;

struct CloudV10ShadowCacheUbo {
  float basisA0[4]; // xy = fOriginA (m, camAlt), zw = fFwdA
  float basisA1[4]; // xy = fRightA, z = fSplitZ (0..64), w = tier1Ready
  float basisB0[4]; // xy = fOriginB (m, camAlt), zw = fFwdB
  float basisB1[4]; // xy = fRightB, zw = ringCenter (m, camAlt)
  float flags[4];   // x = cacheActive, y = ringReady, z = 64.0f, w = 0.0f
};
static_assert(sizeof(CloudV10ShadowCacheUbo) == 80u, "CloudV10ShadowCacheUbo must be 80 bytes");

struct CloudV10ShadowCachePush {
  float originAndFwd[4];   // xy = bOriginXZ (m), zw = bFwdXZ
  float rightAndParams[4]; // xy = bRightXZ, z = tier1ZStart, w = mode (0=Tier1, 1=Tier2)
  int32_t stripRect[4];    // xy = stripOrigin, zw = stripSize (nx, nz)
  float extra[4];          // x = tier1ZCount, y = tier2ZStart, z = tier2ZCount, w = 0
};
static_assert(sizeof(CloudV10ShadowCachePush) == 64u, "CloudV10ShadowCachePush must be 64 bytes");

constexpr uint32_t kCloudV10MsXZ = 96u;
constexpr uint32_t kCloudV10MsY = 24u;
constexpr uint32_t kCloudV10MsSlicesPerFrame = 16u;

struct CloudV10MsPush {
  uint32_t sliceStartZ;
  uint32_t sliceCountZ;
  uint32_t mode;      // 0 = Pass A (feature extraction), 1 = Pass B (26-neighbor MLP inference)
  uint32_t resetFlag; // 1 = reset (skip EMA), 0 = rolling update
};
static_assert(sizeof(CloudV10MsPush) == 16u, "CloudV10MsPush must be 16 bytes");

VkImage g_cloudV10T1Image = VK_NULL_HANDLE;
VkDeviceMemory g_cloudV10T1Memory = VK_NULL_HANDLE;
VkImageView g_cloudV10T1View = VK_NULL_HANDLE;
VkSampler g_cloudV10T1Sampler = VK_NULL_HANDLE;
VkImage g_cloudV10T2Image = VK_NULL_HANDLE;
VkDeviceMemory g_cloudV10T2Memory = VK_NULL_HANDLE;
VkImageView g_cloudV10T2View = VK_NULL_HANDLE;
VkSampler g_cloudV10T2Sampler = VK_NULL_HANDLE;
VkBuffer g_cloudV10UboBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_cloudV10UboMemory = VK_NULL_HANDLE;
void *g_cloudV10UboMapped = nullptr;

// V10 2-Stage Neural Multiple-Scattering Grid (2.53 MiB VRAM + 23.1 KiB SSBO weights)
VkImage g_cloudV10MsFeatImage = VK_NULL_HANDLE;
VkDeviceMemory g_cloudV10MsFeatMemory = VK_NULL_HANDLE;
VkImageView g_cloudV10MsFeatView = VK_NULL_HANDLE;
VkSampler g_cloudV10MsFeatSampler = VK_NULL_HANDLE;
// Local lightning volume. Bake both channels once for an anchored event.
struct StormField16 {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkSampler sampler = VK_NULL_HANDLE;
};
StormField16 stormDirect16, stormScatter16;
float stormBakedSeed16 = -1.f;
bool stormReady16 = false;
VkImage g_cloudV10MsOutImage = VK_NULL_HANDLE;
VkDeviceMemory g_cloudV10MsOutMemory = VK_NULL_HANDLE;
VkImageView g_cloudV10MsOutView = VK_NULL_HANDLE;
VkSampler g_cloudV10MsOutSampler = VK_NULL_HANDLE;

VkDescriptorSetLayout g_cloudV10MsSetLayout = VK_NULL_HANDLE;
VkDescriptorPool g_cloudV10MsPool = VK_NULL_HANDLE;
VkDescriptorSet g_cloudV10MsSet = VK_NULL_HANDLE;
VkPipelineLayout g_cloudV10MsPipelineLayout = VK_NULL_HANDLE;
VkPipeline g_cloudV10MsPipeline = VK_NULL_HANDLE;

bool g_cloudV10MsFailed = false;
bool g_cloudV10MsLayoutReady = false;
bool g_cloudV10MsNeedsReset = true;
bool g_cloudV10MsPassDescriptorsDirty = true;
bool g_cloudV10MsReady = false;
bool g_cloudV10MsWasInWindow = false;
uint32_t g_cloudV10MsSliceZ = 0u;
float g_cloudV10MsLastKind = -1.0f;
float g_cloudMsPrevElevation = 0.0f;
float g_cloudMsPrevPhase = 0.0f;

VkDescriptorSetLayout g_cloudV10SetLayout = VK_NULL_HANDLE;
VkDescriptorPool g_cloudV10Pool = VK_NULL_HANDLE;
VkDescriptorSet g_cloudV10Set = VK_NULL_HANDLE;
VkPipelineLayout g_cloudV10PipelineLayout = VK_NULL_HANDLE;
VkPipeline g_cloudV10Pipeline = VK_NULL_HANDLE;

bool g_cloudV10Failed = false;
bool g_cloudV10ImagesInitialized = false;
bool g_cloudV10LayoutReady = false;
bool g_cloudV10NeedsReset = true;
bool g_cloudV10PassDescriptorsDirty = true;
VkDescriptorSet g_cloudV10BoundRenderSet = VK_NULL_HANDLE;
uint64_t g_cloudV10BoundRenderGen = 0u;

// Streaming state (wind-co-moving camAlt space, meters: worldOrigin = origin + windOffsetXZ(timeSec))
float g_cloudV10OriginAX = 0.0f, g_cloudV10OriginAZ = 0.0f, g_cloudV10YawA = 0.0f;
float g_cloudV10OriginBX = 0.0f, g_cloudV10OriginBZ = 0.0f, g_cloudV10YawB = 0.0f;
uint32_t g_cloudV10SplitZ = kCloudV10T1D;
bool g_cloudV10Refreshing = false;
bool g_cloudV10Tier1Ready = false;
bool g_cloudV10RingReady = false;
int32_t g_cloudV10RingOriginX = 0, g_cloudV10RingOriginZ = 0;
uint32_t g_cloudV10Tier1BgZ = 0u;
uint32_t g_cloudV10Tier2BgZ = 0u;
float g_cloudV10LastCamAltX = 0.0f, g_cloudV10LastCamAltZ = 0.0f, g_cloudV10LastYaw = 0.0f;
float g_cloudV10LastAnchorX = 0.0f, g_cloudV10LastAnchorZ = 0.0f;
float g_cloudV10LastBakeTime = -1000.0f;
float g_cloudV10LastFrameTime = -1000.0f;
float g_cloudV10LastWindDirX = 0.86207f, g_cloudV10LastWindDirZ = 0.50700f, g_cloudV10LastWindSpeed = 12.0f;
bool g_cloudV10HasPrevPose = false;

inline void computeCloudV10WindOffsetXZ(const CameraUBO &cam, float timeSec,
                                        float &outWindX, float &outWindZ,
                                        float &outDirX, float &outDirZ, float &outSpeed) {
  float wDirX = 0.86207f, wDirZ = 0.50700f, wStr = 1.0f;
  if (cam.windParams[3] >= 0.5f) {
    const float rad = cam.windParams[0] * 0.017453292519943295f;
    wDirX = std::cos(rad);
    wDirZ = std::sin(rad);
    wStr = std::clamp(cam.windParams[1], 0.0f, 2.0f);
  }
  const float driftMul = std::clamp(cam.cloudShape2Params[3], 0.0f, 3.0f);
  const float speed = 12.0f * driftMul * wStr;
  outDirX = wDirX;
  outDirZ = wDirZ;
  outSpeed = speed;
  outWindX = wDirX * (speed * timeSec);
  outWindZ = wDirZ * (speed * timeSec);
}

inline float cloudV10AngleDiff(float a, float b) {
  constexpr float kPi = 3.14159265358979323846f;
  constexpr float kTwoPi = 6.28318530717958647692f;
  float d = std::fmod(a - b + kPi, kTwoPi);
  if (d < 0.0f) d += kTwoPi;
  return d - kPi;
}

void writeCloudV10Ubo(bool active, bool msReady = false, float windX = 0.0f, float windZ = 0.0f) {
  if (!g_cloudV10UboMapped) return;
  CloudV10ShadowCacheUbo u{};
  const float fwdAX = std::sin(g_cloudV10YawA), fwdAZ = std::cos(g_cloudV10YawA);
  const float rgtAX = std::cos(g_cloudV10YawA), rgtAZ = -std::sin(g_cloudV10YawA);
  const float fwdBX = std::sin(g_cloudV10YawB), fwdBZ = std::cos(g_cloudV10YawB);
  const float rgtBX = std::cos(g_cloudV10YawB), rgtBZ = -std::sin(g_cloudV10YawB);
  u.basisA0[0] = g_cloudV10OriginAX + windX; u.basisA0[1] = g_cloudV10OriginAZ + windZ;
  u.basisA0[2] = fwdAX;                      u.basisA0[3] = fwdAZ;
  u.basisA1[0] = rgtAX;                      u.basisA1[1] = rgtAZ;
  u.basisA1[2] = static_cast<float>(g_cloudV10SplitZ);
  u.basisA1[3] = (active && g_cloudV10Tier1Ready) ? 1.0f : 0.0f;
  u.basisB0[0] = g_cloudV10OriginBX + windX; u.basisB0[1] = g_cloudV10OriginBZ + windZ;
  u.basisB0[2] = fwdBX;                      u.basisB0[3] = fwdBZ;
  u.basisB1[0] = rgtBX;                      u.basisB1[1] = rgtBZ;
  u.basisB1[2] = (static_cast<float>(g_cloudV10RingOriginX) + 0.5f * static_cast<float>(kCloudV10T2W)) * kCloudV10T2CellM;
  u.basisB1[3] = (static_cast<float>(g_cloudV10RingOriginZ) + 0.5f * static_cast<float>(kCloudV10T2H)) * kCloudV10T2CellM;
  u.flags[0] = active ? 1.0f : 0.0f;
  u.flags[1] = (active && g_cloudV10RingReady) ? 1.0f : 0.0f;
  u.flags[2] = static_cast<float>(kCloudV10T1D);
  // Bit 0 solar field, bit 1 local lightning field.
  u.flags[3] = active ? ((msReady ? 1.f : 0.f) + (stormReady16 ? 2.f : 0.f)) : 0.f;
  std::memcpy(g_cloudV10UboMapped, &u, sizeof(u));
}

bool ensureCloudV10ShadowCacheImages() {
  if (g_cloudV10ImagesInitialized) return true;
  if (g_cloudV10Failed || g_device == VK_NULL_HANDLE || g_physicalDevice == VK_NULL_HANDLE) {
    return false;
  }
  try {
    auto createR8Volume = [](uint32_t w, uint32_t h, uint32_t d, bool repeatXY,
                             VkImage &img, VkDeviceMemory &mem, VkImageView &view, VkSampler &samp) {
      VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ii.imageType = VK_IMAGE_TYPE_3D;
      ii.format = VK_FORMAT_R8_UNORM;
      ii.extent = {w, h, d};
      ii.mipLevels = 1u;
      ii.arrayLayers = 1u;
      ii.samples = VK_SAMPLE_COUNT_1_BIT;
      ii.tiling = VK_IMAGE_TILING_OPTIMAL;
      ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
      ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      check(vkCreateImage(g_device, &ii, nullptr, &img), "v10 cloud shadow 3D image failed");

      VkMemoryRequirements req{};
      vkGetImageMemoryRequirements(g_device, img, &req);
      VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      ai.allocationSize = req.size;
      ai.memoryTypeIndex = findMemoryType(g_physicalDevice, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      check(vkAllocateMemory(g_device, &ai, nullptr, &mem), "v10 cloud shadow 3D alloc failed");
      check(vkBindImageMemory(g_device, img, mem, 0u), "v10 cloud shadow 3D bind failed");

      VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vi.image = img;
      vi.viewType = VK_IMAGE_VIEW_TYPE_3D;
      vi.format = VK_FORMAT_R8_UNORM;
      vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      check(vkCreateImageView(g_device, &vi, nullptr, &view), "v10 cloud shadow 3D view failed");

      VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      si.magFilter = VK_FILTER_LINEAR;
      si.minFilter = VK_FILTER_LINEAR;
      si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
      si.addressModeU = repeatXY ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      si.addressModeV = repeatXY ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      si.maxLod = 0.0f;
      check(vkCreateSampler(g_device, &si, nullptr, &samp), "v10 cloud shadow 3D sampler failed");
    };

    createR8Volume(kCloudV10T1W, kCloudV10T1H, kCloudV10T1D, false,
                   g_cloudV10T1Image, g_cloudV10T1Memory, g_cloudV10T1View, g_cloudV10T1Sampler);
    createR8Volume(kCloudV10T2W, kCloudV10T2H, kCloudV10T2D, true,
                   g_cloudV10T2Image, g_cloudV10T2Memory, g_cloudV10T2View, g_cloudV10T2Sampler);

    auto create3DVolume = [](uint32_t w, uint32_t h, uint32_t d, VkFormat fmt,
                             VkFilter filter, bool repeatXZ,
                             VkImage &img, VkDeviceMemory &mem, VkImageView &view, VkSampler &samp) {
      VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ii.imageType = VK_IMAGE_TYPE_3D;
      ii.format = fmt;
      ii.extent = {w, h, d};
      ii.mipLevels = 1u;
      ii.arrayLayers = 1u;
      ii.samples = VK_SAMPLE_COUNT_1_BIT;
      ii.tiling = VK_IMAGE_TILING_OPTIMAL;
      ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
      ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      check(vkCreateImage(g_device, &ii, nullptr, &img), "v10 cloud neural ms 3D image failed");

      VkMemoryRequirements req{};
      vkGetImageMemoryRequirements(g_device, img, &req);
      VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      ai.allocationSize = req.size;
      ai.memoryTypeIndex = findMemoryType(g_physicalDevice, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      check(vkAllocateMemory(g_device, &ai, nullptr, &mem), "v10 cloud neural ms 3D alloc failed");
      check(vkBindImageMemory(g_device, img, mem, 0u), "v10 cloud neural ms 3D bind failed");

      VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vi.image = img;
      vi.viewType = VK_IMAGE_VIEW_TYPE_3D;
      vi.format = fmt;
      vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      check(vkCreateImageView(g_device, &vi, nullptr, &view), "v10 cloud neural ms 3D view failed");

      VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      si.magFilter = filter;
      si.minFilter = filter;
      si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
      si.addressModeU = repeatXZ ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      si.addressModeW = repeatXZ ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      si.maxLod = 0.0f;
      check(vkCreateSampler(g_device, &si, nullptr, &samp), "v10 cloud neural ms 3D sampler failed");
    };
    create3DVolume(kCloudV10MsXZ, kCloudV10MsY, kCloudV10MsXZ, VK_FORMAT_R16G16B16A16_SFLOAT,
                   VK_FILTER_NEAREST, false,
                   g_cloudV10MsFeatImage, g_cloudV10MsFeatMemory, g_cloudV10MsFeatView, g_cloudV10MsFeatSampler);
    create3DVolume(kCloudV10MsXZ, kCloudV10MsY, kCloudV10MsXZ, VK_FORMAT_R16G16_SFLOAT,
                   VK_FILTER_LINEAR, true,
                   g_cloudV10MsOutImage, g_cloudV10MsOutMemory, g_cloudV10MsOutView, g_cloudV10MsOutSampler);
    for (auto *field : {&stormDirect16, &stormScatter16}) {
      create3DVolume(48, 32, 48, VK_FORMAT_R16G16_SFLOAT, VK_FILTER_LINEAR, false,
                     field->image, field->memory, field->view, field->sampler);
    }

    createBuffer(g_device, g_physicalDevice, sizeof(CloudV10ShadowCacheUbo),
                 VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                 g_cloudV10UboBuffer, g_cloudV10UboMemory);
    check(vkMapMemory(g_device, g_cloudV10UboMemory, 0u, sizeof(CloudV10ShadowCacheUbo), 0u, &g_cloudV10UboMapped),
          "v10 cloud shadow ubo map failed");
    writeCloudV10Ubo(false, false);

    g_cloudV10ImagesInitialized = true;
    g_cloudV10LayoutReady = false;
    g_cloudV10NeedsReset = true;
    g_cloudV10MsLayoutReady = false;
    g_cloudV10MsNeedsReset = true;
    g_cloudV10MsReady = false;
    RTLog("[CLOUD V10] Shadow Cache (23.0 MiB R8) + Neural MS Grid (2.53 MiB grid + 0.5625 MiB local flash) allocated");
    return true;
  } catch (const std::exception &e) {
    RTLog(std::string("[CLOUD V10 SHADOW] image init failed: ") + e.what());
    g_cloudV10Failed = true;
    return false;
  }
}

VkBuffer g_stormAnchors = VK_NULL_HANDLE;
VkDeviceMemory g_stormAnchorMemory = VK_NULL_HANDLE;
float g_stormAnchorSeed = -1.f;
void updateCloudV10PassDescriptors() {
  if (g_cloudV10Set == VK_NULL_HANDLE || g_cameraUboBuffer == VK_NULL_HANDLE ||
      g_cloudV4AtlasView == VK_NULL_HANDLE || g_cloudV10T1View == VK_NULL_HANDLE ||
      g_cloudV10T2View == VK_NULL_HANDLE) {
    return;
  }
  const bool useDynamic = (g_dynamicSkyCloudMode.load() == 1) && ensureCloudDynamicResources();
  VkDescriptorBufferInfo camInfo{g_cameraUboBuffer, 0u, sizeof(CameraUBO)};
  VkDescriptorImageInfo mapInfo{g_cloudV4AtlasSampler, g_cloudV4AtlasView, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo baseInfo{
      (useDynamic && g_cloudDynamicFormationView != VK_NULL_HANDLE) ? g_cloudDynamicFormationSampler : g_cloudV4BaseSampler,
      (useDynamic && g_cloudDynamicFormationView != VK_NULL_HANDLE) ? g_cloudDynamicFormationView : g_cloudV4BaseView,
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkDescriptorImageInfo detailInfo{
      (useDynamic && g_cloudDynamicCellsView != VK_NULL_HANDLE) ? g_cloudDynamicCellsSampler : g_cloudV4WorleySampler,
      (useDynamic && g_cloudDynamicCellsView != VK_NULL_HANDLE) ? g_cloudDynamicCellsView : g_cloudV4WorleyView,
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkDescriptorImageInfo profInfo{
      (useDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE) ? g_cloudDynamicProfile2dSampler : g_cloudV4AtlasSampler,
      (useDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE) ? g_cloudDynamicProfile2dView : g_cloudV4AtlasView,
      (useDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE) ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo t1OutInfo{VK_NULL_HANDLE, g_cloudV10T1View, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo t2OutInfo{VK_NULL_HANDLE, g_cloudV10T2View, VK_IMAGE_LAYOUT_GENERAL};

  VkWriteDescriptorSet writes[8]{};
  writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10Set, 0u, 0u, 1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &camInfo, nullptr};
  writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10Set, 1u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &mapInfo, nullptr, nullptr};
  writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10Set, 2u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &baseInfo, nullptr, nullptr};
  writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10Set, 3u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &detailInfo, nullptr, nullptr};
  writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10Set, 4u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &profInfo, nullptr, nullptr};
  writes[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10Set, 5u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &t1OutInfo, nullptr, nullptr};
  writes[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10Set, 6u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &t2OutInfo, nullptr, nullptr};
  VkDescriptorBufferInfo anchorInfo{g_stormAnchors,0u,32u};
  writes[7] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10Set, 7u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &anchorInfo, nullptr};
  vkUpdateDescriptorSets(g_device, 8u, writes, 0u, nullptr);
  g_cloudV10PassDescriptorsDirty = false;
}

bool cloudMsYunjingActive(const CameraUBO &cam) {
  return cam.skyModelParams[0] > .5f && cam.ueCloudB[3] <= -300.f &&
         cam.ueCloudA[0] >= 1.f && cam.ueCloudA[0] <= 6.f;
}

bool ensureCloudV10MsPass();

bool ensureCloudV10ShadowCachePass() {
  if (g_cloudV10Pipeline != VK_NULL_HANDLE) return true;
  if (g_cloudV10Failed || !ensureCloudV10ShadowCacheImages()) return false;
  if (g_cameraUboBuffer == VK_NULL_HANDLE || g_cloudV4AtlasView == VK_NULL_HANDLE ||
      g_cloudV4BaseView == VK_NULL_HANDLE || g_cloudV4WorleyView == VK_NULL_HANDLE) {
    return false;
  }
  try {
    createBuffer(g_device, g_physicalDevice, 32u,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_stormAnchors, g_stormAnchorMemory);
    VkDescriptorSetLayoutBinding bindings[8]{};
    bindings[7] = {7u,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1u,VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
    bindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[1] = {1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[2] = {2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[3] = {3u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[4] = {4u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[5] = {5u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[6] = {6u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl.bindingCount = 8u;
    dsl.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(g_device, &dsl, nullptr, &g_cloudV10SetLayout), "v10 shadow dsl failed");

    VkDescriptorPoolSize poolSizes[4] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4u},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2u}};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = 1u;
    pi.poolSizeCount = 4u;
    pi.pPoolSizes = poolSizes;
    check(vkCreateDescriptorPool(g_device, &pi, nullptr, &g_cloudV10Pool), "v10 shadow pool failed");

    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g_cloudV10Pool;
    ai.descriptorSetCount = 1u;
    ai.pSetLayouts = &g_cloudV10SetLayout;
    check(vkAllocateDescriptorSets(g_device, &ai, &g_cloudV10Set), "v10 shadow set failed");
    updateCloudV10PassDescriptors();

    const std::vector<uint8_t> code = loadSpv("shaders/cloud_shadow_cache.comp.spv");
    VkShaderModule mod = createShaderModule(g_device, code);
    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(CloudV10ShadowCachePush)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1u;
    pli.pSetLayouts = &g_cloudV10SetLayout;
    pli.pushConstantRangeCount = 1u;
    pli.pPushConstantRanges = &pcr;
    check(vkCreatePipelineLayout(g_device, &pli, nullptr, &g_cloudV10PipelineLayout), "v10 shadow pl failed");

    VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0u,
                 VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
    cpi.layout = g_cloudV10PipelineLayout;
    check(vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u, &cpi, nullptr, &g_cloudV10Pipeline),
          "v10 shadow pipeline failed");
    vkDestroyShaderModule(g_device, mod, nullptr);
    RTLog("[CLOUD V10 SHADOW] cloud_shadow_cache.comp pipeline ready");
    // Compile with the first dynamic cloud cache, before the sun crosses
    // the twilight threshold. Dispatch and grid updates stay time-gated.
    // MS is optional: a failed warmup must not disable the shadow cache.
    if (cloudMsYunjingActive(g_cameraUboHost) && ensureCloudV10MsPass()) {
      RTLog("[CLOUD V12] twilight MS prewarmed with shadow cache");
    }
    return true;
  } catch (const std::exception &e) {
    RTLog(std::string("[CLOUD V10 SHADOW] pass init failed (fallback to analytic): ") + e.what());
    g_cloudV10Failed = true;
    return false;
  }
}

void dispatchCloudV10Tier2Strip(VkCommandBuffer cmd, int32_t ox, int32_t oz,
                                int32_t nx, int32_t nz, uint32_t zStart, uint32_t zCount) {
  if (nx <= 0 || nz <= 0 || zCount == 0u) return;
  CloudV10ShadowCachePush pc{};
  pc.rightAndParams[3] = 1.0f; // Mode 1 = Tier-2 toroidal strip
  pc.stripRect[0] = ox;
  pc.stripRect[1] = oz;
  pc.stripRect[2] = nx;
  pc.stripRect[3] = nz;
  pc.extra[1] = static_cast<float>(zStart);
  pc.extra[2] = static_cast<float>(zCount);
  vkCmdPushConstants(cmd, g_cloudV10PipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), &pc);
  vkCmdDispatch(cmd, static_cast<uint32_t>((nx + 7) / 8), static_cast<uint32_t>((nz + 7) / 8), zCount);
}

void updateCloudV10MsPassDescriptors() {
  if (g_cloudV10MsSet == VK_NULL_HANDLE || g_cameraUboBuffer == VK_NULL_HANDLE ||
      g_cloudV4AtlasView == VK_NULL_HANDLE || g_cloudV10T1View == VK_NULL_HANDLE ||
      g_cloudV10T2View == VK_NULL_HANDLE || g_cloudV10UboBuffer == VK_NULL_HANDLE ||
      g_cloudV10MsFeatView == VK_NULL_HANDLE ||
      g_cloudV10MsOutView == VK_NULL_HANDLE) {
    return;
  }
  const bool useDynamic = (g_dynamicSkyCloudMode.load() == 1) && ensureCloudDynamicResources();
  VkDescriptorBufferInfo camInfo{g_cameraUboBuffer, 0u, sizeof(CameraUBO)};
  VkDescriptorImageInfo mapInfo{g_cloudV4AtlasSampler, g_cloudV4AtlasView, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo baseInfo{
      (useDynamic && g_cloudDynamicFormationView != VK_NULL_HANDLE) ? g_cloudDynamicFormationSampler : g_cloudV4BaseSampler,
      (useDynamic && g_cloudDynamicFormationView != VK_NULL_HANDLE) ? g_cloudDynamicFormationView : g_cloudV4BaseView,
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkDescriptorImageInfo detailInfo{
      (useDynamic && g_cloudDynamicCellsView != VK_NULL_HANDLE) ? g_cloudDynamicCellsSampler : g_cloudV4WorleySampler,
      (useDynamic && g_cloudDynamicCellsView != VK_NULL_HANDLE) ? g_cloudDynamicCellsView : g_cloudV4WorleyView,
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkDescriptorImageInfo profInfo{
      (useDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE) ? g_cloudDynamicProfile2dSampler : g_cloudV4AtlasSampler,
      (useDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE) ? g_cloudDynamicProfile2dView : g_cloudV4AtlasView,
      (useDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE) ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo t1Info{g_cloudV10T1Sampler, g_cloudV10T1View, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo t2Info{g_cloudV10T2Sampler, g_cloudV10T2View, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorBufferInfo shadowUboInfo{g_cloudV10UboBuffer, 0u, sizeof(CloudV10ShadowCacheUbo)};
  VkDescriptorImageInfo featImgInfo{VK_NULL_HANDLE, g_cloudV10MsFeatView, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo featTexInfo{g_cloudV10MsFeatSampler, g_cloudV10MsFeatView, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo outImgInfo{VK_NULL_HANDLE, g_cloudV10MsOutView, VK_IMAGE_LAYOUT_GENERAL};

  VkWriteDescriptorSet writes[14]{};
  writes[0]  = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10MsSet,  0u, 0u, 1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &camInfo, nullptr};
  writes[1]  = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10MsSet,  1u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &mapInfo, nullptr, nullptr};
  writes[2]  = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10MsSet,  2u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &baseInfo, nullptr, nullptr};
  writes[3]  = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10MsSet,  3u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &detailInfo, nullptr, nullptr};
  writes[4]  = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10MsSet,  4u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &profInfo, nullptr, nullptr};
  writes[5]  = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10MsSet,  5u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &t1Info, nullptr, nullptr};
  writes[6]  = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10MsSet,  6u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &t2Info, nullptr, nullptr};
  writes[7]  = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10MsSet,  7u, 0u, 1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &shadowUboInfo, nullptr};
  writes[9]  = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10MsSet,  9u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &featImgInfo, nullptr, nullptr};
  writes[10] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10MsSet, 10u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &featTexInfo, nullptr, nullptr};
  writes[11] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10MsSet, 11u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &outImgInfo, nullptr, nullptr};
  VkDescriptorImageInfo direct{VK_NULL_HANDLE, stormDirect16.view, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo sample{stormDirect16.sampler, stormDirect16.view, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo scatter{VK_NULL_HANDLE, stormScatter16.view, VK_IMAGE_LAYOUT_GENERAL};
  writes[12] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10MsSet, 12u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &direct, nullptr, nullptr};
  writes[13] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10MsSet, 13u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sample, nullptr, nullptr};
  writes[8] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_cloudV10MsSet, 8u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &scatter, nullptr, nullptr};
  vkUpdateDescriptorSets(g_device, 14u, writes, 0u, nullptr);
  g_cloudV10MsPassDescriptorsDirty = false;
}

bool ensureCloudV10MsPass() {
  if (g_cloudV10MsPipeline != VK_NULL_HANDLE) return true;
  if (g_cloudV10MsFailed || !ensureCloudV10ShadowCacheImages()) return false;
  if (g_cameraUboBuffer == VK_NULL_HANDLE || g_cloudV4AtlasView == VK_NULL_HANDLE ||
      g_cloudV4BaseView == VK_NULL_HANDLE || g_cloudV4WorleyView == VK_NULL_HANDLE ||
      stormScatter16.view == VK_NULL_HANDLE) {
    return false;
  }
  try {
    VkDescriptorSetLayoutBinding bindings[14]{};
    bindings[0]  = { 0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[1]  = { 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[2]  = { 2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[3]  = { 3u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[4]  = { 4u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[5]  = { 5u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[6]  = { 6u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[7]  = { 7u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[9]  = { 9u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[10] = {10u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[11] = {11u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    bindings[12] = bindings[11]; bindings[12].binding = 12u;
    bindings[13] = bindings[10]; bindings[13].binding = 13u;
    bindings[8] = bindings[11]; bindings[8].binding = 8u;
    dsl.bindingCount = 14u;
    dsl.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(g_device, &dsl, nullptr, &g_cloudV10MsSetLayout), "v10 ms dsl failed");

    VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2u},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8u},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4u}};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = 1u;
    pi.poolSizeCount = 3u;
    pi.pPoolSizes = poolSizes;
    check(vkCreateDescriptorPool(g_device, &pi, nullptr, &g_cloudV10MsPool), "v10 ms pool failed");

    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g_cloudV10MsPool;
    ai.descriptorSetCount = 1u;
    ai.pSetLayouts = &g_cloudV10MsSetLayout;
    check(vkAllocateDescriptorSets(g_device, &ai, &g_cloudV10MsSet), "v10 ms set failed");
    updateCloudV10MsPassDescriptors();

    const std::vector<uint8_t> code = loadSpv("shaders/cloud_v10_ms_net.comp.spv");
    VkShaderModule mod = createShaderModule(g_device, code);
    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(CloudV10MsPush)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1u;
    pli.pSetLayouts = &g_cloudV10MsSetLayout;
    pli.pushConstantRangeCount = 1u;
    pli.pPushConstantRanges = &pcr;
    check(vkCreatePipelineLayout(g_device, &pli, nullptr, &g_cloudV10MsPipelineLayout), "v10 ms pl failed");

    VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0u,
                 VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
    cpi.layout = g_cloudV10MsPipelineLayout;
    check(vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u, &cpi, nullptr, &g_cloudV10MsPipeline),
          "v10 ms pipeline failed");
    vkDestroyShaderModule(g_device, mod, nullptr);
    RTLog("[CLOUD V10 MS] cloud_v10_ms_net.comp pipeline ready (rolling solar/city + dual flash)");
    return true;
  } catch (const std::exception &e) {
    RTLog(std::string("[CLOUD V10 MS] pass init failed (fallback to legacy MS): ") + e.what());
    g_cloudV10MsFailed = true;
    return false;
  }
}

void invalidateCloudV10ShadowCacheForDynamicSwap() {
  g_cloudV10PassDescriptorsDirty = true;
  g_cloudV10NeedsReset = true;
  g_cloudV10MsPassDescriptorsDirty = true;
  g_cloudV10MsNeedsReset = true;
}

void markCloudV10ShadowCacheDirty() {
  g_cloudV10NeedsReset = true;
  g_cloudV10MsNeedsReset = true;
}
} // namespace

void syncCloudV10ShadowCacheRenderDescriptors() {
  if (g_volumetricCloudRenderSet == VK_NULL_HANDLE) return;
  if (!ensureCloudV10ShadowCacheImages()) return;
  if (g_cloudV10BoundRenderSet == g_volumetricCloudRenderSet &&
      g_cloudV10BoundRenderGen == g_volumetricCloudSetGeneration) {
    return;
  }
  VkDescriptorImageInfo t1Info{g_cloudV10T1Sampler, g_cloudV10T1View, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo t2Info{g_cloudV10T2Sampler, g_cloudV10T2View, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorBufferInfo uboInfo{g_cloudV10UboBuffer, 0u, sizeof(CloudV10ShadowCacheUbo)};
  VkDescriptorImageInfo msOutInfo{g_cloudV10MsOutSampler, g_cloudV10MsOutView, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo scatter{stormScatter16.sampler,stormScatter16.view,VK_IMAGE_LAYOUT_GENERAL};
  VkWriteDescriptorSet writes[6]{};
  writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_volumetricCloudRenderSet, 43u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &t1Info, nullptr, nullptr};
  writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_volumetricCloudRenderSet, 44u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &t2Info, nullptr, nullptr};
  writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_volumetricCloudRenderSet, 45u, 0u, 1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &uboInfo, nullptr};
  writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_volumetricCloudRenderSet, 46u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &msOutInfo, nullptr, nullptr};
  writes[4] = writes[3]; writes[4].dstBinding = 47u; writes[4].pImageInfo = &scatter;
  // Sample G with the output sampler (linear, repeat XZ, clamp Y).
  VkDescriptorImageInfo extinction{g_cloudV10MsOutSampler, g_cloudV10MsFeatView, VK_IMAGE_LAYOUT_GENERAL};
  writes[5] = writes[3]; writes[5].dstBinding = 50u; writes[5].pImageInfo = &extinction;
  vkUpdateDescriptorSets(g_device, 6u, writes, 0u, nullptr);
  g_cloudV10BoundRenderSet = g_volumetricCloudRenderSet;
  g_cloudV10BoundRenderGen = g_volumetricCloudSetGeneration;
}

void hotReloadCloudV10ShadowCachePipeline() {
  if (g_device == VK_NULL_HANDLE) return;
  if (g_cloudV10PipelineLayout != VK_NULL_HANDLE) {
    try {
      const std::vector<uint8_t> code = loadSpv("shaders/cloud_shadow_cache.comp.spv");
      VkShaderModule mod = createShaderModule(g_device, code);
      VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0u,
                   VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
      cpi.layout = g_cloudV10PipelineLayout;
      VkPipeline fresh = VK_NULL_HANDLE;
      const VkResult res = vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u, &cpi, nullptr, &fresh);
      vkDestroyShaderModule(g_device, mod, nullptr);
      if (res == VK_SUCCESS && fresh != VK_NULL_HANDLE) {
        if (g_cloudV10Pipeline != VK_NULL_HANDLE) vkDestroyPipeline(g_device, g_cloudV10Pipeline, nullptr);
        g_cloudV10Pipeline = fresh;
        g_cloudV10NeedsReset = true;
        RTLog("[CLOUD HOT] reloaded v10-shadow-cache");
      }
    } catch (const std::exception &e) {
      RTLog(std::string("[CLOUD HOT] v10-shadow-cache reload failed: ") + e.what());
    }
  }
  if (g_cloudV10MsPipelineLayout != VK_NULL_HANDLE) {
    try {
      const std::vector<uint8_t> code = loadSpv("shaders/cloud_v10_ms_net.comp.spv");
      VkShaderModule mod = createShaderModule(g_device, code);
      VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0u,
                   VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
      cpi.layout = g_cloudV10MsPipelineLayout;
      VkPipeline fresh = VK_NULL_HANDLE;
      const VkResult res = vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u, &cpi, nullptr, &fresh);
      vkDestroyShaderModule(g_device, mod, nullptr);
      if (res == VK_SUCCESS && fresh != VK_NULL_HANDLE) {
        if (g_cloudV10MsPipeline != VK_NULL_HANDLE) vkDestroyPipeline(g_device, g_cloudV10MsPipeline, nullptr);
        g_cloudV10MsPipeline = fresh;
        g_cloudV10MsNeedsReset = true;
        RTLog("[CLOUD HOT] reloaded v10-neural-ms");
      }
    } catch (const std::exception &e) {
      RTLog(std::string("[CLOUD HOT] v10-neural-ms reload failed: ") + e.what());
    }
  }
}

namespace {

// Cache only positions. The frame upload still supplies the live pulse and
// leader fraction. Keep GPU results on-device and never wait for a readback.
void locateStormAnchors(VkCommandBuffer cmd,const CameraUBO &cam){
  if(cam.storm[0][3]<=0.f){g_stormAnchorSeed=-1.f;return;}
  if(g_stormAnchorSeed!=cam.storm[1][3]){
    VkMemoryBarrier reuse{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    reuse.srcAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    reuse.dstAccessMask=VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0,1,&reuse,0,nullptr,0,nullptr);
    CloudV10ShadowCachePush pc{};
    pc.rightAndParams[3]=2.f;
    vkCmdPushConstants(cmd,g_cloudV10PipelineLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(pc),&pc);
    vkCmdDispatch(cmd,1,1,1);
    g_stormAnchorSeed=cam.storm[1][3];
  }
  VkBufferMemoryBarrier before[2]{};
  for(auto &bar:before){
    bar.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bar.srcQueueFamilyIndex=bar.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    bar.size=32;
  }
  before[0].buffer=g_stormAnchors;
  before[0].srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;
  before[0].dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
  before[1].buffer=g_cameraUboBuffer;
  before[1].offset=offsetof(CameraUBO,storm);
  before[1].srcAccessMask=VK_ACCESS_UNIFORM_READ_BIT|VK_ACCESS_TRANSFER_WRITE_BIT;
  before[1].dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0,0,nullptr,2,before,0,nullptr);
  VkBufferCopy copy{0,offsetof(CameraUBO,storm),32};
  vkCmdCopyBuffer(cmd,g_stormAnchors,g_cameraUboBuffer,1,&copy);
  auto after=before[1];
  after.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
  after.dstAccessMask=VK_ACCESS_UNIFORM_READ_BIT;
  vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       0,0,nullptr,1,&after,0,nullptr);
}

// One resolve per frame, either on the serial or wave recording path.
static void pushFlashHistory16(VkCommandBuffer cmd) {
  static float lastPulse = 0.f, lastSeed = -1.f;
  const auto &storm = g_cameraUboHost.storm;
  const float previous = lastSeed == storm[1][3] ? lastPulse : 0.f;
  vkCmdPushConstants(cmd,g_volumetricCloudResolvePipelineLayout,VK_SHADER_STAGE_COMPUTE_BIT,
                     0u,sizeof(previous),&previous);
  lastPulse = storm[0][3]>0.f ? storm[2][0] : 0.f;
  lastSeed = storm[1][3];
}

void recordCloudV10ShadowCache(VkCommandBuffer cmd) {
  syncCloudV10ShadowCacheRenderDescriptors();
  const auto &cam = g_cameraUboHost;
  const bool overworld = std::fabs(cam.weatherParams[2] - 1.0f) < 0.25f;
  const bool dynamicMode = (cam.skyModelParams[0] > 0.5f) && (g_dynamicSkyCloudMode.load() == 1);
  if (cmd == VK_NULL_HANDLE || !overworld || !dynamicMode || !g_cloudEnabled.load() ||
      !ensureCloudV10ShadowCachePass()) {
    writeCloudV10Ubo(false);
    return;
  }
  if (g_cloudV10PassDescriptorsDirty) {
    updateCloudV10PassDescriptors();
  }

  // Transition shadow + neural MS images UNDEFINED -> GENERAL once before first write/read.
  if (!g_cloudV10LayoutReady) {
    VkImageMemoryBarrier bars[6]{};
    VkImage imgs[6] = {g_cloudV10T1Image, g_cloudV10T2Image, g_cloudV10MsFeatImage, g_cloudV10MsOutImage, stormDirect16.image, stormScatter16.image};
    for (uint32_t i = 0u; i < 6u; ++i) {
      bars[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      bars[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      bars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
      bars[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      bars[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      bars[i].srcAccessMask = 0u;
      bars[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
      bars[i].image = imgs[i];
      bars[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 6u, bars);
    g_cloudV10LayoutReady = true;
    g_cloudV10MsLayoutReady = true;
    g_cloudV10NeedsReset = true;
    g_cloudV10MsNeedsReset = true;
  }

  const float anchorX = cam.cloudParams[12];
  const float anchorZ = cam.cloudParams[13];
  const float camAltX = cam.viewInverse[12] - anchorX;
  const float camAltZ = cam.viewInverse[14] - anchorZ;
  float fx = -cam.viewInverse[8];
  float fz = -cam.viewInverse[10];
  const float fLen = std::hypot(fx, fz);
  if (fLen > 1.0e-4f) {
    fx /= fLen;
    fz /= fLen;
  } else {
    fx = std::sin(g_cloudV10HasPrevPose ? g_cloudV10LastYaw : 0.0f);
    fz = std::cos(g_cloudV10HasPrevPose ? g_cloudV10LastYaw : 0.0f);
  }
  const float curYaw = std::atan2(fx, fz);

  float timeSec = 0.0f;
  std::memcpy(&timeSec, &cam.padding, sizeof(float));
  if (!std::isfinite(timeSec) || timeSec < 0.0f) timeSec = 0.0f;

  if (!g_cloudV10HasPrevPose ||
      std::hypot(anchorX - g_cloudV10LastAnchorX, anchorZ - g_cloudV10LastAnchorZ) > 100.0f ||
      std::fabs(timeSec - g_cloudV10LastFrameTime) > 10.0f) {
    g_cloudV10NeedsReset = true;
  }

  float velX = 0.0f, velZ = 0.0f, yawVel = 0.0f;
  float windX = 0.0f, windZ = 0.0f, wDirX = 0.86207f, wDirZ = 0.50700f, wSpeed = 12.0f;
  computeCloudV10WindOffsetXZ(cam, timeSec, windX, windZ, wDirX, wDirZ, wSpeed);
  if (g_cloudV10HasPrevPose &&
      (std::fabs(wDirX - g_cloudV10LastWindDirX) > 1.0e-3f ||
       std::fabs(wDirZ - g_cloudV10LastWindDirZ) > 1.0e-3f ||
       std::fabs(wSpeed - g_cloudV10LastWindSpeed) > 1.0e-2f)) {
    g_cloudV10NeedsReset = true;
  }
  g_cloudV10LastWindDirX = wDirX;
  g_cloudV10LastWindDirZ = wDirZ;
  g_cloudV10LastWindSpeed = wSpeed;

  if (g_cloudV10HasPrevPose && !g_cloudV10NeedsReset) {
    velX = std::clamp(camAltX - g_cloudV10LastCamAltX, -200.0f, 200.0f);
    velZ = std::clamp(camAltZ - g_cloudV10LastCamAltZ, -200.0f, 200.0f);
    yawVel = std::clamp(cloudV10AngleDiff(curYaw, g_cloudV10LastYaw), -0.35f, 0.35f);
  }
  // The V31 outer cells change footprint when the 250 m inner grid moves.
  // Old ring entries would otherwise shade unrelated clouds for a full cycle.
  const bool msGridMoved = std::floor(camAltX / 250.f) != std::floor(g_cloudV10LastCamAltX / 250.f) ||
                           std::floor(camAltZ / 250.f) != std::floor(g_cloudV10LastCamAltZ / 250.f);
  g_cloudV10LastCamAltX = camAltX;
  g_cloudV10LastCamAltZ = camAltZ;
  g_cloudV10LastYaw = curYaw;
  g_cloudV10LastAnchorX = anchorX;
  g_cloudV10LastAnchorZ = anchorZ;
  g_cloudV10LastFrameTime = timeSec;
  g_cloudV10HasPrevPose = true;

  if (g_cloudV10NeedsReset) g_cloudV10MsNeedsReset = true;
  const bool shadowTimed = s_cloudShadowTimer.begin(cmd,cam.frameCount,g_cloudV10NeedsReset,"shadow");
  bool wroteT1 = false;
  bool wroteT2 = false;

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_cloudV10Pipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_cloudV10PipelineLayout,
                          0u, 1u, &g_cloudV10Set, 0u, nullptr);

  if (g_cloudV10NeedsReset) {
    // Full initialization of both tiers (< 1.9 ms one-time on preset/world load)
    const float orgX = camAltX - fx * 150.0f;
    const float orgZ = camAltZ - fz * 150.0f;
    g_cloudV10OriginAX = g_cloudV10OriginBX = orgX - windX;
    g_cloudV10OriginAZ = g_cloudV10OriginBZ = orgZ - windZ;
    g_cloudV10YawA = g_cloudV10YawB = curYaw;
    g_cloudV10SplitZ = kCloudV10T1D;
    g_cloudV10Tier1BgZ = 0u;
    g_cloudV10Refreshing = false;

    CloudV10ShadowCachePush pc{};
    pc.originAndFwd[0] = orgX;
    pc.originAndFwd[1] = orgZ;
    pc.originAndFwd[2] = std::sin(curYaw);
    pc.originAndFwd[3] = std::cos(curYaw);
    pc.rightAndParams[0] = std::cos(curYaw);
    pc.rightAndParams[1] = -std::sin(curYaw);
    pc.rightAndParams[2] = 0.0f;
    pc.rightAndParams[3] = 0.0f; // Mode 0 = Tier 1
    pc.extra[0] = static_cast<float>(kCloudV10T1D);
    vkCmdPushConstants(cmd, g_cloudV10PipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), &pc);
    vkCmdDispatch(cmd, kCloudV10T1W / 8u, kCloudV10T1H / 8u, kCloudV10T1D);
    wroteT1 = true;

    const int32_t ox = static_cast<int32_t>(std::floor(camAltX / kCloudV10T2CellM)) - static_cast<int32_t>(kCloudV10T2W / 2u);
    const int32_t oz = static_cast<int32_t>(std::floor(camAltZ / kCloudV10T2CellM)) - static_cast<int32_t>(kCloudV10T2H / 2u);
    g_cloudV10RingOriginX = ox;
    g_cloudV10RingOriginZ = oz;
    dispatchCloudV10Tier2Strip(cmd, ox, oz, static_cast<int32_t>(kCloudV10T2W), static_cast<int32_t>(kCloudV10T2H), 0u, kCloudV10T2D);
    wroteT2 = true;

    g_cloudV10Tier1Ready = true;
    g_cloudV10RingReady = true;
    g_cloudV10LastBakeTime = timeSec;
    g_cloudV10NeedsReset = false;
  } else {
    // 1) Tier-2 toroidal incremental strip scroll + 1 background Z-slice refresh for wind drift
    const int32_t N = static_cast<int32_t>(kCloudV10T2W);
    const int32_t newOx = static_cast<int32_t>(std::floor(camAltX / kCloudV10T2CellM)) - N / 2;
    const int32_t newOz = static_cast<int32_t>(std::floor(camAltZ / kCloudV10T2CellM)) - N / 2;
    const int32_t dx = newOx - g_cloudV10RingOriginX;
    const int32_t dz = newOz - g_cloudV10RingOriginZ;
    if (dx != 0 || dz != 0) {
      if (std::abs(dx) >= N || std::abs(dz) >= N) {
        dispatchCloudV10Tier2Strip(cmd, newOx, newOz, N, N, 0u, kCloudV10T2D);
      } else {
        if (dx > 0) dispatchCloudV10Tier2Strip(cmd, g_cloudV10RingOriginX + N, newOz, dx, N, 0u, kCloudV10T2D);
        else if (dx < 0) dispatchCloudV10Tier2Strip(cmd, newOx, newOz, -dx, N, 0u, kCloudV10T2D);
        const int32_t x0 = newOx + (dx >= 0 ? 0 : -dx);
        const int32_t xw = N - std::abs(dx);
        if (dz > 0) dispatchCloudV10Tier2Strip(cmd, x0, g_cloudV10RingOriginZ + N, xw, dz, 0u, kCloudV10T2D);
        else if (dz < 0) dispatchCloudV10Tier2Strip(cmd, x0, newOz, xw, -dz, 0u, kCloudV10T2D);
      }
      g_cloudV10RingOriginX = newOx;
      g_cloudV10RingOriginZ = newOz;
      wroteT2 = true;
    } else {
      // Gentle 1-slice/frame background refresh keeps Tier-2 synced with continuous wind advection.
      dispatchCloudV10Tier2Strip(cmd, g_cloudV10RingOriginX, g_cloudV10RingOriginZ, N, N, g_cloudV10Tier2BgZ, 1u);
      g_cloudV10Tier2BgZ = (g_cloudV10Tier2BgZ + 1u) % kCloudV10T2D;
      wroteT2 = true;
    }

    // 2) Tier-1 wind-co-moving frustum:
    //    - Rigid wind advection rides along continuously at full framerate (basisA0 = originA + windOffsetXZ(t)).
    //    - Stationary/gentle state refreshes 1 Z-slice/frame in-place (zero freeze, zero 1.5s snap wave, zero seam).
    //    - Camera move > 400 m (or accumulated wind drift > 400 m) or turn > 10 deg triggers 4-slice/frame Basis-B re-anchor.
    if (!g_cloudV10Refreshing) {
      const float curOrgAX = g_cloudV10OriginAX + windX;
      const float curOrgAZ = g_cloudV10OriginAZ + windZ;
      const float distM = std::hypot(camAltX - curOrgAX, camAltZ - curOrgAZ);
      const float dyaw = std::fabs(cloudV10AngleDiff(curYaw, g_cloudV10YawA));
      if (distM > 400.0f || dyaw > 0.1745329f) {
        const float leadFrames = static_cast<float>(kCloudV10T1D) / (2.0f * static_cast<float>(kCloudV10SlicesPerFrame));
        const float leadYaw = curYaw + std::clamp(yawVel * leadFrames, -0.35f, 0.35f);
        const float lFx = std::sin(leadYaw), lFz = std::cos(leadYaw);
        g_cloudV10OriginBX = (camAltX + velX * leadFrames - lFx * 150.0f) - windX;
        g_cloudV10OriginBZ = (camAltZ + velZ * leadFrames - lFz * 150.0f) - windZ;
        g_cloudV10YawB = leadYaw;
        g_cloudV10SplitZ = 0u;
        g_cloudV10Refreshing = true;
      }
    }
    if (g_cloudV10Refreshing) {
      const uint32_t count = std::min(kCloudV10SlicesPerFrame, kCloudV10T1D - g_cloudV10SplitZ);
      CloudV10ShadowCachePush pc{};
      pc.originAndFwd[0] = g_cloudV10OriginBX + windX;
      pc.originAndFwd[1] = g_cloudV10OriginBZ + windZ;
      pc.originAndFwd[2] = std::sin(g_cloudV10YawB);
      pc.originAndFwd[3] = std::cos(g_cloudV10YawB);
      pc.rightAndParams[0] = std::cos(g_cloudV10YawB);
      pc.rightAndParams[1] = -std::sin(g_cloudV10YawB);
      pc.rightAndParams[2] = static_cast<float>(g_cloudV10SplitZ);
      pc.rightAndParams[3] = 0.0f;
      pc.extra[0] = static_cast<float>(count);
      vkCmdPushConstants(cmd, g_cloudV10PipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), &pc);
      vkCmdDispatch(cmd, kCloudV10T1W / 8u, kCloudV10T1H / 8u, count);
      g_cloudV10SplitZ += count;
      wroteT1 = true;
      if (g_cloudV10SplitZ >= kCloudV10T1D) {
        g_cloudV10OriginAX = g_cloudV10OriginBX;
        g_cloudV10OriginAZ = g_cloudV10OriginBZ;
        g_cloudV10YawA = g_cloudV10YawB;
        g_cloudV10SplitZ = kCloudV10T1D;
        g_cloudV10Refreshing = false;
        g_cloudV10LastBakeTime = timeSec;
      }
    } else {
      // Smooth 1-slice/frame in-place refresh keeps slow convection billowing fresh with zero discontinuity.
      CloudV10ShadowCachePush pc{};
      pc.originAndFwd[0] = g_cloudV10OriginAX + windX;
      pc.originAndFwd[1] = g_cloudV10OriginAZ + windZ;
      pc.originAndFwd[2] = std::sin(g_cloudV10YawA);
      pc.originAndFwd[3] = std::cos(g_cloudV10YawA);
      pc.rightAndParams[0] = std::cos(g_cloudV10YawA);
      pc.rightAndParams[1] = -std::sin(g_cloudV10YawA);
      pc.rightAndParams[2] = static_cast<float>(g_cloudV10Tier1BgZ);
      pc.rightAndParams[3] = 0.0f;
      pc.extra[0] = 1.0f;
      vkCmdPushConstants(cmd, g_cloudV10PipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), &pc);
      vkCmdDispatch(cmd, kCloudV10T1W / 8u, kCloudV10T1H / 8u, 1u);
      g_cloudV10Tier1BgZ = (g_cloudV10Tier1BgZ + 1u) % kCloudV10T1D;
      wroteT1 = true;
    }
  }

  if (wroteT1 || wroteT2) {
    VkImageMemoryBarrier bars[2]{};
    uint32_t cnt = 0u;
    if (wroteT1) {
      VkImageMemoryBarrier &b = bars[cnt++];
      b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      b.image = g_cloudV10T1Image;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    }
    if (wroteT2) {
      VkImageMemoryBarrier &b = bars[cnt++];
      b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      b.image = g_cloudV10T2Image;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, cnt, bars);
  }

  const bool newStorm = cam.storm[0][3] > 0.f && g_stormAnchorSeed != cam.storm[1][3];
  locateStormAnchors(cmd,cam);
  if (newStorm || cam.storm[0][3] <= 0.f) stormBakedSeed16 = -1.f;
  stormReady16 = false;
  if (cam.storm[0][3] > 0.f && cloudMsYunjingActive(cam) && ensureCloudV10MsPass()) {
    if (g_cloudV10MsPassDescriptorsDirty) updateCloudV10MsPassDescriptors();
    if (stormBakedSeed16 != cam.storm[1][3]) {
      vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,g_cloudV10MsPipeline);
      vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,g_cloudV10MsPipelineLayout,
                              0u,1u,&g_cloudV10MsSet,0u,nullptr);
      auto syncField = [&]() {
        VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        m.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        m.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0,1,&m,0,nullptr,0,nullptr);
      };
      syncField();
      for (uint32_t mode : {2u,3u}) {
        CloudV10MsPush push{0u,48u,mode,0u};
        vkCmdPushConstants(cmd,g_cloudV10MsPipelineLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(push),&push);
        vkCmdDispatch(cmd,12,8,12);
        syncField();
      }
      stormBakedSeed16 = cam.storm[1][3];
    }
    stormReady16 = true;
  }
  if (shadowTimed) s_cloudShadowTimer.end(cmd);
  // V10 2-Stage Neural Multiple-Scattering Grid (Yunjing twilight and daytime)
  const float skyPhase = cam.historyParamsPadding1 - std::floor(cam.historyParamsPadding1);
  const float sunSin = std::sin(skyPhase * 6.28318530718f);
  const bool yjActive = cloudMsYunjingActive(cam);
  // Match sunDirection().y and v10MsElevWInv, with a small warm margin.
  const float elevation = sunSin * std::sqrt(std::max(0.f,1.f-cam.skyParams[1]*cam.skyParams[1]));
  // Version changes require a restart, as does switching the shader set.
  static const bool useV31 = [] {
    std::ifstream input(ResolveRTXRuntimePath("shaders/cloud-version.txt"));
    std::string label;
    input >> label;
    RTLog(std::string("[CLOUD] Active shader set V") + label);
    return label == "31";
  }();
  const bool cityMs = useV31 && yjActive && elevation < -0.045f &&
      std::any_of(std::begin(cam.cityLights.rgb), std::end(cam.cityLights.rgb),
                  [](uint32_t rgb) { return rgb != 0u; });
  const bool inV10MsWindow = yjActive && (cityMs || elevation >= -0.05f);
  bool msActive = false;
  if (inV10MsWindow && ensureCloudV10MsPass()) {
    if (g_cloudV10MsPassDescriptorsDirty) {
      updateCloudV10MsPassDescriptors();
    }
    if (!g_cloudV10MsLayoutReady) {
      VkImageMemoryBarrier msInitBars[2]{};
      for (uint32_t i = 0u; i < 2u; ++i) {
        msInitBars[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        msInitBars[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        msInitBars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        msInitBars[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        msInitBars[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        msInitBars[i].srcAccessMask = 0u;
        msInitBars[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        msInitBars[i].image = (i == 0u) ? g_cloudV10MsFeatImage : g_cloudV10MsOutImage;
        msInitBars[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      }
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                           0u, nullptr, 2u, msInitBars);
      g_cloudV10MsLayoutReady = true;
      g_cloudV10MsNeedsReset = true;
    }
    if (!g_cloudV10MsWasInWindow || std::fabs(cam.ueCloudA[0] - g_cloudV10MsLastKind) > 0.25f) {
      g_cloudV10MsNeedsReset = true;
    }
    g_cloudV10MsLastKind = cam.ueCloudA[0];
    // A time command may jump from sunset to sunrise at identical elevation.
    const float phaseDelta = std::fabs(skyPhase-g_cloudMsPrevPhase);
    const float sunChange = std::fabs(elevation-g_cloudMsPrevElevation);
    g_cloudMsPrevPhase = skyPhase;

    const float travel = std::max(std::fabs(velX),std::fabs(velZ));
    // Never blend solar predictions with the city-light network.
    const bool changedExpert = useV31 && ((elevation < -0.045f) != (g_cloudMsPrevElevation < -0.045f));
    g_cloudMsPrevElevation = elevation;
    const bool doReset = (useV31 && msGridMoved) || changedExpert || g_cloudV10MsNeedsReset || std::min(phaseDelta,1.f-phaseDelta) > .01f ||
                         sunChange > .025f || travel >= 180.f;
    // V31 uses the laboratory four-slice budget at rest. Refresh all 96
    // slices on a grid change, and keep moving updates workgroup aligned.
    const uint32_t budget = (travel > 1.f || sunChange > .0006f || std::fabs(wSpeed)>40.f)
                              ? kCloudV10MsSlicesPerFrame : (useV31 ? 4u : kCloudV10MsSlicesPerFrame/2u);
    const uint32_t zStart = doReset ? 0u : g_cloudV10MsSliceZ;
    const uint32_t zCount = doReset ? kCloudV10MsXZ : std::min(budget, kCloudV10MsXZ - zStart);
    CloudGpuSpan span(s_cloudMsTimer,cmd,"neural-ms",zCount,doReset);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_cloudV10MsPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_cloudV10MsPipelineLayout,
                            0u, 1u, &g_cloudV10MsSet, 0u, nullptr);

    // Pass A: Feature Extraction (t, k_km, tauUp, tauDown) using V10 2-Tier Shadow Cache
    CloudV10MsPush msPc{zStart, zCount, 0u, doReset ? 1u : 0u};
    vkCmdPushConstants(cmd, g_cloudV10MsPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(msPc), &msPc);
    vkCmdDispatch(cmd, kCloudV10MsXZ / 4u, kCloudV10MsY / 4u, (zCount + 3u) / 4u);

    VkImageMemoryBarrier featBar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    featBar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    featBar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    featBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    featBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    featBar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    featBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    featBar.image = g_cloudV10MsFeatImage;
    featBar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 1u, &featBar);

    // Pass B: 26-Neighbor Assembly + V16 32-input solar inference
    msPc.mode = 1u;
    vkCmdPushConstants(cmd, g_cloudV10MsPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(msPc), &msPc);
    vkCmdDispatch(cmd, kCloudV10MsXZ / 4u, kCloudV10MsY / 4u, (zCount + 3u) / 4u);

    VkImageMemoryBarrier outBar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    outBar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    outBar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    outBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    outBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    outBar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    outBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    outBar.image = g_cloudV10MsOutImage;
    outBar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 1u, &outBar);

    g_cloudV10MsSliceZ = doReset ? 0u : ((zStart + zCount) % kCloudV10MsXZ);
    g_cloudV10MsNeedsReset = false;
    g_cloudV10MsReady = true;
    msActive = true;
  } else {
    g_cloudV10MsReady = false;
  }
  g_cloudV10MsWasInWindow = inV10MsWindow;
  writeCloudV10Ubo(true, msActive, windX, windZ);
}

void destroyCloudV10ShadowCacheResources() {
  if (g_device != VK_NULL_HANDLE) {
    if(g_stormAnchors) vkDestroyBuffer(g_device,g_stormAnchors,nullptr);
    if(g_stormAnchorMemory) vkFreeMemory(g_device,g_stormAnchorMemory,nullptr);
    g_stormAnchors=VK_NULL_HANDLE;
    g_stormAnchorMemory=VK_NULL_HANDLE;
    g_stormAnchorSeed=-1.f;
    if (g_cloudV10MsPipeline) vkDestroyPipeline(g_device, g_cloudV10MsPipeline, nullptr);
    if (g_cloudV10MsPipelineLayout) vkDestroyPipelineLayout(g_device, g_cloudV10MsPipelineLayout, nullptr);
    if (g_cloudV10MsPool) vkDestroyDescriptorPool(g_device, g_cloudV10MsPool, nullptr);
    if (g_cloudV10MsSetLayout) vkDestroyDescriptorSetLayout(g_device, g_cloudV10MsSetLayout, nullptr);
    for (auto *field : {&stormDirect16, &stormScatter16}) {
      if (field->sampler) vkDestroySampler(g_device,field->sampler,nullptr);
      if (field->view) vkDestroyImageView(g_device,field->view,nullptr);
      if (field->image) vkDestroyImage(g_device,field->image,nullptr);
      if (field->memory) vkFreeMemory(g_device,field->memory,nullptr);
      *field = {};
    }
    stormBakedSeed16 = -1.f;
    stormReady16 = false;
    if (g_cloudV10MsOutSampler) vkDestroySampler(g_device, g_cloudV10MsOutSampler, nullptr);
    if (g_cloudV10MsOutView) vkDestroyImageView(g_device, g_cloudV10MsOutView, nullptr);
    if (g_cloudV10MsOutImage) vkDestroyImage(g_device, g_cloudV10MsOutImage, nullptr);
    if (g_cloudV10MsOutMemory) vkFreeMemory(g_device, g_cloudV10MsOutMemory, nullptr);
    if (g_cloudV10MsFeatSampler) vkDestroySampler(g_device, g_cloudV10MsFeatSampler, nullptr);
    if (g_cloudV10MsFeatView) vkDestroyImageView(g_device, g_cloudV10MsFeatView, nullptr);
    if (g_cloudV10MsFeatImage) vkDestroyImage(g_device, g_cloudV10MsFeatImage, nullptr);
    if (g_cloudV10MsFeatMemory) vkFreeMemory(g_device, g_cloudV10MsFeatMemory, nullptr);
    if (g_cloudV10Pipeline) vkDestroyPipeline(g_device, g_cloudV10Pipeline, nullptr);
    if (g_cloudV10PipelineLayout) vkDestroyPipelineLayout(g_device, g_cloudV10PipelineLayout, nullptr);
    if (g_cloudV10Pool) vkDestroyDescriptorPool(g_device, g_cloudV10Pool, nullptr);
    if (g_cloudV10SetLayout) vkDestroyDescriptorSetLayout(g_device, g_cloudV10SetLayout, nullptr);
    if (g_cloudV10UboMapped && g_cloudV10UboMemory) vkUnmapMemory(g_device, g_cloudV10UboMemory);
    if (g_cloudV10UboBuffer) vkDestroyBuffer(g_device, g_cloudV10UboBuffer, nullptr);
    if (g_cloudV10UboMemory) vkFreeMemory(g_device, g_cloudV10UboMemory, nullptr);
    if (g_cloudV10T1Sampler) vkDestroySampler(g_device, g_cloudV10T1Sampler, nullptr);
    if (g_cloudV10T1View) vkDestroyImageView(g_device, g_cloudV10T1View, nullptr);
    if (g_cloudV10T1Image) vkDestroyImage(g_device, g_cloudV10T1Image, nullptr);
    if (g_cloudV10T1Memory) vkFreeMemory(g_device, g_cloudV10T1Memory, nullptr);
    if (g_cloudV10T2Sampler) vkDestroySampler(g_device, g_cloudV10T2Sampler, nullptr);
    if (g_cloudV10T2View) vkDestroyImageView(g_device, g_cloudV10T2View, nullptr);
    if (g_cloudV10T2Image) vkDestroyImage(g_device, g_cloudV10T2Image, nullptr);
    if (g_cloudV10T2Memory) vkFreeMemory(g_device, g_cloudV10T2Memory, nullptr);
  }
  g_cloudV10MsPipeline = VK_NULL_HANDLE;
  g_cloudV10MsPipelineLayout = VK_NULL_HANDLE;
  g_cloudV10MsPool = VK_NULL_HANDLE;
  g_cloudV10MsSetLayout = VK_NULL_HANDLE;
  g_cloudV10MsSet = VK_NULL_HANDLE;
  g_cloudV10MsOutSampler = VK_NULL_HANDLE;
  g_cloudV10MsOutView = VK_NULL_HANDLE;
  g_cloudV10MsOutImage = VK_NULL_HANDLE;
  g_cloudV10MsOutMemory = VK_NULL_HANDLE;
  g_cloudV10MsFeatSampler = VK_NULL_HANDLE;
  g_cloudV10MsFeatView = VK_NULL_HANDLE;
  g_cloudV10MsFeatImage = VK_NULL_HANDLE;
  g_cloudV10MsFeatMemory = VK_NULL_HANDLE;
  g_cloudV10MsFailed = false;
  g_cloudV10MsLayoutReady = false;
  g_cloudV10MsNeedsReset = true;
  g_cloudV10MsPassDescriptorsDirty = true;
  g_cloudV10MsReady = false;
  g_cloudV10MsWasInWindow = false;
  g_cloudV10MsSliceZ = 0u;
  g_cloudV10MsLastKind = -1.0f;
  g_cloudV10Pipeline = VK_NULL_HANDLE;
  g_cloudV10PipelineLayout = VK_NULL_HANDLE;
  g_cloudV10Pool = VK_NULL_HANDLE;
  g_cloudV10SetLayout = VK_NULL_HANDLE;
  g_cloudV10Set = VK_NULL_HANDLE;
  g_cloudV10UboMapped = nullptr;
  g_cloudV10UboBuffer = VK_NULL_HANDLE;
  g_cloudV10UboMemory = VK_NULL_HANDLE;
  g_cloudV10T1Sampler = VK_NULL_HANDLE;
  g_cloudV10T1View = VK_NULL_HANDLE;
  g_cloudV10T1Image = VK_NULL_HANDLE;
  g_cloudV10T1Memory = VK_NULL_HANDLE;
  g_cloudV10T2Sampler = VK_NULL_HANDLE;
  g_cloudV10T2View = VK_NULL_HANDLE;
  g_cloudV10T2Image = VK_NULL_HANDLE;
  g_cloudV10T2Memory = VK_NULL_HANDLE;
  g_cloudV10Failed = false;
  g_cloudV10ImagesInitialized = false;
  g_cloudV10LayoutReady = false;
  g_cloudV10NeedsReset = true;
  g_cloudV10PassDescriptorsDirty = true;
  g_cloudV10BoundRenderSet = VK_NULL_HANDLE;
  g_cloudV10BoundRenderGen = 0u;
  g_cloudV10Refreshing = false;
  g_cloudV10Tier1Ready = false;
  g_cloudV10RingReady = false;
  g_cloudV10HasPrevPose = false;
}

void destroyCloudNcPasses() {
  destroyCloudV10ShadowCacheResources();
  if (g_cloudNcMapPipeline)
    vkDestroyPipeline(g_device, g_cloudNcMapPipeline, nullptr);
  if (g_cloudNcMapPipelineLayout)
    vkDestroyPipelineLayout(g_device, g_cloudNcMapPipelineLayout, nullptr);
  if (g_cloudNcMapPool)
    vkDestroyDescriptorPool(g_device, g_cloudNcMapPool, nullptr);
  if (g_cloudNcMapSetLayout)
    vkDestroyDescriptorSetLayout(g_device, g_cloudNcMapSetLayout, nullptr);
  if (g_cloudWeatherNeuralWeightsBuffer)
    vkDestroyBuffer(g_device, g_cloudWeatherNeuralWeightsBuffer, nullptr);
  if (g_cloudWeatherNeuralWeightsMemory)
    vkFreeMemory(g_device, g_cloudWeatherNeuralWeightsMemory, nullptr);
  if (g_cloudWeatherNeuralWeightsDynamicBuffer)
    vkDestroyBuffer(g_device, g_cloudWeatherNeuralWeightsDynamicBuffer, nullptr);
  if (g_cloudWeatherNeuralWeightsDynamicMemory)
    vkFreeMemory(g_device, g_cloudWeatherNeuralWeightsDynamicMemory, nullptr);
  if (g_cloudNeuralMsWeightsDynamicBuffer)
    vkDestroyBuffer(g_device, g_cloudNeuralMsWeightsDynamicBuffer, nullptr);
  if (g_cloudNeuralMsWeightsDynamicMemory)
    vkFreeMemory(g_device, g_cloudNeuralMsWeightsDynamicMemory, nullptr);
  if (g_cloudDynamicFormationSampler)
    vkDestroySampler(g_device, g_cloudDynamicFormationSampler, nullptr);
  if (g_cloudDynamicFormationView)
    vkDestroyImageView(g_device, g_cloudDynamicFormationView, nullptr);
  if (g_cloudDynamicFormationImage)
    vkDestroyImage(g_device, g_cloudDynamicFormationImage, nullptr);
  if (g_cloudDynamicFormationMemory)
    vkFreeMemory(g_device, g_cloudDynamicFormationMemory, nullptr);
  if (g_cloudDynamicCellsSampler)
    vkDestroySampler(g_device, g_cloudDynamicCellsSampler, nullptr);
  if (g_cloudDynamicCellsView)
    vkDestroyImageView(g_device, g_cloudDynamicCellsView, nullptr);
  if (g_cloudDynamicCellsImage)
    vkDestroyImage(g_device, g_cloudDynamicCellsImage, nullptr);
  if (g_cloudDynamicCellsMemory)
    vkFreeMemory(g_device, g_cloudDynamicCellsMemory, nullptr);
  if (g_cloudDynamic2dPackSampler)
    vkDestroySampler(g_device, g_cloudDynamic2dPackSampler, nullptr);
  if (g_cloudDynamic2dPackView)
    vkDestroyImageView(g_device, g_cloudDynamic2dPackView, nullptr);
  if (g_cloudDynamic2dPackImage)
    vkDestroyImage(g_device, g_cloudDynamic2dPackImage, nullptr);
  if (g_cloudDynamic2dPackMemory)
    vkFreeMemory(g_device, g_cloudDynamic2dPackMemory, nullptr);
  if (g_cloudDynamicProfile2dSampler)
    vkDestroySampler(g_device, g_cloudDynamicProfile2dSampler, nullptr);
  if (g_cloudDynamicProfile2dView)
    vkDestroyImageView(g_device, g_cloudDynamicProfile2dView, nullptr);
  if (g_cloudDynamicProfile2dImage)
    vkDestroyImage(g_device, g_cloudDynamicProfile2dImage, nullptr);
  if (g_cloudDynamicProfile2dMemory)
    vkFreeMemory(g_device, g_cloudDynamicProfile2dMemory, nullptr);
  if (g_earthSurfaceSampler)
    vkDestroySampler(g_device, g_earthSurfaceSampler, nullptr);
  if (g_earthSurfaceView)
    vkDestroyImageView(g_device, g_earthSurfaceView, nullptr);
  if (g_earthSurfaceImage)
    vkDestroyImage(g_device, g_earthSurfaceImage, nullptr);
  if (g_earthSurfaceMemory)
    vkFreeMemory(g_device, g_earthSurfaceMemory, nullptr);
  if (g_earthCloudSampler)
    vkDestroySampler(g_device, g_earthCloudSampler, nullptr);
  if (g_earthCloudView)
    vkDestroyImageView(g_device, g_earthCloudView, nullptr);
  if (g_earthCloudImage)
    vkDestroyImage(g_device, g_earthCloudImage, nullptr);
  if (g_earthCloudMemory)
    vkFreeMemory(g_device, g_earthCloudMemory, nullptr);
  g_earthSurfaceSampler = VK_NULL_HANDLE;
  g_earthSurfaceView = VK_NULL_HANDLE;
  g_earthSurfaceImage = VK_NULL_HANDLE;
  g_earthSurfaceMemory = VK_NULL_HANDLE;
  g_earthCloudSampler = VK_NULL_HANDLE;
  g_earthCloudView = VK_NULL_HANDLE;
  g_earthCloudImage = VK_NULL_HANDLE;
  g_earthCloudMemory = VK_NULL_HANDLE;
  g_earthTexturesLoaded = false;
  g_earthTexturesFailed = false;
  g_cloudWeatherNeuralWeightsDynamicBuffer = VK_NULL_HANDLE;
  g_cloudWeatherNeuralWeightsDynamicMemory = VK_NULL_HANDLE;
  g_cloudNeuralMsWeightsDynamicBuffer = VK_NULL_HANDLE;
  g_cloudNeuralMsWeightsDynamicMemory = VK_NULL_HANDLE;
  g_cloudDynamicFormationSampler = VK_NULL_HANDLE;
  g_cloudDynamicFormationView = VK_NULL_HANDLE;
  g_cloudDynamicFormationImage = VK_NULL_HANDLE;
  g_cloudDynamicFormationMemory = VK_NULL_HANDLE;
  g_cloudDynamicCellsSampler = VK_NULL_HANDLE;
  g_cloudDynamicCellsView = VK_NULL_HANDLE;
  g_cloudDynamicCellsImage = VK_NULL_HANDLE;
  g_cloudDynamicCellsMemory = VK_NULL_HANDLE;
  g_cloudDynamic2dPackSampler = VK_NULL_HANDLE;
  g_cloudDynamic2dPackView = VK_NULL_HANDLE;
  g_cloudDynamic2dPackImage = VK_NULL_HANDLE;
  g_cloudDynamic2dPackMemory = VK_NULL_HANDLE;
  g_cloudDynamicProfile2dSampler = VK_NULL_HANDLE;
  g_cloudDynamicProfile2dView = VK_NULL_HANDLE;
  g_cloudDynamicProfile2dImage = VK_NULL_HANDLE;
  g_cloudDynamicProfile2dMemory = VK_NULL_HANDLE;
  g_cloudDynamicLoadFailed = false;
  g_cloudAppliedDynamicMode = -1;
  g_cloudNcMapPipeline = VK_NULL_HANDLE;
  g_cloudNcMapPipelineLayout = VK_NULL_HANDLE;
  g_cloudNcMapPool = VK_NULL_HANDLE;
  g_cloudNcMapSetLayout = VK_NULL_HANDLE;
  g_cloudNcMapSet = VK_NULL_HANDLE;
  g_cloudWeatherNeuralWeightsBuffer = VK_NULL_HANDLE;
  g_cloudWeatherNeuralWeightsMemory = VK_NULL_HANDLE;
  g_cloudNcMapFailed = false;
  g_cloudNcMapSignature.valid = false;

  if (g_cloudOnlineResidualPipeline)
    vkDestroyPipeline(g_device, g_cloudOnlineResidualPipeline, nullptr);
  if (g_cloudOnlineResidualPipelineLayout)
    vkDestroyPipelineLayout(g_device, g_cloudOnlineResidualPipelineLayout,
                            nullptr);
  if (g_cloudOnlineResidualPool)
    vkDestroyDescriptorPool(g_device, g_cloudOnlineResidualPool, nullptr);
  if (g_cloudOnlineResidualSetLayout)
    vkDestroyDescriptorSetLayout(g_device, g_cloudOnlineResidualSetLayout,
                                 nullptr);
  if (g_cloudOnlineResidualSampler)
    vkDestroySampler(g_device, g_cloudOnlineResidualSampler, nullptr);
  if (g_cloudOnlineResidualView)
    vkDestroyImageView(g_device, g_cloudOnlineResidualView, nullptr);
  if (g_cloudOnlineResidualImage)
    vkDestroyImage(g_device, g_cloudOnlineResidualImage, nullptr);
  if (g_cloudOnlineResidualMemory)
    vkFreeMemory(g_device, g_cloudOnlineResidualMemory, nullptr);
  if (g_cloudOnlineResidualShView)
    vkDestroyImageView(g_device, g_cloudOnlineResidualShView, nullptr);
  if (g_cloudOnlineResidualShImage)
    vkDestroyImage(g_device, g_cloudOnlineResidualShImage, nullptr);
  if (g_cloudOnlineResidualShMemory)
    vkFreeMemory(g_device, g_cloudOnlineResidualShMemory, nullptr);
  g_cloudOnlineResidualPipeline = VK_NULL_HANDLE;
  g_cloudOnlineResidualPipelineLayout = VK_NULL_HANDLE;
  g_cloudOnlineResidualPool = VK_NULL_HANDLE;
  g_cloudOnlineResidualSetLayout = VK_NULL_HANDLE;
  g_cloudOnlineResidualSet = VK_NULL_HANDLE;
  g_cloudOnlineResidualSampler = VK_NULL_HANDLE;
  g_cloudOnlineResidualView = VK_NULL_HANDLE;
  g_cloudOnlineResidualImage = VK_NULL_HANDLE;
  g_cloudOnlineResidualMemory = VK_NULL_HANDLE;
  g_cloudOnlineResidualShView = VK_NULL_HANDLE;
  g_cloudOnlineResidualShImage = VK_NULL_HANDLE;
  g_cloudOnlineResidualShMemory = VK_NULL_HANDLE;
  g_cloudOnlineResidualFailed = false;
  g_cloudOnlineResidualLayoutReady = false;
  g_cloudOnlineResidualNeedsClear.store(true, std::memory_order_relaxed);
  g_cloudOnlineResidualBatchOffset = 0u;

  if (g_cloudMsCachePipeline)
    vkDestroyPipeline(g_device, g_cloudMsCachePipeline, nullptr);
  if (g_cloudMsCachePipelineLayout)
    vkDestroyPipelineLayout(g_device, g_cloudMsCachePipelineLayout, nullptr);
  if (g_cloudMsCachePool)
    vkDestroyDescriptorPool(g_device, g_cloudMsCachePool, nullptr);
  if (g_cloudMsCacheSetLayout)
    vkDestroyDescriptorSetLayout(g_device, g_cloudMsCacheSetLayout, nullptr);
  if (g_cloudMsCacheSampler)
    vkDestroySampler(g_device, g_cloudMsCacheSampler, nullptr);
  if (g_cloudMsCacheView)
    vkDestroyImageView(g_device, g_cloudMsCacheView, nullptr);
  if (g_cloudMsCacheImage)
    vkDestroyImage(g_device, g_cloudMsCacheImage, nullptr);
  if (g_cloudMsCacheMemory)
    vkFreeMemory(g_device, g_cloudMsCacheMemory, nullptr);
  if (g_cloudFroxel1View)
    vkDestroyImageView(g_device, g_cloudFroxel1View, nullptr);
  if (g_cloudFroxel1Image)
    vkDestroyImage(g_device, g_cloudFroxel1Image, nullptr);
  if (g_cloudFroxel1Memory)
    vkFreeMemory(g_device, g_cloudFroxel1Memory, nullptr);
  if (g_cloudNeuralMsWeightsBuffer)
    vkDestroyBuffer(g_device, g_cloudNeuralMsWeightsBuffer, nullptr);
  if (g_cloudNeuralMsWeightsMemory)
    vkFreeMemory(g_device, g_cloudNeuralMsWeightsMemory, nullptr);
  g_cloudMsCachePipeline = VK_NULL_HANDLE;
  g_cloudMsCachePipelineLayout = VK_NULL_HANDLE;
  g_cloudMsCachePool = VK_NULL_HANDLE;
  g_cloudMsCacheSetLayout = VK_NULL_HANDLE;
  g_cloudMsCacheSet = VK_NULL_HANDLE;
  g_cloudMsCacheSampler = VK_NULL_HANDLE;
  g_cloudMsCacheView = VK_NULL_HANDLE;
  g_cloudMsCacheImage = VK_NULL_HANDLE;
  g_cloudMsCacheMemory = VK_NULL_HANDLE;
  g_cloudFroxel1View = VK_NULL_HANDLE;
  g_cloudFroxel1Image = VK_NULL_HANDLE;
  g_cloudFroxel1Memory = VK_NULL_HANDLE;
  g_cloudNeuralMsWeightsBuffer = VK_NULL_HANDLE;
  g_cloudNeuralMsWeightsMemory = VK_NULL_HANDLE;
  g_cloudMsCacheFailed = false;
  g_cloudMsCacheLayoutReady = false;
  g_cloudMsCacheBoundSet = VK_NULL_HANDLE;
  g_cloudMsCacheBoundGen = 0u;
  g_cloudMsCacheReady.store(false, std::memory_order_relaxed);

  if (g_cloudGiDomeFilterPipeline)
    vkDestroyPipeline(g_device, g_cloudGiDomeFilterPipeline, nullptr);
  if (g_cloudGiDomeFilterPipelineLayout)
    vkDestroyPipelineLayout(g_device, g_cloudGiDomeFilterPipelineLayout,
                            nullptr);
  if (g_cloudGiDomeFilterPool)
    vkDestroyDescriptorPool(g_device, g_cloudGiDomeFilterPool, nullptr);
  if (g_cloudGiDomeFilterSetLayout)
    vkDestroyDescriptorSetLayout(g_device, g_cloudGiDomeFilterSetLayout,
                                 nullptr);
  g_cloudGiDomeFilterPipeline = VK_NULL_HANDLE;
  g_cloudGiDomeFilterPipelineLayout = VK_NULL_HANDLE;
  g_cloudGiDomeFilterPool = VK_NULL_HANDLE;
  g_cloudGiDomeFilterSetLayout = VK_NULL_HANDLE;
  g_cloudGiDomeFilterSet = VK_NULL_HANDLE;

  if (g_cloudReflDomePipeline)
    vkDestroyPipeline(g_device, g_cloudReflDomePipeline, nullptr);
  if (g_cloudReflDomePipelineLayout)
    vkDestroyPipelineLayout(g_device, g_cloudReflDomePipelineLayout, nullptr);
  if (g_cloudReflDomePool)
    vkDestroyDescriptorPool(g_device, g_cloudReflDomePool, nullptr);
  if (g_cloudReflDomeSetLayout)
    vkDestroyDescriptorSetLayout(g_device, g_cloudReflDomeSetLayout, nullptr);
  if (g_cloudReflDomeSampler)
    vkDestroySampler(g_device, g_cloudReflDomeSampler, nullptr);
  if (g_cloudReflDomeMip3View)
    vkDestroyImageView(g_device, g_cloudReflDomeMip3View, nullptr);
  if (g_cloudReflDomeStorageView)
    vkDestroyImageView(g_device, g_cloudReflDomeStorageView, nullptr);
  if (g_cloudReflDomeMip0View)
    vkDestroyImageView(g_device, g_cloudReflDomeMip0View, nullptr);
  if (g_cloudReflDomeView)
    vkDestroyImageView(g_device, g_cloudReflDomeView, nullptr);
  if (g_cloudReflDomeImage)
    vkDestroyImage(g_device, g_cloudReflDomeImage, nullptr);
  if (g_cloudReflDomeMemory)
    vkFreeMemory(g_device, g_cloudReflDomeMemory, nullptr);
  g_cloudReflDomePipeline = VK_NULL_HANDLE;
  g_cloudReflDomePipelineLayout = VK_NULL_HANDLE;
  g_cloudReflDomePool = VK_NULL_HANDLE;
  g_cloudReflDomeSetLayout = VK_NULL_HANDLE;
  g_cloudReflDomeSet = VK_NULL_HANDLE;
  g_cloudReflDomeSampler = VK_NULL_HANDLE;
  g_cloudReflDomeMip3View = VK_NULL_HANDLE;
  g_cloudReflDomeStorageView = VK_NULL_HANDLE;
  g_cloudReflDomeMip0View = VK_NULL_HANDLE;
  g_cloudReflDomeView = VK_NULL_HANDLE;
  g_cloudReflDomeImage = VK_NULL_HANDLE;
  g_cloudReflDomeMemory = VK_NULL_HANDLE;
  g_cloudReflDomeFailed = false;
  g_cloudReflDomeLayoutReady = false;
  g_cloudReflDomeNeedsFullRebuild.store(true, std::memory_order_relaxed);
  g_cloudReflDomeSkyBoundView = VK_NULL_HANDLE;
  g_cloudReflDomeSliceIdx = 0u;
  g_cloudReflDomeFastSweepRemaining = 0u;
}

bool createCloudReflDomePass() {
  if (g_cloudReflDomePipeline != VK_NULL_HANDLE) {
    return true;
  }
  if (g_cloudReflDomeFailed || g_device == VK_NULL_HANDLE ||
      g_cameraUboBuffer == VK_NULL_HANDLE ||
      g_cloudV4AtlasView == VK_NULL_HANDLE ||
      g_cloudV4BaseView == VK_NULL_HANDLE ||
      g_cloudV4WorleyView == VK_NULL_HANDLE ||
      g_cloudMsCacheView == VK_NULL_HANDLE ||
      g_cloudFroxel1View == VK_NULL_HANDLE) {
    return false;
  }
  try {
    VkImageCreateInfo imgInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    imgInfo.extent = {NC_REFL_DOME_SIZE, NC_REFL_DOME_SIZE, 1u};
    imgInfo.mipLevels = NC_REFL_DOME_MIPS;
    imgInfo.arrayLayers = NC_DOME_LAYERS;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateImage(g_device, &imgInfo, nullptr, &g_cloudReflDomeImage),
          "cloud refl dome image failed");
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(g_device, g_cloudReflDomeImage, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = findMemoryType(g_physicalDevice, req.memoryTypeBits,
                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(g_device, &alloc, nullptr, &g_cloudReflDomeMemory),
          "cloud refl dome memory failed");
    check(vkBindImageMemory(g_device, g_cloudReflDomeImage,
                            g_cloudReflDomeMemory, 0u),
          "cloud refl dome bind failed");
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = g_cloudReflDomeImage;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, NC_REFL_DOME_MIPS, 0u,
                           1u};
    check(vkCreateImageView(g_device, &vi, nullptr, &g_cloudReflDomeView),
          "cloud refl dome view failed");
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    check(vkCreateImageView(g_device, &vi, nullptr, &g_cloudReflDomeMip0View),
          "cloud refl dome mip0 view failed");
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 3u, 1u, 0u, 1u};
    check(vkCreateImageView(g_device, &vi, nullptr, &g_cloudReflDomeMip3View),
          "cloud refl dome mip3 view failed");
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, NC_DOME_LAYERS};
    check(vkCreateImageView(g_device, &vi, nullptr, &g_cloudReflDomeStorageView),
          "cloud refl dome history view failed");

    VkSamplerCreateInfo samp{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samp.magFilter = VK_FILTER_LINEAR;
    samp.minFilter = VK_FILTER_LINEAR;
    samp.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    samp.minLod = 0.0f;
    samp.maxLod = static_cast<float>(NC_REFL_DOME_MIPS - 1u);
    samp.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samp.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samp.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    check(vkCreateSampler(g_device, &samp, nullptr, &g_cloudReflDomeSampler),
          "cloud refl dome sampler failed");

    VkDescriptorSetLayoutBinding bindings[11]{};
    bindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    for (uint32_t i = 1u; i <= 7u; ++i) {
      bindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    }
    bindings[8] = {8u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[9] = {9u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[10] = {10u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                    VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo li{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 11u;
    li.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(g_device, &li, nullptr,
                                      &g_cloudReflDomeSetLayout),
          "cloud refl dome set layout failed");

    VkDescriptorPoolSize ps[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2u},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8u},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u}};
    VkDescriptorPoolCreateInfo pi{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = 1u;
    pi.poolSizeCount = 3u;
    pi.pPoolSizes = ps;
    check(vkCreateDescriptorPool(g_device, &pi, nullptr, &g_cloudReflDomePool),
          "cloud refl dome pool failed");

    VkDescriptorSetAllocateInfo ai{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g_cloudReflDomePool;
    ai.descriptorSetCount = 1u;
    ai.pSetLayouts = &g_cloudReflDomeSetLayout;
    check(vkAllocateDescriptorSets(g_device, &ai, &g_cloudReflDomeSet),
          "cloud refl dome set allocate failed");

    const bool useDynamic =
        (g_dynamicSkyCloudMode.load() == 1) && ensureCloudDynamicResources();
    VkDescriptorBufferInfo camInfo{g_cameraUboBuffer, 0u, sizeof(CameraUBO)};
    VkDescriptorImageInfo atlasInfo{g_cloudV4AtlasSampler, g_cloudV4AtlasView,
                                    VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo baseInfo{
        useDynamic ? g_cloudDynamicFormationSampler : g_cloudV4BaseSampler,
        useDynamic ? g_cloudDynamicFormationView : g_cloudV4BaseView,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo worleyInfo{
        useDynamic ? g_cloudDynamicCellsSampler : g_cloudV4WorleySampler,
        useDynamic ? g_cloudDynamicCellsView : g_cloudV4WorleyView,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo skySInfo = baseInfo;
    VkDescriptorImageInfo skyTInfo = baseInfo;
    VkDescriptorImageInfo f0Info{g_cloudMsCacheSampler, g_cloudMsCacheView,
                                 VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo f1Info{g_cloudMsCacheSampler, g_cloudFroxel1View,
                                 VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo outInfo{VK_NULL_HANDLE, g_cloudReflDomeStorageView,
                                  VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo prof2dDomeInfo{
        (useDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE)
            ? g_cloudDynamicProfile2dSampler
            : g_cloudV4AtlasSampler,
        (useDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE)
            ? g_cloudDynamicProfile2dView
            : g_cloudV4AtlasView,
        (useDynamic && g_cloudDynamicProfile2dView != VK_NULL_HANDLE)
            ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
            : VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[10]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudReflDomeSet,
                 0u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                 nullptr,
                 &camInfo,
                 nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudReflDomeSet,
                 1u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &atlasInfo,
                 nullptr,
                 nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudReflDomeSet,
                 2u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &baseInfo,
                 nullptr,
                 nullptr};
    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudReflDomeSet,
                 3u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &worleyInfo,
                 nullptr,
                 nullptr};
    writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudReflDomeSet,
                 4u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &skySInfo,
                 nullptr,
                 nullptr};
    writes[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudReflDomeSet,
                 5u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &skyTInfo,
                 nullptr,
                 nullptr};
    writes[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudReflDomeSet,
                 6u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &f0Info,
                 nullptr,
                 nullptr};
    writes[7] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudReflDomeSet,
                 7u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &f1Info,
                 nullptr,
                 nullptr};
    writes[8] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_cloudReflDomeSet,
                 8u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 &outInfo,
                 nullptr,
                 nullptr};
    writes[9] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  g_cloudReflDomeSet,
                  10u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                  &prof2dDomeInfo,
                  nullptr,
                  nullptr};
    vkUpdateDescriptorSets(g_device, 10u, writes, 0u, nullptr);

    const std::vector<uint8_t> code =
        loadSpv("shaders/cloud_refl_dome.comp.spv");
    VkShaderModule shader = createShaderModule(g_device, code);
    VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                           sizeof(CloudReflDomePush)};
    VkPipelineLayoutCreateInfo pli{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1u;
    pli.pSetLayouts = &g_cloudReflDomeSetLayout;
    pli.pushConstantRangeCount = 1u;
    pli.pPushConstantRanges = &pr;
    check(vkCreatePipelineLayout(g_device, &pli, nullptr,
                                 &g_cloudReflDomePipelineLayout),
          "cloud refl dome pipeline layout failed");
    VkComputePipelineCreateInfo cpi{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                 nullptr,
                 0u,
                 VK_SHADER_STAGE_COMPUTE_BIT,
                 shader,
                 "main",
                 nullptr};
    cpi.layout = g_cloudReflDomePipelineLayout;
    check(vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u, &cpi,
                                   nullptr, &g_cloudReflDomePipeline),
          "cloud refl dome pipeline failed");
    vkDestroyShaderModule(g_device, shader, nullptr);

    g_cloudReflDomeLayoutReady = false;
    g_cloudReflDomeNeedsFullRebuild.store(true, std::memory_order_relaxed);
    g_cloudReflDomeSkyBoundView = VK_NULL_HANDLE;

    try {
      VkDescriptorSetLayoutBinding fBindings[2]{};
      fBindings[0] = {0u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                      VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      fBindings[1] = {1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                      VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      VkDescriptorSetLayoutCreateInfo fli{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      fli.bindingCount = 2u;
      fli.pBindings = fBindings;
      check(vkCreateDescriptorSetLayout(g_device, &fli, nullptr,
                                        &g_cloudGiDomeFilterSetLayout),
            "cloud gi dome filter set layout failed");

      VkDescriptorPoolSize fps[2] = {
          {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u},
          {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u}};
      VkDescriptorPoolCreateInfo fpi{
          VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      fpi.maxSets = 1u;
      fpi.poolSizeCount = 2u;
      fpi.pPoolSizes = fps;
      check(vkCreateDescriptorPool(g_device, &fpi, nullptr,
                                   &g_cloudGiDomeFilterPool),
            "cloud gi dome filter pool failed");

      VkDescriptorSetAllocateInfo fai{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      fai.descriptorPool = g_cloudGiDomeFilterPool;
      fai.descriptorSetCount = 1u;
      fai.pSetLayouts = &g_cloudGiDomeFilterSetLayout;
      check(vkAllocateDescriptorSets(g_device, &fai, &g_cloudGiDomeFilterSet),
            "cloud gi dome filter set allocate failed");

      VkDescriptorImageInfo fSrcInfo{g_cloudReflDomeSampler,
                                     g_cloudReflDomeMip0View,
                                     VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo fDstInfo{VK_NULL_HANDLE, g_cloudReflDomeMip3View,
                                     VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet fWrites[2]{};
      fWrites[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    nullptr,
                    g_cloudGiDomeFilterSet,
                    0u,
                    0u,
                    1u,
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                    &fSrcInfo,
                    nullptr,
                    nullptr};
      fWrites[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    nullptr,
                    g_cloudGiDomeFilterSet,
                    1u,
                    0u,
                    1u,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    &fDstInfo,
                    nullptr,
                    nullptr};
      vkUpdateDescriptorSets(g_device, 2u, fWrites, 0u, nullptr);

      const std::vector<uint8_t> fCode =
          loadSpv("shaders/cloud_gi_dome_filter.comp.spv");
      VkShaderModule fShader = createShaderModule(g_device, fCode);
      VkPipelineLayoutCreateInfo fpli{
          VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      fpli.setLayoutCount = 1u;
      fpli.pSetLayouts = &g_cloudGiDomeFilterSetLayout;
      check(vkCreatePipelineLayout(g_device, &fpli, nullptr,
                                   &g_cloudGiDomeFilterPipelineLayout),
            "cloud gi dome filter pipeline layout failed");
      VkComputePipelineCreateInfo fcpi{
          VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      fcpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    nullptr,
                    0u,
                    VK_SHADER_STAGE_COMPUTE_BIT,
                    fShader,
                    "main",
                    nullptr};
      fcpi.layout = g_cloudGiDomeFilterPipelineLayout;
      check(vkCreateComputePipelines(g_device, getSharedPipelineCache(), 1u,
                                     &fcpi, nullptr,
                                     &g_cloudGiDomeFilterPipeline),
            "cloud gi dome filter pipeline failed");
      vkDestroyShaderModule(g_device, fShader, nullptr);
      RTLog("[CLOUD DOME] 48x48 GI spherical prefilter ready (mip3)");
    } catch (const std::exception &e) {
      if (g_cloudGiDomeFilterPipeline)
        vkDestroyPipeline(g_device, g_cloudGiDomeFilterPipeline, nullptr);
      if (g_cloudGiDomeFilterPipelineLayout)
        vkDestroyPipelineLayout(g_device, g_cloudGiDomeFilterPipelineLayout,
                                nullptr);
      if (g_cloudGiDomeFilterPool)
        vkDestroyDescriptorPool(g_device, g_cloudGiDomeFilterPool, nullptr);
      if (g_cloudGiDomeFilterSetLayout)
        vkDestroyDescriptorSetLayout(g_device, g_cloudGiDomeFilterSetLayout,
                                     nullptr);
      g_cloudGiDomeFilterPipeline = VK_NULL_HANDLE;
      g_cloudGiDomeFilterPipelineLayout = VK_NULL_HANDLE;
      g_cloudGiDomeFilterPool = VK_NULL_HANDLE;
      g_cloudGiDomeFilterSetLayout = VK_NULL_HANDLE;
      g_cloudGiDomeFilterSet = VK_NULL_HANDLE;
      RTLog(std::string("[CLOUD DOME] GI prefilter skipped: ") + e.what());
    }

    RTLog("[CLOUD DOME] 384x384 Octahedral Reflection Sky-Dome ready");
    return true;
  } catch (...) {
    RTLog("[CLOUD DOME] creation failed");
    g_cloudReflDomeFailed = true;
    return false;
  }
}

uint32_t recordCloudReflDomeInternal(VkCommandBuffer cmd, bool deferFinalBarrier) {
  if (cmd == VK_NULL_HANDLE || !createCloudReflDomePass()) {
    return 0u;
  }
  if (!g_cloudReflDomeLayoutReady) {
    VkImageMemoryBarrier initBar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    initBar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    initBar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    initBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    initBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    initBar.image = g_cloudReflDomeImage;
    initBar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u,
                                NC_REFL_DOME_MIPS, 0u, NC_DOME_LAYERS};
    initBar.srcAccessMask = 0u;
    initBar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                         nullptr, 1u, &initBar);
    const VkClearColorValue neutralDome{{0.0f, 0.0f, 0.0f, 1.0f}};
    vkCmdClearColorImage(cmd, g_cloudReflDomeImage, VK_IMAGE_LAYOUT_GENERAL,
                         &neutralDome, 1u, &initBar.subresourceRange);
    initBar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    initBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    initBar.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                         0u, 0u, nullptr, 0u, nullptr, 1u, &initBar);
    g_cloudReflDomeLayoutReady = true;
    g_cloudReflDomeNeedsFullRebuild.store(true, std::memory_order_relaxed);
  }

  const bool skyReady = (g_skyScatteringView != VK_NULL_HANDLE &&
                         g_skyAtmosphereSampler != VK_NULL_HANDLE &&
                         g_skyScatteringLayout == VK_IMAGE_LAYOUT_GENERAL &&
                         g_hilTransmittanceView != VK_NULL_HANDLE &&
                         g_hilLutSampler != VK_NULL_HANDLE);
  if (!skyReady) {
    return 0u;
  }
  if (g_cloudReflDomeSkyBoundView != g_skyScatteringView) {
    VkDescriptorImageInfo sInfo{g_skyAtmosphereSampler, g_skyScatteringView,
                                VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo tInfo{g_hilLutSampler, g_hilTransmittanceView,
                                VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[2]{};
    w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            nullptr,
            g_cloudReflDomeSet,
            4u,
            0u,
            1u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            &sInfo,
            nullptr,
            nullptr};
    w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            nullptr,
            g_cloudReflDomeSet,
            5u,
            0u,
            1u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            &tInfo,
            nullptr,
            nullptr};
    vkUpdateDescriptorSets(g_device, 2u, w, 0u, nullptr);
    g_cloudReflDomeSkyBoundView = g_skyScatteringView;
    g_cloudReflDomeNeedsFullRebuild.store(true, std::memory_order_relaxed);
  }

  const float camX = g_cameraUboHost.viewInverse[12];
  const float camY = g_cameraUboHost.viewInverse[13];
  const float camZ = g_cameraUboHost.viewInverse[14];
  const float dx = camX - g_cloudReflDomeLastCamX;
  const float dy = camY - g_cloudReflDomeLastCamY;
  const float dz = camZ - g_cloudReflDomeLastCamZ;
  const float camDist2 = dx * dx + dy * dy + dz * dz;
  const float dayTime = g_cameraUboHost.historyParamsPadding1;
  // 2026-12-13 R10-3: 高空飞越云层时 32m(1024) 门槛每 1 秒即重触发 4 帧扫频，
  // 云底距相机数百米，放宽至 96m(9216) 消除飞行期 rtpipe 0.55ms 稳态开销。回退：置 false。
  constexpr bool kCloudReflDomeDistR10Opt = true;
  constexpr float kCloudReflDomeBigJumpDistSq =
      kCloudReflDomeDistR10Opt ? 9216.0f : 1024.0f;
  const bool bigJump = (camDist2 > kCloudReflDomeBigJumpDistSq) ||
                       (std::abs(dayTime - g_cloudReflDomeLastSunY) > 0.012f);
  const bool hardRebuild = g_cloudReflDomeNeedsFullRebuild.exchange(
      false, std::memory_order_relaxed);
  const bool fullRebuild =
      hardRebuild || (!kCloudReflDomeBigJumpSweepR9 && bigJump);

  if (kCloudReflDomeBigJumpSweepR9 && !hardRebuild && bigJump) {
    g_cloudReflDomeFastSweepRemaining = 4u;
    g_cloudReflDomeSliceIdx = 0u;
    g_cloudReflDomeLastCamX = camX;
    g_cloudReflDomeLastCamY = camY;
    g_cloudReflDomeLastCamZ = camZ;
    g_cloudReflDomeLastSunY = dayTime;
  }

  const bool inFastSweep =
      kCloudReflDomeBigJumpSweepR9 && !fullRebuild &&
      (g_cloudReflDomeFastSweepRemaining > 0u);

  CloudReflDomePush push{};
  if (fullRebuild) {
    push.rowStart = 0u;
    push.rowCount = NC_REFL_DOME_SIZE;
    g_cloudReflDomeSliceIdx = 0u;
    g_cloudReflDomeFastSweepRemaining = 0u;
    g_cloudReflDomeLastCamX = camX;
    g_cloudReflDomeLastCamY = camY;
    g_cloudReflDomeLastCamZ = camZ;
    g_cloudReflDomeLastSunY = dayTime;
  } else if (inFastSweep) {
    // 2026-12-13 R9-1a: 4 帧扫频完成 384 行（96 行/帧），峰值降至 1/4。
    const uint32_t sweepIdx = 4u - g_cloudReflDomeFastSweepRemaining;
    push.rowCount = NC_REFL_DOME_SIZE / 4u;
    push.rowStart = sweepIdx * push.rowCount;
    --g_cloudReflDomeFastSweepRemaining;
  } else {
    // March one phase of 8-row workgroups, resolve all directions every frame.
    push.rowCount = NC_REFL_DOME_SIZE;
    push.phase = g_cloudReflDomeSliceIdx;
    push.phaseCount = NC_DOME_PHASES;
    g_cloudReflDomeSliceIdx = (push.phase + 1u) % NC_DOME_PHASES;
  }

  VkImageMemoryBarrier preBar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  preBar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  preBar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  preBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  preBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  preBar.image = g_cloudReflDomeImage;
  preBar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, NC_DOME_LAYERS};
  preBar.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  preBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 1u, &preBar);

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    g_cloudReflDomePipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_cloudReflDomePipelineLayout, 0u, 1u,
                          &g_cloudReflDomeSet, 0u, nullptr);
  vkCmdPushConstants(cmd, g_cloudReflDomePipelineLayout,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(push), &push);
  vkCmdDispatch(cmd, (NC_REFL_DOME_SIZE + 7u) / 8u, (push.rowCount + 7u) / 8u,
                1u);

  const bool runGiDomeFilter =
      g_cloudGiDomeFilterPipeline != VK_NULL_HANDLE &&
      g_cloudGiDomeFilterSet != VK_NULL_HANDLE;

  if (runGiDomeFilter) {
    VkImageMemoryBarrier mip0ToFilter = preBar;
    mip0ToFilter.subresourceRange.layerCount = 1u;
    mip0ToFilter.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mip0ToFilter.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    VkImageMemoryBarrier mip3Pre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    mip3Pre.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    mip3Pre.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    mip3Pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    mip3Pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    mip3Pre.image = g_cloudReflDomeImage;
    mip3Pre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 3u, 1u, 0u, 1u};
    mip3Pre.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    mip3Pre.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;

    VkImageMemoryBarrier filterInBars[2] = {mip0ToFilter, mip3Pre};
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 2u, filterInBars);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                      g_cloudGiDomeFilterPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            g_cloudGiDomeFilterPipelineLayout, 0u, 1u,
                            &g_cloudGiDomeFilterSet, 0u, nullptr);
    vkCmdDispatch(cmd, (NC_GI_DOME_SIZE + 7u) / 8u, (NC_GI_DOME_SIZE + 7u) / 8u,
                  1u);

    if (!deferFinalBarrier) {
      VkImageMemoryBarrier outBars[2] = {mip0ToFilter, mip3Pre};
      outBars[1].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      outBars[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0u, 0u, nullptr, 0u, nullptr, 2u, outBars);
    }
    return 3u; // bit0 = mip0 written, bit1 = mip3 written
  }

  if (!deferFinalBarrier) {
    preBar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    preBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0u, 0u, nullptr, 0u, nullptr, 1u, &preBar);
  }
  return 1u; // bit0 = mip0 written
}

void recordCloudReflDome(VkCommandBuffer cmd) {
  recordCloudReflDomeInternal(cmd, false);
}
} // namespace

void initCloudNeuralRtResources() {
  const bool mapOk = createCloudNcMapPass();
  const bool msOk = createCloudMsCachePass();
  const bool shadowOk = createCloudShadowPass();
  const bool domeOk = createCloudReflDomePass();

  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE) {
    RTLog("[CLOUD RT] skip descriptor bind (g_rayTracingDescriptorSet null)");
    return;
  }

  struct SlotBinding {
    uint32_t binding;
    VkImageView view;
    VkSampler sampler;
    VkImageLayout layout;
  };
  const SlotBinding slots[6] = {
      {38u, g_cloudV4BaseView, g_cloudV4BaseSampler,
       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      {39u, g_cloudV4WorleyView, g_cloudV4WorleySampler,
       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      {103u, g_cloudV4AtlasView, g_cloudV4AtlasSampler,
       VK_IMAGE_LAYOUT_GENERAL},
      {104u, domeOk ? g_cloudReflDomeView : g_cloudMsCacheView,
       domeOk ? g_cloudReflDomeSampler : g_cloudMsCacheSampler,
       VK_IMAGE_LAYOUT_GENERAL},
      {105u, g_cloudFroxel1View, g_cloudMsCacheSampler,
       VK_IMAGE_LAYOUT_GENERAL},
      {106u, g_cloudShadowView, g_cloudShadowSampler, VK_IMAGE_LAYOUT_GENERAL}};

  VkDescriptorImageInfo infos[6]{};
  VkWriteDescriptorSet writes[6]{};
  uint32_t writeCount = 0u;
  for (const SlotBinding &s : slots) {
    if (s.view == VK_NULL_HANDLE || s.sampler == VK_NULL_HANDLE) {
      continue;
    }
    infos[writeCount] = {s.sampler, s.view, s.layout};
    writes[writeCount] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          g_rayTracingDescriptorSet,
                          s.binding,
                          0u,
                          1u,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          &infos[writeCount],
                          nullptr,
                          nullptr};
    ++writeCount;
  }
  if (writeCount > 0u) {
    vkUpdateDescriptorSets(g_device, writeCount, writes, 0u, nullptr);
  }
  RTLog(std::string("[CLOUD RT] v13 RT descriptors bound=") +
        std::to_string(writeCount) + "/6 map=" + (mapOk ? "1" : "0") +
        " ms=" + (msOk ? "1" : "0") + " shadow=" + (shadowOk ? "1" : "0") +
        " dome=" + (domeOk ? "1" : "0"));
}

bool getCloudReflDomeSamplerView(VkSampler &outSampler, VkImageView &outView) {
  if (!g_cloudReflDomeLayoutReady ||
      g_cloudReflDomeSampler == VK_NULL_HANDLE ||
      g_cloudReflDomeView == VK_NULL_HANDLE) {
    outSampler = VK_NULL_HANDLE;
    outView = VK_NULL_HANDLE;
    return false;
  }
  outSampler = g_cloudReflDomeSampler;
  outView = g_cloudReflDomeView;
  return true;
}

void destroyCloudNeuralRtResources() {
  destroyCloudNcPasses();
  g_cloudPrepassDoneFrame = UINT64_MAX;
  g_cloudShadowLightBoundSet = VK_NULL_HANDLE;
  g_cloudShadowLightBoundGen = 0u;
}

// 2026-12-26 (§149A): Overlap recordCloudPrepassForRt (0.50ms avg / 1.93ms peak in City)
// with K1-Primary whenever rain is outside the light-rain rainbow window (0.06, 0.46) where
// rt_test.rmiss:707 reads cloudReflDome on primary sky rays. Trailing barrier folds into k1GlassBarrier.
// Rollback: set kCLOUD_PREPASS_K1_OVERLAP_OPT = false.
static constexpr bool kCLOUD_PREPASS_K1_OVERLAP_OPT = true;
static bool g_cloudPrepassDeferredToK1 = false;

static void recordCloudPrepassForRtImpl(VkCommandBuffer cmd, bool deferTailBarrier) {
  if (cmd == VK_NULL_HANDLE) {
    return;
  }

  static const bool skipWhenOff = []() {
    const char *raw = std::getenv("ORION_CLOUD_SKIP_WHEN_OFF");
    return !(raw != nullptr && raw[0] == '0');
  }();
  const bool cloudActive =
      !(skipWhenOff && !g_cloudEnabled.load()) && !g_sceneSkipCloudPrepassThisFrame;

  syncCloudShadowDescriptors();
  syncCloudMsCacheDescriptor();

  if (cloudActive) {
    {
      ScopedVkDebugLabel cloudMapLabel(cmd, "Clouds-Map");
      recordCloudNcMap(cmd);
    }
    {
      ScopedVkDebugLabel cloudMsCacheLabel(cmd, "Clouds-MsCache");
      recordCloudNcMsCache(cmd);
    }
    {
      ScopedVkDebugLabel cloudV10ShadowLabel(cmd, "Clouds-V10ShadowCache");
      recordCloudV10ShadowCache(cmd);
    }
    uint32_t domeWrittenMask = 0u;
    bool shadowWritten = false;
    {
      ScopedVkDebugLabel cloudDomeLabel(cmd, "Clouds-ReflDome");
      domeWrittenMask = recordCloudReflDomeInternal(cmd, true);
    }
    {
      ScopedVkDebugLabel cloudShadowLabel(cmd, "Clouds-Shadow");
      shadowWritten = recordCloudShadowMapInternal(cmd, true);
    }
    if (!deferTailBarrier && (domeWrittenMask != 0u || shadowWritten)) {
      VkImageMemoryBarrier tailBars[3]{};
      uint32_t tailCount = 0u;
      auto pushTail = [&](VkImage img, uint32_t baseMip) {
        VkImageMemoryBarrier &b = tailBars[tailCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, baseMip, 1u, 0u, 1u};
      };
      if ((domeWrittenMask & 1u) != 0u && g_cloudReflDomeImage != VK_NULL_HANDLE) {
        pushTail(g_cloudReflDomeImage, 0u);
      }
      if ((domeWrittenMask & 2u) != 0u && g_cloudReflDomeImage != VK_NULL_HANDLE) {
        pushTail(g_cloudReflDomeImage, 3u);
      }
      if (shadowWritten && g_cloudShadowImage != VK_NULL_HANDLE) {
        pushTail(g_cloudShadowImage, 0u);
      }
      if (tailCount > 0u) {
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                 VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                             0u, 0u, nullptr, 0u, nullptr, tailCount, tailBars);
      }
    }
    g_cloudPrepassDoneFrame = g_perfL10FrameSerial;
    return;
  }

  if (!g_cloudShadowLayoutReady && g_cloudShadowImage != VK_NULL_HANDLE) {
    VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = g_cloudShadowImage;
    bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    bar.srcAccessMask = 0u;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                         nullptr, 1u, &bar);

    const VkClearColorValue clearOne{{1.0f, 0.0f, 0.0f, 1.0f}};
    vkCmdClearColorImage(cmd, g_cloudShadowImage, VK_IMAGE_LAYOUT_GENERAL,
                         &clearOne, 1u, &bar.subresourceRange);

    bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                         0u, 0u, nullptr, 0u, nullptr, 1u, &bar);
    g_cloudShadowLayoutReady = true;
  }

  if (!g_cloudReflDomeLayoutReady && g_cloudReflDomeImage != VK_NULL_HANDLE) {
    VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = g_cloudReflDomeImage;
    bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, NC_REFL_DOME_MIPS,
                            0u, NC_DOME_LAYERS};
    bar.srcAccessMask = 0u;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                         nullptr, 1u, &bar);

    const VkClearColorValue clearDome{{0.0f, 0.0f, 0.0f, 1.0f}};
    vkCmdClearColorImage(cmd, g_cloudReflDomeImage, VK_IMAGE_LAYOUT_GENERAL,
                         &clearDome, 1u, &bar.subresourceRange);

    bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                         0u, 0u, nullptr, 0u, nullptr, 1u, &bar);
    g_cloudReflDomeLayoutReady = true;
  }

  if (!g_cloudMsCacheLayoutReady && g_cloudMsCacheImage != VK_NULL_HANDLE &&
      g_cloudFroxel1Image != VK_NULL_HANDLE) {
    VkImageMemoryBarrier bars[2]{};
    for (uint32_t i = 0u; i < 2u; ++i) {
      bars[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      bars[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      bars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
      bars[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      bars[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      bars[i].image = (i == 0u) ? g_cloudMsCacheImage : g_cloudFroxel1Image;
      bars[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      bars[i].srcAccessMask = 0u;
      bars[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                         nullptr, 2u, bars);

    const VkClearColorValue clearNeutral{{1.0f, 0.0f, 0.0f, 0.0f}};
    vkCmdClearColorImage(cmd, g_cloudMsCacheImage, VK_IMAGE_LAYOUT_GENERAL,
                         &clearNeutral, 1u, &bars[0].subresourceRange);
    vkCmdClearColorImage(cmd, g_cloudFroxel1Image, VK_IMAGE_LAYOUT_GENERAL,
                         &clearNeutral, 1u, &bars[1].subresourceRange);

    for (uint32_t i = 0u; i < 2u; ++i) {
      bars[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      bars[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      bars[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                         0u, 0u, nullptr, 0u, nullptr, 2u, bars);
    g_cloudMsCacheLayoutReady = true;
  }
}

void recordCloudPrepassForRt(VkCommandBuffer cmd) {
  recordCloudPrepassForRtImpl(cmd, false);
}

void prepareCloudPrepassForRt(VkCommandBuffer cmd) {
  if (cmd == VK_NULL_HANDLE) {
    g_cloudPrepassDeferredToK1 = false;
    return;
  }
  syncCloudShadowDescriptors();
  syncCloudMsCacheDescriptor();
  const float rain = g_cameraUboHost.weatherParams[0];
  const bool k1ReadsReflDome = (rain > 0.06f && rain < 0.46f);
  if (kCLOUD_PREPASS_K1_OVERLAP_OPT && !k1ReadsReflDome) {
    g_cloudPrepassDeferredToK1 = true;
    return;
  }
  g_cloudPrepassDeferredToK1 = false;
  recordCloudPrepassForRtImpl(cmd, false);
}

bool recordDeferredCloudPrepassForRt(VkCommandBuffer cmd) {
  if (!g_cloudPrepassDeferredToK1) {
    return false;
  }
  g_cloudPrepassDeferredToK1 = false;
  ScopedVkDebugLabel cloudPrepassLabel(cmd, "Clouds-Prepass-RT(K1Overlap)");
  recordCloudPrepassForRtImpl(cmd, true);
  return true;
}

void flushDeferredCloudPrepassForRt(VkCommandBuffer cmd) {
  if (!g_cloudPrepassDeferredToK1) {
    return;
  }
  g_cloudPrepassDeferredToK1 = false;
  ScopedVkDebugLabel cloudPrepassLabel(cmd, "Clouds-Prepass-RT(Fallback)");
  recordCloudPrepassForRtImpl(cmd, false);
}

CloudFogWaveOverlapContext g_cloudFogWaveCtx{};
// 2026-12-21 重型架构优化：RT + Cloud/Fog 并发波次图（零额外队列、100% Streamline 安全、逐位无损）
//   Wave 1: K2-SunB ∥ K2-Loc-Glossy ∥ SHaRC-Update ∥ Clouds-March ∥ Fog-Froxel-Density
//   Wave 2: K2-Loc-NEE ∥ ReSTIR-Carry ∥ SHaRC-Resolve ∥ Clouds-Resolve ∥ Fog-Froxel-Light
//   Wave 3: K2-I-Trace ∥ ReSTIR-Spatial/Caustic ∥ Fog-Froxel-Composite
//   Post-Compose: 仅执行 Clouds-Composite (0.13ms) + Fog-Screen-Apply
// 回退：置 false 逐位回到串行 recordVolumetricClouds。
static constexpr bool kCLOUD_FOG_K2_WAVE_OVERLAP_OPT = true;

static constexpr bool kCLOUD_PREPASS_K1_GLASS_OVERLAP_OPT = true;
static uint64_t s_cloudFogK1PrepassFrame = UINT64_MAX;

static void syncCloudRenderSetTlasDescriptor() {
  if (g_tlas == VK_NULL_HANDLE || g_volumetricCloudRenderSet == VK_NULL_HANDLE) {
    return;
  }
  static VkAccelerationStructureKHR s_fogTlasBound = VK_NULL_HANDLE;
  static VkDescriptorSet s_fogTlasBoundSet = VK_NULL_HANDLE;
  static uint64_t s_fogTlasBoundGen = 0u;
  if (s_fogTlasBound != g_tlas ||
      s_fogTlasBoundSet != g_volumetricCloudRenderSet ||
      (kCLOUD_DESCRIPTOR_GENERATION_GUARD &&
       s_fogTlasBoundGen != g_volumetricCloudSetGeneration)) {
    VkAccelerationStructureKHR tlasHandle = g_tlas;
    VkWriteDescriptorSetAccelerationStructureKHR tlasInfo{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    tlasInfo.accelerationStructureCount = 1u;
    tlasInfo.pAccelerationStructures = &tlasHandle;

    VkWriteDescriptorSet tlasWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    tlasWrite.dstSet = g_volumetricCloudRenderSet;
    tlasWrite.dstBinding = 16u;
    tlasWrite.descriptorCount = 1u;
    tlasWrite.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    tlasWrite.pNext = &tlasInfo;
    vkUpdateDescriptorSets(g_device, 1u, &tlasWrite, 0u, nullptr);

    s_fogTlasBound = g_tlas;
    s_fogTlasBoundSet = g_volumetricCloudRenderSet;
    s_fogTlasBoundGen = g_volumetricCloudSetGeneration;
    RTLogFlushed("[FOG RAY] TLAS bound (frame-level) gen=" +
                 std::to_string(s_fogTlasBoundGen));
  }
}

// 2026-12-25 (§142B): 室内/云关闭（g_sceneSkipCloudScreenThisFrame 或 g_cloudEnabled=false）
// 时仍允许 Fog-Froxel (Density / Light / Composite) 与 K2 Wave 1-3 并发，消除室内退回串行
// recordFogFroxelPasses() 导致 foglight 从 0.35ms 飙升至 2.83ms 的回归（100% 逐位无损）。
static constexpr bool kFOG_ONLY_WAVE_OVERLAP_OPT = true;

void recordCloudFogPrepassesForK1(VkCommandBuffer cmd) {
  if (!kCLOUD_PREPASS_K1_GLASS_OVERLAP_OPT || cmd == VK_NULL_HANDLE ||
      g_tlas == VK_NULL_HANDLE) return;

  static const bool skipWhenOff = []() {
    const char *raw = std::getenv("ORION_CLOUD_SKIP_WHEN_OFF");
    return !(raw != nullptr && raw[0] == '0');
  }();
  const bool cloudActive =
      !(skipWhenOff && !g_cloudEnabled.load()) && !g_sceneSkipCloudScreenThisFrame;
  const bool fogActive = kFOG_ONLY_WAVE_OVERLAP_OPT && airVolumetricFogOrGodRayActive();
  if (!cloudActive && !fogActive) {
    return;
  }

  if (g_dlssDepthImage == VK_NULL_HANDLE ||
      g_fogFroxelHistoryNeedsClear.load(std::memory_order_relaxed)) {
    return;
  }

  if (cloudActive) {
    if (g_volumetricCloudRenderPipelineV3 == VK_NULL_HANDLE ||
        g_volumetricCloudResolvePipeline == VK_NULL_HANDLE ||
        g_volumetricCloudCompositePipeline == VK_NULL_HANDLE ||
        g_volumetricCloudImage == VK_NULL_HANDLE ||
        g_volumetricCloudDepthImage == VK_NULL_HANDLE ||
        g_volumetricCloudResolvedImage == VK_NULL_HANDLE ||
        g_volumetricCloudResolvedDepthImage == VK_NULL_HANDLE ||
        g_volumetricCloudHistoryNeedsClear.load(std::memory_order_relaxed) ||
        g_volumetricCloudLayout != VK_IMAGE_LAYOUT_GENERAL ||
        g_volumetricCloudDepthLayout != VK_IMAGE_LAYOUT_GENERAL ||
        g_volumetricCloudResolvedLayout != VK_IMAGE_LAYOUT_GENERAL ||
        g_volumetricCloudResolvedDepthLayout != VK_IMAGE_LAYOUT_GENERAL ||
        g_volumetricCloudHistoryLayout != VK_IMAGE_LAYOUT_GENERAL ||
        g_volumetricCloudHistoryDepthLayout != VK_IMAGE_LAYOUT_GENERAL) {
      return;
    }
  } else {
    if (g_fogFroxelDensityPipeline == VK_NULL_HANDLE ||
        g_fogFroxelLightPipeline == VK_NULL_HANDLE ||
        g_fogFroxelCompositePipeline == VK_NULL_HANDLE ||
        g_volumetricCloudRenderSet == VK_NULL_HANDLE ||
        g_fogFroxelWidth == 0u || g_fogFroxelHeight == 0u) {
      return;
    }
  }

  maybeHotReloadVolumetricCloudShaders();
  syncCloudRenderSetTlasDescriptor();

  updateCloudLocalLightDescriptors();
  syncCloudSkyLutDescriptor();

  if (cloudActive && !g_sceneSkipCloudPrepassThisFrame &&
      g_cloudPrepassDoneFrame != g_perfL10FrameSerial) {
    {
      ScopedVkDebugLabel cloudMapLabel(cmd, "Clouds-Map");
      recordCloudNcMap(cmd);
    }
    {
      ScopedVkDebugLabel cloudMsCacheLabel(cmd, "Clouds-MsCache");
      recordCloudNcMsCache(cmd);
    }
    {
      ScopedVkDebugLabel cloudV10ShadowLabel(cmd, "Clouds-V10ShadowCache");
      recordCloudV10ShadowCache(cmd);
    }
    ScopedVkDebugLabel cloudShadowLabel(cmd, "Clouds-Shadow");
    recordCloudShadowMap(cmd);
    g_cloudPrepassDoneFrame = g_perfL10FrameSerial;
  }

  recordTerrainHeightMap(cmd);
  recordSunVisibilityVolume(cmd);
  recordSunShadowMap(cmd);
  s_cloudFogK1PrepassFrame = g_perfL10FrameSerial;
}

bool prepareCloudFogWaveOverlap(VkCommandBuffer cmd, CloudFogWaveOverlapContext &ctx) {
  ctx = {};
  if (!kCLOUD_FOG_K2_WAVE_OVERLAP_OPT || cmd == VK_NULL_HANDLE ||
      g_tlas == VK_NULL_HANDLE || g_dlssDepthImage == VK_NULL_HANDLE) {
    return false;
  }

  static const bool skipWhenOff = []() {
    const char *raw = std::getenv("ORION_CLOUD_SKIP_WHEN_OFF");
    return !(raw != nullptr && raw[0] == '0');
  }();
  const bool cloudActive =
      !(skipWhenOff && !g_cloudEnabled.load()) && !g_sceneSkipCloudScreenThisFrame;
  const bool fogActive = airVolumetricFogOrGodRayActive();

  const bool canOverlapCloud =
      cloudActive &&
      g_volumetricCloudRenderPipelineV3 != VK_NULL_HANDLE &&
      g_volumetricCloudResolvePipeline != VK_NULL_HANDLE &&
      g_volumetricCloudCompositePipeline != VK_NULL_HANDLE &&
      g_volumetricCloudImage != VK_NULL_HANDLE &&
      g_volumetricCloudDepthImage != VK_NULL_HANDLE &&
      g_volumetricCloudResolvedImage != VK_NULL_HANDLE &&
      g_volumetricCloudResolvedDepthImage != VK_NULL_HANDLE &&
      !g_volumetricCloudHistoryNeedsClear.load(std::memory_order_relaxed) &&
      !g_fogFroxelHistoryNeedsClear.load(std::memory_order_relaxed) &&
      g_volumetricCloudLayout == VK_IMAGE_LAYOUT_GENERAL &&
      g_volumetricCloudDepthLayout == VK_IMAGE_LAYOUT_GENERAL &&
      g_volumetricCloudResolvedLayout == VK_IMAGE_LAYOUT_GENERAL &&
      g_volumetricCloudResolvedDepthLayout == VK_IMAGE_LAYOUT_GENERAL &&
      g_volumetricCloudHistoryLayout == VK_IMAGE_LAYOUT_GENERAL &&
      g_volumetricCloudHistoryDepthLayout == VK_IMAGE_LAYOUT_GENERAL;

  const uint32_t fogFroxelW = g_fogFroxelWidth;
  const uint32_t fogFroxelH = g_fogFroxelHeight;
  const bool canOverlapFog =
      fogActive &&
      (canOverlapCloud || (!cloudActive && kFOG_ONLY_WAVE_OVERLAP_OPT)) &&
      !g_fogFroxelHistoryNeedsClear.load(std::memory_order_relaxed) &&
      g_fogFroxelDensityPipeline != VK_NULL_HANDLE &&
      g_fogFroxelLightPipeline != VK_NULL_HANDLE &&
      g_fogFroxelCompositePipeline != VK_NULL_HANDLE &&
      g_fogFroxelDensityPipelineLayout != VK_NULL_HANDLE &&
      g_fogFroxelLightPipelineLayout != VK_NULL_HANDLE &&
      g_fogFroxelCompositePipelineLayout != VK_NULL_HANDLE &&
      g_fogFroxelDensityView != VK_NULL_HANDLE &&
      g_fogFroxelShadowView != VK_NULL_HANDLE &&
      g_fogFroxelLightHistoryView != VK_NULL_HANDLE &&
      g_fogFroxelIntegratedView != VK_NULL_HANDLE &&
      fogFroxelW > 0u && fogFroxelH > 0u &&
      g_volumetricCloudRenderSet != VK_NULL_HANDLE;

  if (!canOverlapCloud && !canOverlapFog) {
    return false;
  }

  const bool prepassesDoneInK1 =
      (s_cloudFogK1PrepassFrame == g_perfL10FrameSerial);
  if (!prepassesDoneInK1) {
    maybeHotReloadVolumetricCloudShaders();
    syncCloudRenderSetTlasDescriptor();

    updateCloudLocalLightDescriptors();
    syncCloudSkyLutDescriptor();

    if (canOverlapCloud && !g_sceneSkipCloudPrepassThisFrame &&
        g_cloudPrepassDoneFrame != g_perfL10FrameSerial) {
      {
        ScopedVkDebugLabel cloudMapLabel(cmd, "Clouds-Map");
        recordCloudNcMap(cmd);
      }
      {
        ScopedVkDebugLabel cloudMsCacheLabel(cmd, "Clouds-MsCache");
        recordCloudNcMsCache(cmd);
      }
      {
        ScopedVkDebugLabel cloudV10ShadowLabel(cmd, "Clouds-V10ShadowCache");
        recordCloudV10ShadowCache(cmd);
      }
      ScopedVkDebugLabel cloudShadowLabel(cmd, "Clouds-Shadow");
      recordCloudShadowMap(cmd);
      g_cloudPrepassDoneFrame = g_perfL10FrameSerial;
    }

    recordTerrainHeightMap(cmd);
    recordSunVisibilityVolume(cmd);
    recordSunShadowMap(cmd);
  }

  bool useAltSlot = false;
  VkImage curResImg = VK_NULL_HANDLE;
  VkImage curResDepthImg = VK_NULL_HANDLE;
  if (canOverlapCloud) {
    if (g_volumetricCloudResolveSetAlt != VK_NULL_HANDLE &&
        g_volumetricCloudCompositeSetAlt != VK_NULL_HANDLE) {
      g_cloudPingPongSlot ^= 1u;
    }
    useAltSlot = ((g_cloudPingPongSlot & 1u) != 0u) &&
                 (g_volumetricCloudResolveSetAlt != VK_NULL_HANDLE) &&
                 (g_volumetricCloudCompositeSetAlt != VK_NULL_HANDLE);
    curResImg = useAltSlot ? g_volumetricCloudHistoryImage
                           : g_volumetricCloudResolvedImage;
    curResDepthImg = useAltSlot ? g_volumetricCloudHistoryDepthImage
                                : g_volumetricCloudResolvedDepthImage;
  }

  VkImageMemoryBarrier preBars[8]{};
  uint32_t barCnt = 0u;
  auto pushImgBar = [&](VkImage img, VkImageLayout oldL, VkAccessFlags srcA,
                        VkAccessFlags dstA) {
    VkImageMemoryBarrier &b = preBars[barCnt++];
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = oldL;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.srcAccessMask = srcA;
    b.dstAccessMask = dstA;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
  };
  pushImgBar(g_dlssDepthImage, VK_IMAGE_LAYOUT_GENERAL,
             VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
  if (canOverlapCloud) {
    pushImgBar(g_volumetricCloudImage, VK_IMAGE_LAYOUT_GENERAL,
               VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    pushImgBar(g_volumetricCloudDepthImage, VK_IMAGE_LAYOUT_GENERAL,
               VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    pushImgBar(curResImg, VK_IMAGE_LAYOUT_GENERAL,
               VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    pushImgBar(curResDepthImg, VK_IMAGE_LAYOUT_GENERAL,
               VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
  }

  const float fogMaxDist = effectiveFogFroxelMaxDistance();
  if (canOverlapFog) {
    fogProbeLog();
    if (kCLOUD_DESCRIPTOR_GENERATION_GUARD) {
      syncFogRenderTargets();
    }
    pushImgBar(g_fogFroxelDensityImage, VK_IMAGE_LAYOUT_UNDEFINED, 0u,
               VK_ACCESS_SHADER_WRITE_BIT);
    pushImgBar(g_fogFroxelShadowImage, VK_IMAGE_LAYOUT_UNDEFINED, 0u,
               VK_ACCESS_SHADER_WRITE_BIT);
    pushImgBar(g_fogFroxelIntegratedImage, VK_IMAGE_LAYOUT_UNDEFINED, 0u,
               VK_ACCESS_SHADER_WRITE_BIT);
  }

  VkMemoryBarrier asBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  asBar.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
  asBar.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
  vkCmdPipelineBarrier(
      cmd,
      VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
          VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u, &asBar, 0u, nullptr,
      barCnt, preBars);

  ctx.active = true;
  ctx.cloudOverlapped = canOverlapCloud;
  ctx.fogOverlapped = canOverlapFog;
  ctx.fogHistoryValid = true;
  ctx.useAltSlot = useAltSlot;
  ctx.cloudShiftToWave2 = false;
  ctx.fogFroxelW = fogFroxelW;
  ctx.fogFroxelH = fogFroxelH;
  ctx.fogMaxDist = fogMaxDist;
  ctx.netherFog = netherFogSnapshot.load();
  ctx.frameSerial = g_perfL10FrameSerial;
  ctx.curResImg = curResImg;
  ctx.curResDepthImg = curResDepthImg;
  return true;
}

static void dispatchOverlappedCloudMarch(VkCommandBuffer cmd,
                                         const char *label) {
  ScopedVkDebugLabel cloudMarchLabel(cmd, label);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    g_volumetricCloudRenderPipelineV3);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_volumetricCloudRenderPipelineLayout, 0u, 1u,
                          &g_volumetricCloudRenderSet, 0u, nullptr);
  const uint32_t temporalMode = g_cloudTemporalMode.load();
  const uint32_t marchWidth = (temporalMode >= 1u)
                                  ? (g_volumetricCloudWidth + 1u) / 2u
                                  : g_volumetricCloudWidth;
  const uint32_t marchHeight = (temporalMode >= 2u)
                                   ? (g_volumetricCloudHeight + 1u) / 2u
                                   : g_volumetricCloudHeight;
  CloudGpuSpan span(s_cloudMarchTimer,cmd,"march-wave");
  vkCmdDispatch(cmd, (marchWidth + 7u) / 8u, (marchHeight + 7u) / 8u, 1u);
}

static void dispatchOverlappedCloudResolve(VkCommandBuffer cmd,
                                           const CloudFogWaveOverlapContext &ctx,
                                           const char *label) {
  ScopedVkDebugLabel cloudResolveLabel(cmd, label);
  VkDescriptorSet activeResolveSet = ctx.useAltSlot
                                         ? g_volumetricCloudResolveSetAlt
                                         : g_volumetricCloudResolveSet;
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    g_volumetricCloudResolvePipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_volumetricCloudResolvePipelineLayout, 0u, 1u,
                          &activeResolveSet, 0u, nullptr);
  pushFlashHistory16(cmd);
  CloudGpuSpan span(s_cloudResolveTimer,cmd,"resolve-wave");
  vkCmdDispatch(cmd, (g_volumetricCloudWidth + 7u) / 8u,
                (g_volumetricCloudHeight + 7u) / 8u, 1u);
}

void recordCloudFogWave1(VkCommandBuffer cmd, CloudFogWaveOverlapContext &ctx) {
  if (!ctx.active || cmd == VK_NULL_HANDLE) {
    return;
  }
  if (ctx.cloudOverlapped && !ctx.cloudShiftToWave2) {
    dispatchOverlappedCloudMarch(cmd, "Clouds-March(Wave1)");
  }
  if (ctx.fogOverlapped) {
    ScopedVkDebugLabel fogDenLabel(cmd, "Fog-Froxel-Density(Wave1)");
    const float rainBank = recordRainGround(cmd);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                      g_fogFroxelDensityPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            g_fogFroxelDensityPipelineLayout, 0u, 1u,
                            &g_volumetricCloudRenderSet, 0u, nullptr);
    const float densityPush[4] = {float(FOG_FROXEL_DEPTH), ctx.fogMaxDist,
                                  rainBank, float(ctx.netherFog & 0xffffffu)};
    vkCmdPushConstants(cmd, g_fogFroxelDensityPipelineLayout,
                       VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(densityPush),
                       densityPush);
    vkCmdDispatch(cmd, (ctx.fogFroxelW + 3u) / 4u, (ctx.fogFroxelH + 3u) / 4u,
                  (FOG_FROXEL_DEPTH + 3u) / 4u);
  }
}

void recordCloudFogWave1To2Barrier(VkCommandBuffer cmd,
                                   const CloudFogWaveOverlapContext &ctx) {
  if (!ctx.active || cmd == VK_NULL_HANDLE) {
    return;
  }
  VkImageMemoryBarrier bars[3]{};
  uint32_t cnt = 0u;
  auto pushBar = [&](VkImage img) {
    VkImageMemoryBarrier &b = bars[cnt++];
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    b.image = img;
  };
  if (ctx.cloudOverlapped && !ctx.cloudShiftToWave2) {
    pushBar(g_volumetricCloudImage);
    pushBar(g_volumetricCloudDepthImage);
  }
  if (ctx.fogOverlapped) {
    pushBar(g_fogFroxelDensityImage);
  }
  if (cnt > 0u) {
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, cnt, bars);
  }
}

void recordCloudFogWave2(VkCommandBuffer cmd, CloudFogWaveOverlapContext &ctx) {
  if (!ctx.active || cmd == VK_NULL_HANDLE) {
    return;
  }
  if (ctx.cloudOverlapped) {
    if (ctx.cloudShiftToWave2) {
      dispatchOverlappedCloudMarch(cmd, "Clouds-March(Wave2)");
    } else {
      dispatchOverlappedCloudResolve(cmd, ctx, "Clouds-Resolve(Wave2)");
    }
  }
  if (ctx.fogOverlapped) {
    ScopedVkDebugLabel fogLitLabel(cmd, "Fog-Froxel-Light(Wave2)");
    void recordFogOnlineResidual(VkCommandBuffer cmd, float maxDistance);
    if (!g_sceneSkipCloudPrepassThisFrame) {
      recordFogOnlineResidual(cmd, ctx.fogMaxDist);
    }
    const float cloudShadowValid =
        (g_cloudEnabled.load() && !g_sceneSkipCloudPrepassThisFrame &&
         g_cloudShadowLayoutReady &&
         g_cloudShadowBoundSet == g_volumetricCloudRenderSet &&
         (!kCLOUD_DESCRIPTOR_GENERATION_GUARD ||
          g_cloudShadowBoundGen == g_volumetricCloudSetGeneration))
            ? 1.0f
            : 0.0f;
    const float fogLightFlagsW =
        cloudShadowValid + (g_sceneSkipCloudPrepassThisFrame ? 2.0f : 0.0f);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                      g_fogFroxelLightPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            g_fogFroxelLightPipelineLayout, 0u, 1u,
                            &g_volumetricCloudRenderSet, 0u, nullptr);
    float lightPush[4] = {float(FOG_FROXEL_DEPTH), ctx.fogMaxDist,
                                ctx.fogHistoryValid ? 1.0f : 0.0f,
                                fogLightFlagsW + 4.0f * float(ctx.netherFog >> 24)};
    prepareWorldFog(cmd, lightPush);
    vkCmdPushConstants(cmd, g_fogFroxelLightPipelineLayout,
                       VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(lightPush),
                       lightPush);
    vkCmdDispatch(cmd, (ctx.fogFroxelW + 3u) / 4u, (ctx.fogFroxelH + 3u) / 4u,
                  (FOG_FROXEL_DEPTH + 3u) / 4u);
  }
}

void recordCloudFogWave2To3Barrier(VkCommandBuffer cmd,
                                   const CloudFogWaveOverlapContext &ctx) {
  if (!ctx.active || cmd == VK_NULL_HANDLE) {
    return;
  }
  VkImageMemoryBarrier bars[4]{};
  uint32_t cnt = 0u;
  auto pushBar = [&](VkImage img, VkAccessFlags srcA, VkAccessFlags dstA) {
    VkImageMemoryBarrier &b = bars[cnt++];
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.srcAccessMask = srcA;
    b.dstAccessMask = dstA;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    b.image = img;
  };
  if (ctx.cloudOverlapped) {
    if (ctx.cloudShiftToWave2) {
      pushBar(g_volumetricCloudImage, VK_ACCESS_SHADER_WRITE_BIT,
              VK_ACCESS_SHADER_READ_BIT);
      pushBar(g_volumetricCloudDepthImage, VK_ACCESS_SHADER_WRITE_BIT,
              VK_ACCESS_SHADER_READ_BIT);
    } else {
      pushBar(ctx.curResImg, VK_ACCESS_SHADER_WRITE_BIT,
              VK_ACCESS_SHADER_READ_BIT);
      pushBar(ctx.curResDepthImg, VK_ACCESS_SHADER_WRITE_BIT,
              VK_ACCESS_SHADER_READ_BIT);
    }
  }
  VkPipelineStageFlags dstStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
  if (ctx.fogOverlapped) {
    pushBar(g_fogFroxelShadowImage, VK_ACCESS_SHADER_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT);
    pushBar(g_fogFroxelLightHistoryImage, VK_ACCESS_SHADER_READ_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT);
    dstStage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
  }
  if (cnt > 0u) {
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, dstStage, 0u,
                         0u, nullptr, 0u, nullptr, cnt, bars);
  }
}

void recordCloudFogWave3(VkCommandBuffer cmd, CloudFogWaveOverlapContext &ctx) {
  const bool doCloudResolveW3 = ctx.cloudOverlapped && ctx.cloudShiftToWave2;
  if (!ctx.active || (!ctx.fogOverlapped && !doCloudResolveW3) ||
      cmd == VK_NULL_HANDLE) {
    return;
  }
  if (doCloudResolveW3) {
    dispatchOverlappedCloudResolve(cmd, ctx, "Clouds-Resolve(Wave3)");
  }
  if (!ctx.fogOverlapped) {
    return;
  }
  ScopedVkDebugLabel fogCmpLabel(cmd, "Fog-Froxel-Composite(Wave3)");
  VkImageCopy copyRegion{};
  copyRegion.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
  copyRegion.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
  copyRegion.extent = {ctx.fogFroxelW, ctx.fogFroxelH, FOG_FROXEL_DEPTH};
  vkCmdCopyImage(cmd, g_fogFroxelShadowImage, VK_IMAGE_LAYOUT_GENERAL,
                 g_fogFroxelLightHistoryImage, VK_IMAGE_LAYOUT_GENERAL, 1u,
                 &copyRegion);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    g_fogFroxelCompositePipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_fogFroxelCompositePipelineLayout, 0u, 1u,
                          &g_volumetricCloudRenderSet, 0u, nullptr);
  const float compositePush[4] = {float(FOG_FROXEL_DEPTH), ctx.fogMaxDist, 0.0f,
                                  0.0f};
  vkCmdPushConstants(cmd, g_fogFroxelCompositePipelineLayout,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(compositePush),
                     compositePush);
  vkCmdDispatch(cmd, (ctx.fogFroxelW + 7u) / 8u, (ctx.fogFroxelH + 7u) / 8u,
                1u);
  g_fogFroxelFrameSerial = g_perfL10FrameSerial;
}

bool recordVolumetricClouds(VkCommandBuffer cmd) {
  // Cover skipped dispatches too. Every query in the active slot must be written once.
  const auto stampSkippedClouds = [cmd]() {
    if (cmd == VK_NULL_HANDLE) return;
    writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_SNEAR);
    writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_HEIGHT);
    writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_CLOUD_MARCH);
    writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_CLOUD_RESOLVE);
    writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_CLOUD_COMPOSITE);
  };
  // 闸门 ORION_CLOUD_SKIP_WHEN_OFF（默认开）：g_cloudEnabled=false 时跳过整条
  // 云链（云影图 / sunVis 体积 / 雾 froxel / march / resolve / 历史 copy /
  // 云合成）。 下游仍有两个消费者在云关闭后采样云图：AE 测光直方图（resolved.a
  // 判云/天空， rr_ae_histogram.comp:117-122）与 RR
  // guide-relax（resolved+depth，
  // rr_guide_relax.comp:107-116）。跳过链后这些图会停在上一帧旧内容，因此在
  // enabled→disabled 的那一帧补一次清空（只一次，不每帧清）：resolved 写成
  // {0,0,0,1}（a=1 = 透射率 1 = 无云，两处 shader 均据此判无云），depth 写成
  // {1000000,0,0,0}（远到 guide-relax 的 farCloudDistance 条件不成立）。
  // 雾屏幕图 / 历史图只被云链内部 descriptor set 绑定，下游无消费者，不清。
  // 回退：ORION_CLOUD_SKIP_WHEN_OFF=0 恢复照旧录制整条链。
  static const bool skipWhenOff = []() {
    const char *raw = std::getenv("ORION_CLOUD_SKIP_WHEN_OFF");
    return !(raw != nullptr && raw[0] == '0');
  }();

  const bool cloudActive =
      !(skipWhenOff && !g_cloudEnabled.load()) && !g_sceneSkipCloudScreenThisFrame;
  static bool s_cloudWasActive = true;
  static bool s_cloudClearedWhileOff = false;

  if (!cloudActive) {
    if (cmd != VK_NULL_HANDLE &&
        (s_cloudWasActive || !s_cloudClearedWhileOff ||
         g_volumetricCloudResolvedLayout == VK_IMAGE_LAYOUT_UNDEFINED ||
         g_volumetricCloudDepthLayout == VK_IMAGE_LAYOUT_UNDEFINED) &&
        g_volumetricCloudResolvedImage != VK_NULL_HANDLE &&
        g_volumetricCloudDepthImage != VK_NULL_HANDLE) {
      // 一次性清空 resolved + depth，防止下游读到上一帧云残留。这处只在
      // enabled→disabled 那一帧跑一次，不在热路径，src 放宽没有热路径成本。
      // 规范要求 srcAccessMask 的每一位都被 srcStageMask 支持：TOP_OF_PIPE 是
      // 纯执行阶段、不支持任何读写位。按 oldLayout 分两组提交，别一刀切：
      //   非 UNDEFINED（有上一帧旧读）：src ALL_COMMANDS +
      //   SHADER_READ，读方可能 来自 RT/COMPUTE，stage 不确定，用 ALL_COMMANDS
      //   覆盖； UNDEFINED（无旧内容可读）：src TOP_OF_PIPE + access 0。
      VkImageMemoryBarrier oldBarriers[3]{};
      VkImageMemoryBarrier freshBarriers[3]{};
      uint32_t oldCount = 0u;
      uint32_t freshCount = 0u;
      const VkImage offImgs[3] = {g_volumetricCloudResolvedImage,
                                  g_volumetricCloudHistoryImage,
                                  g_volumetricCloudDepthImage};
      const VkImageLayout offLayouts[3] = {g_volumetricCloudResolvedLayout,
                                           g_volumetricCloudHistoryLayout,
                                           g_volumetricCloudDepthLayout};
      for (uint32_t i = 0u; i < 3u; ++i) {
        if (offImgs[i] == VK_NULL_HANDLE)
          continue;
        const VkImage image = offImgs[i];
        const VkImageLayout oldLayout = offLayouts[i];
        VkImageMemoryBarrier &b =
            (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED ? freshBarriers[freshCount]
                                                    : oldBarriers[oldCount]);
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = oldLayout;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.srcAccessMask = oldLayout == VK_IMAGE_LAYOUT_UNDEFINED
                              ? 0u
                              : VK_ACCESS_SHADER_READ_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.image = image;
        b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.subresourceRange.levelCount = 1u;
        b.subresourceRange.layerCount = 1u;
        if (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
          ++freshCount;
        } else {
          ++oldCount;
        }
      }
      if (oldCount > 0u) {
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                 VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr,
                             0u, nullptr, oldCount, oldBarriers);
      }
      if (freshCount > 0u) {
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr,
                             0u, nullptr, freshCount, freshBarriers);
      }

      const VkImageSubresourceRange emptyRange{VK_IMAGE_ASPECT_COLOR_BIT, 0u,
                                               1u, 0u, 1u};
      const VkClearColorValue emptyResolved{{0.0f, 0.0f, 0.0f, 1.0f}};
      vkCmdClearColorImage(cmd, g_volumetricCloudResolvedImage,
                           VK_IMAGE_LAYOUT_GENERAL, &emptyResolved, 1u,
                           &emptyRange);
      if (g_volumetricCloudHistoryImage != VK_NULL_HANDLE) {
        vkCmdClearColorImage(cmd, g_volumetricCloudHistoryImage,
                             VK_IMAGE_LAYOUT_GENERAL, &emptyResolved, 1u,
                             &emptyRange);
      }
      const VkClearColorValue emptyDepth{{1000000.0f, 0.0f, 0.0f, 0.0f}};
      vkCmdClearColorImage(cmd, g_volumetricCloudDepthImage,
                           VK_IMAGE_LAYOUT_GENERAL, &emptyDepth, 1u,
                           &emptyRange);

      VkImageMemoryBarrier backBarriers[3]{};
      uint32_t backCount = 0u;
      for (uint32_t i = 0u; i < 3u; ++i) {
        if (offImgs[i] == VK_NULL_HANDLE)
          continue;
        VkImageMemoryBarrier &bb = backBarriers[backCount++];
        bb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bb.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        bb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        bb.image = offImgs[i];
        bb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bb.subresourceRange.levelCount = 1u;
        bb.subresourceRange.layerCount = 1u;
      }
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                           nullptr, 0u, nullptr, backCount, backBarriers);
      g_volumetricCloudResolvedLayout = VK_IMAGE_LAYOUT_GENERAL;
      if (g_volumetricCloudHistoryImage != VK_NULL_HANDLE) {
        g_volumetricCloudHistoryLayout = VK_IMAGE_LAYOUT_GENERAL;
      }
      g_volumetricCloudDepthLayout = VK_IMAGE_LAYOUT_GENERAL;
      g_cloudPingPongSlot = 0u;
      s_cloudClearedWhileOff = true;
    }

    s_cloudWasActive = false;

    stampSkippedClouds();
  } else {
    s_cloudWasActive = true;
    s_cloudClearedWhileOff = false;
  }

  const bool waveOverlappedThisFrame =
      g_cloudFogWaveCtx.active &&
      (g_cloudFogWaveCtx.frameSerial == g_perfL10FrameSerial);
  const bool prepassesDoneInK1 =
      (s_cloudFogK1PrepassFrame == g_perfL10FrameSerial);
  if (waveOverlappedThisFrame) {
    g_cloudFogWaveCtx.active = false;
  }

  if (!waveOverlappedThisFrame && !prepassesDoneInK1) {
    maybeHotReloadVolumetricCloudShaders();
  }

  // =====================================================================
  // 2026-11-15：v5 的太阳遮挡走 inline ray query（binding 16 = TLAS）。
  //
  // 崩溃实测：进世界第一帧 g_tlas 还没构建 ⇒ recordSunVisibilityVolume 里的
  // 懒绑定整段被 return 跳过（日志里 [FOG RAY] 一次都没出现）⇒ binding 16 是
  // 未定义描述符 ⇒ GPU 侧 rayQueryProceedEXT 无限循环 ⇒ TDR ⇒ 驱动 AV
  // （hs_err: nvoglv64 ← vulkan-1 ← rtx_backend，注入点 renderItemInHand）。
  //
  // 现在：绑定不再依赖 S1 pass；没有 TLAS 的那一帧直接跳过整条云/雾链。
  // =====================================================================
  if (g_tlas == VK_NULL_HANDLE) {
    if (cloudActive) stampSkippedClouds();
    return false;
  }
  if (!waveOverlappedThisFrame && !prepassesDoneInK1) {
    syncCloudRenderSetTlasDescriptor();
  }

  // Unconditional synchronization for RT/Glass depth & TLAS before clouds or
  // fog.
  if (cmd != VK_NULL_HANDLE) {
    VkMemoryBarrier asBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    asBarrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    asBarrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;

    VkImageMemoryBarrier preVolBarriers[2]{};
    uint32_t preVolImageCount = 0u;
    if (g_rtOutputImage != VK_NULL_HANDLE) {
      VkImageMemoryBarrier &b = preVolBarriers[preVolImageCount++];
      b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      b.image = g_rtOutputImage;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    }
    if (g_dlssDepthImage != VK_NULL_HANDLE) {
      VkImageMemoryBarrier &b = preVolBarriers[preVolImageCount++];
      b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      b.image = g_dlssDepthImage;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    }
    vkCmdPipelineBarrier(
        cmd,
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
            VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u, &asBarrier, 0u, nullptr,
        preVolImageCount, preVolBarriers);
  }

  const bool fogActive = airVolumetricFogOrGodRayActive();
  if (!waveOverlappedThisFrame && !prepassesDoneInK1) {
    updateCloudLocalLightDescriptors();
    syncCloudSkyLutDescriptor();

    if (cloudActive && !g_sceneSkipCloudPrepassThisFrame &&
        g_cloudPrepassDoneFrame != g_perfL10FrameSerial) {
      {
        ScopedVkDebugLabel cloudMapLabel(cmd, "Clouds-Map");
        recordCloudNcMap(cmd);
      }
      {
        ScopedVkDebugLabel cloudMsCacheLabel(cmd, "Clouds-MsCache");
        recordCloudNcMsCache(cmd);
      }
      {
        ScopedVkDebugLabel cloudV10ShadowLabel(cmd, "Clouds-V10ShadowCache");
        recordCloudV10ShadowCache(cmd);
      }
      // Bake cloud shadow map BEFORE fog so volumetric shafts align with real
      // cloud gaps.
      ScopedVkDebugLabel cloudShadowLabel(cmd, "Clouds-Shadow");
      recordCloudShadowMap(cmd);
      rtCheckpoint(cmd, "cloud:shadow");
      g_cloudPrepassDoneFrame = g_perfL10FrameSerial;
    }

    if (fogActive || cloudActive) {
      recordTerrainHeightMap(cmd);
    }
  }

  bool fogFroxelOverlapped =
      waveOverlappedThisFrame && g_cloudFogWaveCtx.fogOverlapped;
  const bool cloudWaveOverlapped =
      waveOverlappedThisFrame && g_cloudFogWaveCtx.cloudOverlapped;
  if (cloudActive) {
    bool useAltSlot = false;
    if (cloudWaveOverlapped) {
      useAltSlot = g_cloudFogWaveCtx.useAltSlot;
      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_SNEAR);
      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_HEIGHT);
      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_CLOUD_MARCH);
      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_CLOUD_RESOLVE);
      VkBufferMemoryBarrier aeBar{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
      uint32_t bufCnt = 0u;
      if (g_aeStateBuffer != VK_NULL_HANDLE) {
        aeBar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        aeBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        aeBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        aeBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        aeBar.buffer = g_aeStateBuffer;
        aeBar.offset = 0u;
        aeBar.size = VK_WHOLE_SIZE;
        bufCnt = 1u;
      }
      VkImageMemoryBarrier resBars[2]{};
      uint32_t imgCnt = 0u;
      if (g_cloudFogWaveCtx.cloudShiftToWave2) {
        for (uint32_t i = 0u; i < 2u; ++i) {
          resBars[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
          resBars[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
          resBars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
          resBars[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          resBars[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          resBars[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
          resBars[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
          resBars[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                         1u};
          resBars[i].image = (i == 0u) ? g_cloudFogWaveCtx.curResImg
                                       : g_cloudFogWaveCtx.curResDepthImg;
        }
        imgCnt = 2u;
      }
      if (bufCnt > 0u || imgCnt > 0u) {
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                             nullptr, bufCnt, bufCnt ? &aeBar : nullptr, imgCnt,
                             imgCnt ? resBars : nullptr);
      }
    } else {
      if (!prepassesDoneInK1) recordSunVisibilityVolume(cmd);
      rtCheckpoint(cmd, "cloud:sunvis");

      if (cmd == VK_NULL_HANDLE ||
          g_volumetricCloudRenderPipelineV3 == VK_NULL_HANDLE ||
          g_volumetricCloudResolvePipeline == VK_NULL_HANDLE ||
          g_volumetricCloudCompositePipeline == VK_NULL_HANDLE) {
        stampSkippedClouds();
        goto after_clouds;
      }

      if (!prepassesDoneInK1) recordSunShadowMap(cmd);
      rtCheckpoint(cmd, "cloud:sunshadow");
      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_SNEAR);

      rtCheckpoint(cmd, "cloud:terrain");
      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_HEIGHT);
      VkImageMemoryBarrier cloudBarriers[4]{};
      cloudBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      cloudBarriers[0].oldLayout = g_volumetricCloudLayout;
      cloudBarriers[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
      cloudBarriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      cloudBarriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      cloudBarriers[0].srcAccessMask =
          g_volumetricCloudLayout == VK_IMAGE_LAYOUT_UNDEFINED
              ? 0u
              : VK_ACCESS_SHADER_READ_BIT;
      cloudBarriers[0].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      cloudBarriers[0].image = g_volumetricCloudImage;
      cloudBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      cloudBarriers[0].subresourceRange.levelCount = 1u;
      cloudBarriers[0].subresourceRange.layerCount = 1u;
      cloudBarriers[1] = cloudBarriers[0];
      cloudBarriers[1].oldLayout = g_volumetricCloudDepthLayout;
      cloudBarriers[1].srcAccessMask =
          g_volumetricCloudDepthLayout == VK_IMAGE_LAYOUT_UNDEFINED
              ? 0u
              : VK_ACCESS_SHADER_READ_BIT;
      cloudBarriers[1].image = g_volumetricCloudDepthImage;
      // 2026-12-11 Perf Round 3 #2: 每帧翻转 Ping-Pong 槽位（0 <-> 1），使上一帧
      // 刚写好的 resolved/resolvedDepth 直接成为本帧 history/historyDepth，零 40MB 拷贝。
      const bool needHistoryClear =
          g_volumetricCloudHistoryNeedsClear.exchange(false);
      if (needHistoryClear) {
        g_cloudPingPongSlot = 0u;
      } else if (g_volumetricCloudResolveSetAlt != VK_NULL_HANDLE &&
                 g_volumetricCloudCompositeSetAlt != VK_NULL_HANDLE) {
        g_cloudPingPongSlot ^= 1u;
      }
      useAltSlot =
          ((g_cloudPingPongSlot & 1u) != 0u) &&
          (g_volumetricCloudResolveSetAlt != VK_NULL_HANDLE) &&
          (g_volumetricCloudCompositeSetAlt != VK_NULL_HANDLE);
      const VkImage curResImg =
          useAltSlot ? g_volumetricCloudHistoryImage
                     : g_volumetricCloudResolvedImage;
      const VkImage curResDepthImg =
          useAltSlot ? g_volumetricCloudHistoryDepthImage
                     : g_volumetricCloudResolvedDepthImage;
      VkImageLayout &curResLayout =
          useAltSlot ? g_volumetricCloudHistoryLayout
                     : g_volumetricCloudResolvedLayout;
      VkImageLayout &curResDepthLayout =
          useAltSlot ? g_volumetricCloudHistoryDepthLayout
                     : g_volumetricCloudResolvedDepthLayout;

      cloudBarriers[2] = cloudBarriers[0];
      cloudBarriers[2].oldLayout = curResLayout;
      cloudBarriers[2].srcAccessMask =
          curResLayout == VK_IMAGE_LAYOUT_UNDEFINED
              ? 0u
              : VK_ACCESS_SHADER_READ_BIT;
      cloudBarriers[2].image = curResImg;
      cloudBarriers[3] = cloudBarriers[0];
      cloudBarriers[3].oldLayout = curResDepthLayout;
      cloudBarriers[3].srcAccessMask =
          curResDepthLayout == VK_IMAGE_LAYOUT_UNDEFINED
              ? 0u
              : VK_ACCESS_SHADER_READ_BIT;
      cloudBarriers[3].image = curResDepthImg;
      vkCmdPipelineBarrier(
          cmd,
          g_volumetricCloudLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                  g_volumetricCloudDepthLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                  curResLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                  curResDepthLayout == VK_IMAGE_LAYOUT_UNDEFINED
              ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
              : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr, 0u, nullptr, 4u,
          cloudBarriers);
      g_volumetricCloudLayout = VK_IMAGE_LAYOUT_GENERAL;
      g_volumetricCloudDepthLayout = VK_IMAGE_LAYOUT_GENERAL;
      curResLayout = VK_IMAGE_LAYOUT_GENERAL;
      curResDepthLayout = VK_IMAGE_LAYOUT_GENERAL;

      if (needHistoryClear) {
        g_cloudSrHistoryNeedsClear.store(true, std::memory_order_relaxed);
        g_cloudSrHistoryValid = false;
        g_cloudReflDomeNeedsFullRebuild.store(true, std::memory_order_relaxed);
        VkImageMemoryBarrier historyBarriers[2]{};
        historyBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        historyBarriers[0].oldLayout = g_volumetricCloudHistoryLayout;
        historyBarriers[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        historyBarriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        historyBarriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        historyBarriers[0].srcAccessMask =
            g_volumetricCloudHistoryLayout == VK_IMAGE_LAYOUT_UNDEFINED
                ? 0u
                : VK_ACCESS_SHADER_READ_BIT;
        historyBarriers[0].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        historyBarriers[0].image = g_volumetricCloudHistoryImage;
        historyBarriers[0].subresourceRange.aspectMask =
            VK_IMAGE_ASPECT_COLOR_BIT;
        historyBarriers[0].subresourceRange.levelCount = 1u;
        historyBarriers[0].subresourceRange.layerCount = 1u;
        historyBarriers[1] = historyBarriers[0];
        historyBarriers[1].oldLayout = g_volumetricCloudHistoryDepthLayout;
        historyBarriers[1].srcAccessMask =
            g_volumetricCloudHistoryDepthLayout == VK_IMAGE_LAYOUT_UNDEFINED
                ? 0u
                : VK_ACCESS_SHADER_READ_BIT;
        historyBarriers[1].image = g_volumetricCloudHistoryDepthImage;
        vkCmdPipelineBarrier(cmd,
                             g_volumetricCloudHistoryLayout ==
                                         VK_IMAGE_LAYOUT_UNDEFINED &&
                                     g_volumetricCloudHistoryDepthLayout ==
                                         VK_IMAGE_LAYOUT_UNDEFINED
                                 ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                 : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                             nullptr, 2u, historyBarriers);
        const VkClearColorValue emptyCloud = {{0.0f, 0.0f, 0.0f, 1.0f}};
        vkCmdClearColorImage(cmd, g_volumetricCloudHistoryImage,
                             VK_IMAGE_LAYOUT_GENERAL, &emptyCloud, 1u,
                             &historyBarriers[0].subresourceRange);
        const VkClearColorValue emptyCloudDepth = {
            {1000000.0f, 0.0f, 0.0f, 0.0f}};
        vkCmdClearColorImage(cmd, g_volumetricCloudHistoryDepthImage,
                             VK_IMAGE_LAYOUT_GENERAL, &emptyCloudDepth, 1u,
                             &historyBarriers[1].subresourceRange);
        for (uint32_t i = 0u; i < 2u; ++i) {
          historyBarriers[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          historyBarriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                             nullptr, 0u, nullptr, 2u, historyBarriers);
        g_volumetricCloudHistoryLayout = VK_IMAGE_LAYOUT_GENERAL;
        g_volumetricCloudHistoryDepthLayout = VK_IMAGE_LAYOUT_GENERAL;
      }

      // 2026-11-22 (Batch 2): preVolBarriers at lines 4945-4984 already
      // synchronized ALL_COMMANDS -> COMPUTE_SHADER on g_rtOutputImage &
      // g_dlssDepthImage with zero RT commands issued since. Rollback: set
      // kCLOUD_SKIP_REDUNDANT_RT_BARRIER = false.
      static constexpr bool kCLOUD_SKIP_REDUNDANT_RT_BARRIER = true;
      if (!kCLOUD_SKIP_REDUNDANT_RT_BARRIER) {
        VkImageMemoryBarrier sceneBarriers[2]{};
        for (uint32_t i = 0u; i < 2u; ++i) {
          sceneBarriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
          sceneBarriers[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
          sceneBarriers[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
          sceneBarriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          sceneBarriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          sceneBarriers[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
          sceneBarriers[i].dstAccessMask =
              i == 0u ? VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT
                      : VK_ACCESS_SHADER_READ_BIT;
          sceneBarriers[i].image = i == 0u ? g_rtOutputImage : g_dlssDepthImage;
          sceneBarriers[i].subresourceRange.aspectMask =
              VK_IMAGE_ASPECT_COLOR_BIT;
          sceneBarriers[i].subresourceRange.levelCount = 1u;
          sceneBarriers[i].subresourceRange.layerCount = 1u;
        }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                             nullptr, 0u, nullptr, 2u, sceneBarriers);
      }

      // 2026-12-17 Perf: Overlap Fog-Froxel (Density / Light / Copy+Composite)
      // with Clouds-March / Clouds-Resolve / Clouds-Composite, merging 3 full
      // compute WFI barriers with zero quality change.
      bool fogOverlapHistoryValid = true;
      const uint32_t fogFroxelW = g_fogFroxelWidth;
      const uint32_t fogFroxelH = g_fogFroxelHeight;
      const float fogMaxDist = effectiveFogFroxelMaxDistance();
      if (fogActive && airVolumetricFogOrGodRayActive() &&
          g_fogFroxelDensityPipeline != VK_NULL_HANDLE &&
          g_fogFroxelLightPipeline != VK_NULL_HANDLE &&
          g_fogFroxelCompositePipeline != VK_NULL_HANDLE &&
          g_fogFroxelDensityPipelineLayout != VK_NULL_HANDLE &&
          g_fogFroxelLightPipelineLayout != VK_NULL_HANDLE &&
          g_fogFroxelCompositePipelineLayout != VK_NULL_HANDLE &&
          g_fogFroxelDensityView != VK_NULL_HANDLE &&
          g_fogFroxelShadowView != VK_NULL_HANDLE &&
          g_fogFroxelLightHistoryView != VK_NULL_HANDLE &&
          g_fogFroxelIntegratedView != VK_NULL_HANDLE && fogFroxelW > 0u &&
          fogFroxelH > 0u && g_volumetricCloudRenderSet != VK_NULL_HANDLE) {
        fogProbeLog();
        if (kCLOUD_DESCRIPTOR_GENERATION_GUARD) {
          syncFogRenderTargets();
        }
        if (g_fogFroxelHistoryNeedsClear.exchange(false)) {
          fogOverlapHistoryValid = false;
          VkImageMemoryBarrier histClearBarrier{
              VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
          histClearBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
          histClearBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
          histClearBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          histClearBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          histClearBarrier.srcAccessMask = 0u;
          histClearBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          histClearBarrier.image = g_fogFroxelLightHistoryImage;
          histClearBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u,
                                               0u, 1u};
          vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr,
                               0u, nullptr, 1u, &histClearBarrier);
          const VkClearColorValue zeroVal{{0.0f, 0.0f, 0.0f, 0.0f}};
          vkCmdClearColorImage(cmd, g_fogFroxelLightHistoryImage,
                               VK_IMAGE_LAYOUT_GENERAL, &zeroVal, 1u,
                               &histClearBarrier.subresourceRange);
          histClearBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
          histClearBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          histClearBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
          vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                               nullptr, 0u, nullptr, 1u, &histClearBarrier);
        }
        VkImageMemoryBarrier fogTargets[3]{};
        for (uint32_t i = 0u; i < 3u; ++i) {
          fogTargets[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
          fogTargets[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
          fogTargets[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
          fogTargets[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          fogTargets[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          fogTargets[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                            1u};
          fogTargets[i].srcAccessMask = 0u;
          fogTargets[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        }
        fogTargets[0].image = g_fogFroxelDensityImage;
        fogTargets[1].image = g_fogFroxelShadowImage;
        fogTargets[2].image = g_fogFroxelIntegratedImage;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                             nullptr, 0u, nullptr, 3u, fogTargets);
        fogFroxelOverlapped = true;
      }

      {
        ScopedVkDebugLabel cloudMarchLabel(cmd, "Clouds-March");
        const VkPipeline cloudRenderPipeline = g_volumetricCloudRenderPipelineV3;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          cloudRenderPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                g_volumetricCloudRenderPipelineLayout, 0u, 1u,
                                &g_volumetricCloudRenderSet, 0u, nullptr);
        const uint32_t temporalMode = g_cloudTemporalMode.load();
        const uint32_t marchWidth = (temporalMode >= 1u)
                                        ? (g_volumetricCloudWidth + 1u) / 2u
                                        : g_volumetricCloudWidth;
        const uint32_t marchHeight = (temporalMode >= 2u)
                                         ? (g_volumetricCloudHeight + 1u) / 2u
                                         : g_volumetricCloudHeight;
        CloudGpuSpan span(s_cloudMarchTimer,cmd,"march-serial");
        vkCmdDispatch(cmd, (marchWidth + 7u) / 8u, (marchHeight + 7u) / 8u, 1u);
      }

      const uint64_t netherFog = netherFogSnapshot.load();
      if (fogFroxelOverlapped) {
        ScopedVkDebugLabel fogDenLabel(cmd, "Fog-Froxel-Density");
        const float rainBank = recordRainGround(cmd);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_fogFroxelDensityPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                g_fogFroxelDensityPipelineLayout, 0u, 1u,
                                &g_volumetricCloudRenderSet, 0u, nullptr);
        const float densityPush[4] = {float(FOG_FROXEL_DEPTH), fogMaxDist, rainBank,
                                      float(netherFog & 0xffffffu)};
        vkCmdPushConstants(cmd, g_fogFroxelDensityPipelineLayout,
                           VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(densityPush),
                           densityPush);
        vkCmdDispatch(cmd, (fogFroxelW + 3u) / 4u, (fogFroxelH + 3u) / 4u,
                      (FOG_FROXEL_DEPTH + 3u) / 4u);
      }

      rtCheckpoint(cmd, "cloud:march");
      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_CLOUD_MARCH);

      VkImageMemoryBarrier resolveBarriers[3]{};
      uint32_t resolveBarrierCount = 2u;
      resolveBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      resolveBarriers[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      resolveBarriers[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
      resolveBarriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      resolveBarriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      resolveBarriers[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      resolveBarriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      resolveBarriers[0].image = g_volumetricCloudImage;
      resolveBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      resolveBarriers[0].subresourceRange.levelCount = 1u;
      resolveBarriers[0].subresourceRange.layerCount = 1u;
      resolveBarriers[1] = resolveBarriers[0];
      resolveBarriers[1].image = g_volumetricCloudDepthImage;
      if (fogFroxelOverlapped) {
        resolveBarriers[2] = resolveBarriers[0];
        resolveBarriers[2].image = g_fogFroxelDensityImage;
        resolveBarrierCount = 3u;
      }
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                           0u, nullptr, resolveBarrierCount, resolveBarriers);

      {
        ScopedVkDebugLabel cloudResolveLabel(cmd, "Clouds-Resolve");
        VkDescriptorSet activeResolveSet =
            useAltSlot ? g_volumetricCloudResolveSetAlt
                       : g_volumetricCloudResolveSet;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_volumetricCloudResolvePipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                g_volumetricCloudResolvePipelineLayout, 0u, 1u,
                                &activeResolveSet, 0u, nullptr);
        pushFlashHistory16(cmd);
        CloudGpuSpan span(s_cloudResolveTimer,cmd,"resolve-serial");
        vkCmdDispatch(cmd, (g_volumetricCloudWidth + 7u) / 8u,
                      (g_volumetricCloudHeight + 7u) / 8u, 1u);
      }

      if (fogFroxelOverlapped) {
        ScopedVkDebugLabel fogLitLabel(cmd, "Fog-Froxel-Light");
        void recordFogOnlineResidual(VkCommandBuffer cmd, float maxDistance);
        if (!g_sceneSkipCloudPrepassThisFrame) {
          recordFogOnlineResidual(cmd, fogMaxDist);
        }
        const float cloudShadowValid =
            (g_cloudEnabled.load() && !g_sceneSkipCloudPrepassThisFrame &&
             g_cloudShadowLayoutReady &&
             g_cloudShadowBoundSet == g_volumetricCloudRenderSet &&
             (!kCLOUD_DESCRIPTOR_GENERATION_GUARD ||
              g_cloudShadowBoundGen == g_volumetricCloudSetGeneration))
                ? 1.0f
                : 0.0f;
        const float fogLightFlagsW =
            cloudShadowValid + (g_sceneSkipCloudPrepassThisFrame ? 2.0f : 0.0f);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_fogFroxelLightPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                g_fogFroxelLightPipelineLayout, 0u, 1u,
                                &g_volumetricCloudRenderSet, 0u, nullptr);
        float lightPush[4] = {float(FOG_FROXEL_DEPTH), fogMaxDist,
                                    fogOverlapHistoryValid ? 1.0f : 0.0f,
                                    fogLightFlagsW + 4.0f * float(netherFog >> 24)};
        prepareWorldFog(cmd, lightPush);
        vkCmdPushConstants(cmd, g_fogFroxelLightPipelineLayout,
                           VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(lightPush),
                           lightPush);
        vkCmdDispatch(cmd, (fogFroxelW + 3u) / 4u, (fogFroxelH + 3u) / 4u,
                      (FOG_FROXEL_DEPTH + 3u) / 4u);
      }

      rtCheckpoint(cmd, "cloud:resolve");
      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_CLOUD_RESOLVE);

      // 2026-12-11 Perf Round 3 #2: Ping-Pong 消除每帧 ~40 MB 双图 vkCmdCopyImage；
      // 仅发单次 SHADER_WRITE -> SHADER_READ 屏障（并入 AE state 与 Fog Froxel preCopy 同步）。
      {
        VkImageMemoryBarrier resolvedReadBars[4]{};
        uint32_t resolvedReadCount = 2u;
        for (uint32_t i = 0u; i < 2u; ++i) {
          resolvedReadBars[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
          resolvedReadBars[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
          resolvedReadBars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
          resolvedReadBars[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          resolvedReadBars[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          resolvedReadBars[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
          resolvedReadBars[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
          resolvedReadBars[i].image = (i == 0u) ? curResImg : curResDepthImg;
          resolvedReadBars[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u,
                                                  1u, 0u, 1u};
        }
        VkPipelineStageFlags dstStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        if (fogFroxelOverlapped) {
          resolvedReadBars[2] = resolvedReadBars[0];
          resolvedReadBars[2].dstAccessMask =
              VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
          resolvedReadBars[2].image = g_fogFroxelShadowImage;
          resolvedReadBars[3] = resolvedReadBars[0];
          resolvedReadBars[3].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
          resolvedReadBars[3].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          resolvedReadBars[3].image = g_fogFroxelLightHistoryImage;
          resolvedReadCount = 4u;
          dstStage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
        VkBufferMemoryBarrier aeStateBarrier{};
        aeStateBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        aeStateBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        aeStateBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        aeStateBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        aeStateBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        aeStateBarrier.buffer = g_aeStateBuffer;
        aeStateBarrier.offset = 0u;
        aeStateBarrier.size = VK_WHOLE_SIZE;
        const uint32_t bufBarCnt = (g_aeStateBuffer != VK_NULL_HANDLE) ? 1u : 0u;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, dstStage,
                             0u, 0u, nullptr, bufBarCnt,
                             bufBarCnt ? &aeStateBarrier : nullptr,
                             resolvedReadCount, resolvedReadBars);
      }

      if (fogFroxelOverlapped) {
        ScopedVkDebugLabel fogCmpLabel(cmd, "Fog-Froxel-Composite");
        VkImageCopy copyRegion{};
        copyRegion.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        copyRegion.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        copyRegion.extent = {fogFroxelW, fogFroxelH, FOG_FROXEL_DEPTH};
        vkCmdCopyImage(cmd, g_fogFroxelShadowImage, VK_IMAGE_LAYOUT_GENERAL,
                       g_fogFroxelLightHistoryImage, VK_IMAGE_LAYOUT_GENERAL, 1u,
                       &copyRegion);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_fogFroxelCompositePipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                g_fogFroxelCompositePipelineLayout, 0u, 1u,
                                &g_volumetricCloudRenderSet, 0u, nullptr);
        const float compositePush[4] = {float(FOG_FROXEL_DEPTH), fogMaxDist, 0.0f,
                                        0.0f};
        vkCmdPushConstants(cmd, g_fogFroxelCompositePipelineLayout,
                           VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(compositePush),
                           compositePush);
        vkCmdDispatch(cmd, (fogFroxelW + 7u) / 8u, (fogFroxelH + 7u) / 8u, 1u);
        g_fogFroxelFrameSerial = g_perfL10FrameSerial;
      }
    }

    // 2026-11-13：pre-RR 云合成成为唯一路径（"远云脱离RR"开关已退役）。
    {
      ScopedVkDebugLabel cloudCompLabel(cmd, "Clouds-Composite");
      // 2026-11-16：binding 1/6 会随 RT / RR 分辨率变化；这里与远带共用同一套
      // 句柄跟踪，避免"描述符冻死指向已销毁视图"（11-14 已踩过两次）。
      refreshCloudCompositeTargets();

      const float lodCloudValid = bindCompositeCloudShadow();
      VkDescriptorSet activeCompositeSet =
          useAltSlot ? g_volumetricCloudCompositeSetAlt
                     : g_volumetricCloudCompositeSet;
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                        g_volumetricCloudCompositePipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                              g_volumetricCloudCompositePipelineLayout, 0u, 1u,
                              &activeCompositeSet, 0u, nullptr);
      CloudCompositePush compositePush{};
      compositePush.splitDistance =
          cloudFarBandSplitActive() ? cloudFarBandSplitDistance() : 0.0f;
      compositePush.mode = 0.0f;
      // 白点 = exp2(-exposureEV) × whiteScale：exposureEV 已含「自动曝光强度」
      // （rr_ae_adapt.comp）；再补 exp2(-manualEV) 让云 shoulder 与 display
      // 的总曝光一致。
      compositePush.whiteScale =
          (hdrOutputActive() ? AE_HDR_CLOUD_WHITE_SCALE : 1.0f) *
          std::exp2(-g_cgExposureEV.load()) * g_cloudShoulderScale;
      compositePush.neuralSrStrength = g_cloudNeuralSrStrength.load();
      compositePush.srHistoryValid = 0.0f;
      compositePush.lodCloudValid = lodCloudValid;
      vkCmdPushConstants(cmd, g_volumetricCloudCompositePipelineLayout,
                         VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(compositePush),
                         &compositePush);
      vkCmdDispatch(cmd, (g_rtOutputWidth + 7u) / 8u,
                    (g_rtOutputHeight + 7u) / 8u, 1u);

      // 本帧云链已经产出新的 resolved 云缓冲，远带合成可以安全复用。
      g_cloudCompositeFrameSerial = g_perfL10FrameSerial;

      rtCheckpoint(cmd, "cloud:composite");
    }
    writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_CLOUD_COMPOSITE);
  } // if(cloudActive)

after_clouds:
  // Unified Volumetric Fog & Volumetric Light pipeline:
  // Runs AFTER near-band clouds and composites directly onto g_rtOutputImage
  // at full RT resolution with exact per-pixel sceneDepth, identically whether
  // volumetric clouds are ON or OFF.
  if (fogActive) {
    if (fogFroxelOverlapped) {
      VkImageMemoryBarrier postFogCloudBars[3]{};
      for (uint32_t i = 0u; i < 3u; ++i) {
        postFogCloudBars[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        postFogCloudBars[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        postFogCloudBars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        postFogCloudBars[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        postFogCloudBars[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        postFogCloudBars[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u,
                                                1u, 0u, 1u};
      }
      postFogCloudBars[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      postFogCloudBars[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      postFogCloudBars[0].image = g_fogFroxelIntegratedImage;
      postFogCloudBars[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      postFogCloudBars[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      postFogCloudBars[1].image = g_fogFroxelLightHistoryImage;
      postFogCloudBars[2].srcAccessMask =
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      postFogCloudBars[2].dstAccessMask =
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      postFogCloudBars[2].image = g_rtOutputImage;
      vkCmdPipelineBarrier(cmd,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                               VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                           nullptr, 0u, nullptr, 3u, postFogCloudBars);
    }
    if (!fogFroxelOverlapped) {
      recordFogFroxelPasses(cmd);
    }
    rtCheckpoint(cmd, "cloud:fogfroxel");
    recordFogScreenApplyImpl(cmd, fogFroxelOverlapped);
    rtCheckpoint(cmd, "cloud:fogapply");
  }

  // Consume only this frame's completed medium, including serialized fog
  // and both wave paths. The god-ray target must be written before its blend.
  const bool volumeWritten = recordVolumeRestirScreenComposite(cmd);
  rtCheckpoint(cmd, "frame:post-volrestir");

  // Underwater god rays (volumetric_light.comp) & VolReSTIR composite
  // (god_ray_composite.comp). Air god rays are handled by the unified froxel
  // pipeline above; skip this entire block when neither VolReSTIR nor
  // underwater god rays are active (avoids idle full-screen passes).
  const bool underwaterGodRayActive =
      g_cameraUboHost.cameraInWater != 0u && g_godRayEnabled.load() &&
      g_volumetricLightPipeline != VK_NULL_HANDLE && g_volumetricLightSet != VK_NULL_HANDLE;
  // A zero-light frame skips the ReSTIR writer even when the setting is on.
  // Never consume last frame's RGB or an undefined transmittance in that case.
  if ((underwaterGodRayActive || volumeWritten) &&
      g_tlas != VK_NULL_HANDLE && g_godRayCompositePipeline != VK_NULL_HANDLE &&
      g_godRayCompositeSet != VK_NULL_HANDLE &&
      g_godRayTargetImage != VK_NULL_HANDLE && g_godRayWidth > 0u &&
      g_godRayHeight > 0u) {
    VkImageMemoryBarrier godRayBarriers[2]{};
    for (VkImageMemoryBarrier &barrier : godRayBarriers) {
      barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      barrier.subresourceRange.levelCount = 1u;
      barrier.subresourceRange.layerCount = 1u;
    }
    godRayBarriers[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                      VK_ACCESS_SHADER_WRITE_BIT |
                                      VK_ACCESS_TRANSFER_READ_BIT;
    godRayBarriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                      VK_ACCESS_SHADER_WRITE_BIT |
                                      VK_ACCESS_TRANSFER_WRITE_BIT;
    godRayBarriers[0].image = g_godRayTargetImage;
    godRayBarriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    godRayBarriers[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    godRayBarriers[1].image = g_godRayHistoryImage;
    godRayBarriers[0].oldLayout = g_godRayTargetLayout;
    godRayBarriers[1].oldLayout = g_godRayHistoryLayout;
    godRayBarriers[0].srcAccessMask |= VK_ACCESS_TRANSFER_WRITE_BIT;
    godRayBarriers[1].dstAccessMask |= VK_ACCESS_TRANSFER_WRITE_BIT;
    for (auto &barrier : godRayBarriers) {
      if (barrier.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED)
        barrier.srcAccessMask = 0u;
    }
    vkCmdPipelineBarrier(
        cmd,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
        0u, 0u, nullptr, 0u, nullptr, 2u, godRayBarriers);

    g_godRayTargetLayout = VK_IMAGE_LAYOUT_GENERAL;
    g_godRayHistoryLayout = VK_IMAGE_LAYOUT_GENERAL;
    if (g_godRayHistoryNeedsClear.exchange(false) &&
        g_godRayHistoryImage != VK_NULL_HANDLE) {
      VkImageSubresourceRange godRayRange{};
      godRayRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      godRayRange.levelCount = 1u;
      godRayRange.layerCount = 1u;
      const VkClearColorValue godRayNeutral{{0.0f, 0.0f, 0.0f, 1.0f}};
      vkCmdClearColorImage(cmd, g_godRayHistoryImage, VK_IMAGE_LAYOUT_GENERAL,
                           &godRayNeutral, 1u, &godRayRange);
      VkImageMemoryBarrier godRayClearBarrier{};
      godRayClearBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      godRayClearBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      godRayClearBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      godRayClearBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      godRayClearBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      godRayClearBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      godRayClearBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      godRayClearBarrier.image = g_godRayHistoryImage;
      godRayClearBarrier.subresourceRange = godRayRange;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                           nullptr, 0u, nullptr, 1u, &godRayClearBarrier);
    }

    {
      static VkDescriptorSet lastGodRayTlasSet = VK_NULL_HANDLE;
      static VkAccelerationStructureKHR lastGodRayTlas = VK_NULL_HANDLE;
      static uint64_t lastGodRayTlasGen = 0u;

      if (g_tlas != VK_NULL_HANDLE &&
          (g_volumetricLightSet != lastGodRayTlasSet ||
           g_tlas != lastGodRayTlas ||
           (kCLOUD_DESCRIPTOR_GENERATION_GUARD &&
            lastGodRayTlasGen != g_volumetricCloudSetGeneration))) {
        VkAccelerationStructureKHR tlasHandle = g_tlas;
        VkWriteDescriptorSetAccelerationStructureKHR tlasDescriptor{};
        tlasDescriptor.sType =
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
        tlasDescriptor.accelerationStructureCount = 1u;
        tlasDescriptor.pAccelerationStructures = &tlasHandle;

        VkWriteDescriptorSet tlasWrite{};
        tlasWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        tlasWrite.pNext = &tlasDescriptor;
        tlasWrite.dstSet = g_volumetricLightSet;
        tlasWrite.dstBinding = 9u;
        tlasWrite.descriptorCount = 1u;
        tlasWrite.descriptorType =
            VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;

        vkUpdateDescriptorSets(g_device, 1u, &tlasWrite, 0u, nullptr);

        RTLog("[GODRAY TLAS] binding 9 rebound set=" +
              std::to_string(static_cast<unsigned long long>(
                  reinterpret_cast<uintptr_t>(g_volumetricLightSet))) +
              " tlas=" +
              std::to_string(static_cast<unsigned long long>(
                  reinterpret_cast<uintptr_t>(g_tlas))) +
              " instances=" + std::to_string(g_tlasInstanceCount));

        lastGodRayTlasSet = g_volumetricLightSet;
        lastGodRayTlas = g_tlas;
        lastGodRayTlasGen = g_volumetricCloudSetGeneration;
      }
    }

    {
      VkMemoryBarrier asReadBarrier{};
      asReadBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
      asReadBarrier.srcAccessMask =
          VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
      asReadBarrier.dstAccessMask =
          VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;

      vkCmdPipelineBarrier(
          cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u, &asReadBarrier, 0u,
          nullptr, 0u, nullptr);
    }

    // Optional diagnostic ray self-test (disabled by default; enable via
    // ORION_RAY_SELFTEST=1).
    static const bool raySelfTestEnabled = []() {
      const char *raw = std::getenv("ORION_RAY_SELFTEST");
      return raw != nullptr && raw[0] == '1';
    }();
    if (raySelfTestEnabled && volRestirEnabled() == 0u) {
      static VkBuffer selfTestBuffer = VK_NULL_HANDLE;
      static VkDeviceMemory selfTestMemory = VK_NULL_HANDLE;
      static float *selfTestMapped = nullptr;
      static VkDescriptorSetLayout selfTestSetLayout = VK_NULL_HANDLE;
      static VkDescriptorPool selfTestPool = VK_NULL_HANDLE;
      static VkDescriptorSet selfTestSet = VK_NULL_HANDLE;
      static VkPipelineLayout selfTestPipelineLayout = VK_NULL_HANDLE;
      static VkPipeline selfTestPipeline = VK_NULL_HANDLE;
      static bool selfTestBroken = false;
      static VkDescriptorSet selfTestBoundSet = VK_NULL_HANDLE;
      static VkAccelerationStructureKHR selfTestBoundTlas = VK_NULL_HANDLE;
      static uint32_t selfTestLastLoggedSerial = 0xFFFFFFFFu;

      if (!selfTestBroken && selfTestPipeline == VK_NULL_HANDLE) {
        try {
          createBuffer(g_device, g_physicalDevice, 64u,
                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                       selfTestBuffer, selfTestMemory);

          void *mapped = nullptr;
          check(vkMapMemory(g_device, selfTestMemory, 0u, VK_WHOLE_SIZE, 0u,
                            &mapped),
                "ray self test map failed");
          selfTestMapped = static_cast<float *>(mapped);

          VkDescriptorSetLayoutBinding bindings[3]{};
          bindings[0] = {0u, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u,
                         VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
          bindings[1] = {1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                         VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
          bindings[2] = {2u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                         VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

          VkDescriptorSetLayoutCreateInfo setLayoutInfo{
              VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
          setLayoutInfo.bindingCount = 3u;
          setLayoutInfo.pBindings = bindings;
          check(vkCreateDescriptorSetLayout(g_device, &setLayoutInfo, nullptr,
                                            &selfTestSetLayout),
                "ray self test set layout failed");

          VkDescriptorPoolSize poolSizes[3] = {
              {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u},
              {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u},
              {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u}};
          VkDescriptorPoolCreateInfo poolInfo{
              VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
          poolInfo.maxSets = 1u;
          poolInfo.poolSizeCount = 3u;
          poolInfo.pPoolSizes = poolSizes;
          check(vkCreateDescriptorPool(g_device, &poolInfo, nullptr,
                                       &selfTestPool),
                "ray self test pool failed");

          VkDescriptorSetAllocateInfo allocInfo{
              VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
          allocInfo.descriptorPool = selfTestPool;
          allocInfo.descriptorSetCount = 1u;
          allocInfo.pSetLayouts = &selfTestSetLayout;
          check(vkAllocateDescriptorSets(g_device, &allocInfo, &selfTestSet),
                "ray self test descriptor set failed");

          VkPipelineLayoutCreateInfo layoutInfo{
              VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
          layoutInfo.setLayoutCount = 1u;
          layoutInfo.pSetLayouts = &selfTestSetLayout;
          check(vkCreatePipelineLayout(g_device, &layoutInfo, nullptr,
                                       &selfTestPipelineLayout),
                "ray self test pipeline layout failed");

          const std::vector<uint8_t> code =
              loadSpv("shaders/ray_selftest.comp.spv");
          VkShaderModule module = createShaderModule(g_device, code);

          VkPipelineShaderStageCreateInfo stage{
              VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
          stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
          stage.module = module;
          stage.pName = "main";

          VkComputePipelineCreateInfo pipelineInfo{
              VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
          pipelineInfo.stage = stage;
          pipelineInfo.layout = selfTestPipelineLayout;

          const VkResult pipelineResult = vkCreateComputePipelines(
              g_device, getSharedPipelineCache(), 1u, &pipelineInfo, nullptr,
              &selfTestPipeline);
          vkDestroyShaderModule(g_device, module, nullptr);
          check(pipelineResult, "ray self test pipeline failed");

          RTLog("[RAYTEST] pipeline ready");
        } catch (...) {
          selfTestBroken = true;
          RTLog("[RAYTEST] setup failed (见 stderr)");
        }
      }

      if (selfTestPipeline != VK_NULL_HANDLE && g_tlas != VK_NULL_HANDLE &&
          g_cameraUboBuffer != VK_NULL_HANDLE && selfTestMapped != nullptr) {
        if (selfTestSet != selfTestBoundSet || g_tlas != selfTestBoundTlas) {
          VkAccelerationStructureKHR tlasHandle = g_tlas;
          VkWriteDescriptorSetAccelerationStructureKHR asi{
              VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
          asi.accelerationStructureCount = 1u;
          asi.pAccelerationStructures = &tlasHandle;

          VkDescriptorBufferInfo resultInfo{};
          resultInfo.buffer = selfTestBuffer;
          resultInfo.offset = 0u;
          resultInfo.range = VK_WHOLE_SIZE;

          VkDescriptorBufferInfo cameraInfo{};
          cameraInfo.buffer = g_cameraUboBuffer;
          cameraInfo.offset = 0u;
          cameraInfo.range = VK_WHOLE_SIZE;

          VkWriteDescriptorSet writes[3]{};
          writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       &asi,
                       selfTestSet,
                       0u,
                       0u,
                       1u,
                       VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
                       nullptr,
                       nullptr,
                       nullptr};
          writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       nullptr,
                       selfTestSet,
                       1u,
                       0u,
                       1u,
                       VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                       nullptr,
                       &resultInfo,
                       nullptr};
          writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       nullptr,
                       selfTestSet,
                       2u,
                       0u,
                       1u,
                       VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                       nullptr,
                       &cameraInfo,
                       nullptr};

          vkUpdateDescriptorSets(g_device, 3u, writes, 0u, nullptr);

          selfTestBoundSet = selfTestSet;
          selfTestBoundTlas = g_tlas;
        }

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          selfTestPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                selfTestPipelineLayout, 0u, 1u, &selfTestSet,
                                0u, nullptr);
        vkCmdDispatch(cmd, 1u, 1u, 1u);

        rtCheckpoint(cmd, "cloud:raytest");

        VkMemoryBarrier hostBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        hostBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        hostBarrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_HOST_BIT, 0u, 1u, &hostBarrier,
                             0u, nullptr, 0u, nullptr);

        if (g_perfL10FrameSerial % 600u == 0u &&
            selfTestLastLoggedSerial != g_perfL10FrameSerial) {
          selfTestLastLoggedSerial = g_perfL10FrameSerial;

          RTLog("[RAYTEST] camY=" + std::to_string(selfTestMapped[7]) +
                " | 向下射线命中(1/0) m04[TS]=" +
                std::to_string(selfTestMapped[0]) +
                " m04[T]=" + std::to_string(selfTestMapped[1]) +
                " m04[none]=" + std::to_string(selfTestMapped[2]) +
                " mFF[TS]=" + std::to_string(selfTestMapped[3]) +
                " mFF[T]=" + std::to_string(selfTestMapped[4]) +
                " mFF[none]=" + std::to_string(selfTestMapped[5]) +
                " | 组合0命中距离=" + std::to_string(selfTestMapped[6]));
        }
      }
    }

    static bool s_godRayDispatchLogged = false;
    const bool godRayWillDispatch =
        godRayHazePassEnabled() && underwaterGodRayActive &&
        g_volumetricLightPipeline != VK_NULL_HANDLE &&
        g_volumetricLightSet != VK_NULL_HANDLE;
    if (!s_godRayDispatchLogged) {
      s_godRayDispatchLogged = true;
      RTLog(
          "[GODRAY] gate enabled=" +
          std::to_string(godRayHazePassEnabled() ? 1 : 0) +
          " volRestir=" + std::to_string(volRestirEnabled()) + " pipe=" +
          std::to_string(g_volumetricLightPipeline != VK_NULL_HANDLE ? 1 : 0) +
          " set=" +
          std::to_string(g_volumetricLightSet != VK_NULL_HANDLE ? 1 : 0) +
          " master=" + std::to_string(g_godRayEnabled.load() ? 1 : 0) +
          " target=" + std::to_string(g_godRayWidth) + "x" +
          std::to_string(g_godRayHeight) +
          " dispatch=" + std::to_string(godRayWillDispatch ? 1 : 0));
    }

    if (godRayWillDispatch) {
      if (!volumeWritten) {
        VkImageSubresourceRange clearRange{};
        clearRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        clearRange.levelCount = 1u;
        clearRange.layerCount = 1u;
        const VkClearColorValue neutralColor{{0.0f, 0.0f, 0.0f, 1.0f}};
        vkCmdClearColorImage(cmd, g_godRayTargetImage, VK_IMAGE_LAYOUT_GENERAL,
                             &neutralColor, 1u, &clearRange);
        VkImageMemoryBarrier clearToCompute{};
        clearToCompute.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        clearToCompute.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        clearToCompute.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        clearToCompute.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        clearToCompute.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        clearToCompute.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        clearToCompute.dstAccessMask =
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        clearToCompute.image = g_godRayTargetImage;
        clearToCompute.subresourceRange = clearRange;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                             nullptr, 0u, nullptr, 1u, &clearToCompute);
      }

      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                        g_volumetricLightPipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                              g_volumetricLightPipelineLayout, 0u, 1u,
                              &g_volumetricLightSet, 0u, nullptr);
      vkCmdDispatch(cmd, (g_godRayWidth + 7u) / 8u, (g_godRayHeight + 7u) / 8u,
                    1u);

      rtCheckpoint(cmd, "cloud:vollight");
    }

    VkImageMemoryBarrier godRayReadBarrier{};
    godRayReadBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    godRayReadBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    godRayReadBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    godRayReadBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    godRayReadBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    godRayReadBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    godRayReadBarrier.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    godRayReadBarrier.image = g_godRayTargetImage;
    godRayReadBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    godRayReadBarrier.subresourceRange.levelCount = 1u;
    godRayReadBarrier.subresourceRange.layerCount = 1u;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0u, 0u, nullptr, 0u, nullptr, 1u, &godRayReadBarrier);

    VkImageMemoryBarrier godRaySceneBarrier = godRayReadBarrier;
    godRaySceneBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    godRaySceneBarrier.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    godRaySceneBarrier.image = g_rtOutputImage;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 1u, &godRaySceneBarrier);

    // 2026-11-18：与上面的 march 同步跳过（否则这里会把上一帧的陈旧内容
    // 合成进画面）。
    if (godRayHazePassEnabled()) {
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                        g_godRayCompositePipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                              g_godRayCompositePipelineLayout, 0u, 1u,
                              &g_godRayCompositeSet, 0u, nullptr);
      vkCmdDispatch(cmd, (g_rtOutputWidth + 7u) / 8u,
                    (g_rtOutputHeight + 7u) / 8u, 1u);

      rtCheckpoint(cmd, "cloud:godray");
    }

    if (godRayHazePassEnabled() && volRestirEnabled() == 0u &&
        g_godRayHistoryImage != VK_NULL_HANDLE &&
        g_godRayWidth == g_rtOutputWidth &&
        g_godRayHeight == g_rtOutputHeight) {
      VkImageCopy godRayCopy{};
      godRayCopy.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      godRayCopy.srcSubresource.layerCount = 1u;
      godRayCopy.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      godRayCopy.dstSubresource.layerCount = 1u;
      godRayCopy.extent = {g_godRayWidth, g_godRayHeight, 1u};
      vkCmdCopyImage(cmd, g_godRayTargetImage, VK_IMAGE_LAYOUT_GENERAL,
                     g_godRayHistoryImage, VK_IMAGE_LAYOUT_GENERAL, 1u,
                     &godRayCopy);
    }

    static const bool godRayProbeOn = []() {
      const char *raw = std::getenv("ORION_GODRAY_PROBE");
      return raw != nullptr && raw[0] == '1';
    }();
    if (godRayProbeOn) {
      godRayProbe(cmd);
    }
  }
  return volumeWritten;
}

// ============================================================
// 2026-11-16：远带云在 RR 之后按显示分辨率合成。
//
// 为什么放这里：RR 的输出图（display 分辨率）只有 slEvaluate 之后才有效。
// 云是低频内容，不需要 RR 的去噪；而在超性能档下让 RR 把 render 分辨率的
// 云上采样 3~4 倍，等于把云糊成一片。距离分带后：
//   · 近带（云命中距离 < splitDistance）留在 RR 输入，交给 RR 在同一分辨率、
//     同一时域里处理 ⇒ 云穿过建筑 / 飞进云里这类深度交叠不会缺遮挡；
//   · 远带在这里直接合成 ⇒ 细节上限由云 pass 分辨率决定，与 RR 挡位解耦。
//
// 遮挡：shader 里用"render 深度 footprint 取 min"的保守判据（见
// farBandMinSceneDistance），宁可轮廓外少画 1~2 像素，也不把云溢到前景。
// ============================================================

void recordCloudFarBandComposite(VkCommandBuffer cmd) {
  if (cmd == VK_NULL_HANDLE || !cloudFarBandSplitActive()) {
    return;
  }

  if (g_volumetricCloudCompositePipeline == VK_NULL_HANDLE ||
      g_volumetricCloudCompositeSet == VK_NULL_HANDLE ||
      g_volumetricCloudCompositePipelineLayout == VK_NULL_HANDLE ||
      g_dlssOutputView == VK_NULL_HANDLE ||
      g_volumetricCloudResolvedImage == VK_NULL_HANDLE ||
      g_dlssOutputWidth == 0u || g_dlssOutputHeight == 0u) {
    return;
  }

  {
    static bool s_farBandEnterLogged = false;

    if (!s_farBandEnterLogged) {
      s_farBandEnterLogged = true;

      RTLogFlushed("[CLOUD FARBAND] armed split=" +
                   std::to_string(cloudFarBandSplitDistance()) +
                   " output=" + std::to_string(g_dlssOutputWidth) + "x" +
                   std::to_string(g_dlssOutputHeight) +
                   " render=" + std::to_string(g_rtOutputWidth) + "x" +
                   std::to_string(g_rtOutputHeight));
    }
  }

  // 2026-11-16：只在本帧云链真的跑过时合成，否则会把上一帧的云再叠一遍。
  if (g_cloudCompositeFrameSerial != g_perfL10FrameSerial) {
    return;
  }

  // 本帧 RR/SR 必须真的产出了新输出（eWarnOutOfVRAM 会沿用旧图）。
  if (!g_slOutputFreshThisFrame.load(std::memory_order_relaxed)) {
    return;
  }

  // 屏障假设 GENERAL->GENERAL；RR 刚切换 / 布局未就绪的帧直接跳过。
  if (g_dlssOutputLayout != VK_IMAGE_LAYOUT_GENERAL) {
    return;
  }

  refreshCloudCompositeTargets();

  {
    // 过了全部守卫 ⇒ 本帧真的会发这一发 dispatch。
    static bool s_farBandDispatchLogged = false;

    if (!s_farBandDispatchLogged) {
      s_farBandDispatchLogged = true;

      RTLogFlushed("[CLOUD FARBAND] dispatch split=" +
                   std::to_string(cloudFarBandSplitDistance()) +
                   " output=" + std::to_string(g_dlssOutputWidth) + "x" +
                   std::to_string(g_dlssOutputHeight) +
                   " cloud=" + std::to_string(g_volumetricCloudWidth) + "x" +
                   std::to_string(g_volumetricCloudHeight) +
                   " render=" + std::to_string(g_rtOutputWidth) + "x" +
                   std::to_string(g_rtOutputHeight));
    }
  }

  VkImageMemoryBarrier barriers[2]{};

  for (VkImageMemoryBarrier &barrier : barriers) {
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.srcAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    barrier.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1u;
    barrier.subresourceRange.layerCount = 1u;
  }

  barriers[0].image = g_dlssOutputImage;
  barriers[1].image = currentCloudResolvedImage();
  barriers[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 2u, barriers);

  const bool srSizeOk = (g_cloudSrHistoryImage != VK_NULL_HANDLE &&
                         g_cloudSrCurrentImage != VK_NULL_HANDLE &&
                         g_cloudSrHistoryWidth == g_dlssOutputWidth &&
                         g_cloudSrHistoryHeight == g_dlssOutputHeight);
  bool srClearedThisFrame = false;
  if (srSizeOk && (!g_cloudSrHistoryLayoutReady ||
                   g_cloudSrHistoryNeedsClear.exchange(false))) {
    VkImageMemoryBarrier srInitBars[2]{};
    for (uint32_t i = 0u; i < 2u; ++i) {
      srInitBars[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      srInitBars[i].oldLayout = g_cloudSrHistoryLayoutReady
                                    ? VK_IMAGE_LAYOUT_GENERAL
                                    : VK_IMAGE_LAYOUT_UNDEFINED;
      srInitBars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
      srInitBars[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      srInitBars[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      srInitBars[i].image =
          (i == 0u) ? g_cloudSrHistoryImage : g_cloudSrCurrentImage;
      srInitBars[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                        1u};
      srInitBars[i].srcAccessMask =
          g_cloudSrHistoryLayoutReady ? VK_ACCESS_SHADER_READ_BIT : 0u;
      srInitBars[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    }
    vkCmdPipelineBarrier(cmd,
                         g_cloudSrHistoryLayoutReady
                             ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                             : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                         nullptr, 2u, srInitBars);
    const VkClearColorValue neutralSr{{0.0f, 0.0f, 0.0f, 1.0f}};
    vkCmdClearColorImage(cmd, g_cloudSrHistoryImage, VK_IMAGE_LAYOUT_GENERAL,
                         &neutralSr, 1u, &srInitBars[0].subresourceRange);
    vkCmdClearColorImage(cmd, g_cloudSrCurrentImage, VK_IMAGE_LAYOUT_GENERAL,
                         &neutralSr, 1u, &srInitBars[1].subresourceRange);
    for (uint32_t i = 0u; i < 2u; ++i) {
      srInitBars[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      srInitBars[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      srInitBars[i].dstAccessMask =
          (i == 0u) ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_SHADER_WRITE_BIT;
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 2u, srInitBars);
    g_cloudSrHistoryLayoutReady = true;
    g_cloudSrHistoryValid = false;
    srClearedThisFrame = true;
  }

  CloudCompositePush push{};
  push.lodCloudValid = bindCompositeCloudShadow();
  push.splitDistance = cloudFarBandSplitDistance();
  push.mode = 1.0f;
  push.whiteScale = (hdrOutputActive() ? AE_HDR_CLOUD_WHITE_SCALE : 1.0f) *
                    std::exp2(-g_cgExposureEV.load()) * g_cloudShoulderScale;
  push.neuralSrStrength = g_cloudNeuralSrStrength.load();
  push.srHistoryValid =
      (srSizeOk && g_cloudSrHistoryValid && !srClearedThisFrame) ? 1.0f : 0.0f;

  VkDescriptorSet farCompositeSet =
      ((g_cloudPingPongSlot & 1u) != 0u &&
       g_volumetricCloudCompositeSetAlt != VK_NULL_HANDLE)
          ? g_volumetricCloudCompositeSetAlt
          : g_volumetricCloudCompositeSet;
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    g_volumetricCloudCompositePipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_volumetricCloudCompositePipelineLayout, 0u, 1u,
                          &farCompositeSet, 0u, nullptr);
  vkCmdPushConstants(cmd, g_volumetricCloudCompositePipelineLayout,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(push), &push);
  vkCmdDispatch(cmd, (g_dlssOutputWidth + 7u) / 8u,
                (g_dlssOutputHeight + 7u) / 8u, 1u);

  if (srSizeOk) {
    VkImageMemoryBarrier srCopyBars[2]{};
    for (uint32_t i = 0u; i < 2u; ++i) {
      srCopyBars[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      srCopyBars[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      srCopyBars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
      srCopyBars[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      srCopyBars[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      srCopyBars[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                        1u};
    }
    srCopyBars[0].image = g_cloudSrCurrentImage;
    srCopyBars[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    srCopyBars[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    srCopyBars[1].image = g_cloudSrHistoryImage;
    srCopyBars[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    srCopyBars[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                         nullptr, 2u, srCopyBars);
    VkImageCopy srCopy{};
    srCopy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    srCopy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    srCopy.extent = {g_dlssOutputWidth, g_dlssOutputHeight, 1u};
    vkCmdCopyImage(cmd, g_cloudSrCurrentImage, VK_IMAGE_LAYOUT_GENERAL,
                   g_cloudSrHistoryImage, VK_IMAGE_LAYOUT_GENERAL, 1u, &srCopy);
    srCopyBars[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    srCopyBars[0].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    srCopyBars[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    srCopyBars[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 2u, srCopyBars);
    g_cloudSrHistoryValid = true;
  }
}

void destroyVolumetricCloudResources() {
  if (g_device != VK_NULL_HANDLE) {
    const VkResult idleResult = vkDeviceWaitIdle(g_device);
    if (idleResult != VK_SUCCESS) {
      RTLog("[CLOUD] vkDeviceWaitIdle before rebuild returned " +
            std::to_string(static_cast<int>(idleResult)));
      logDeviceFaultDiagnostics("cloudRebuild/vkDeviceWaitIdle");
    }
    if (g_volumetricCloudRenderPipelineV3)
      vkDestroyPipeline(g_device, g_volumetricCloudRenderPipelineV3, nullptr);
    if (g_volumetricCloudResolvePipeline)
      vkDestroyPipeline(g_device, g_volumetricCloudResolvePipeline, nullptr);
    if (g_volumetricCloudCompositePipeline)
      vkDestroyPipeline(g_device, g_volumetricCloudCompositePipeline, nullptr);
    if (g_volumetricLightPipeline)
      vkDestroyPipeline(g_device, g_volumetricLightPipeline, nullptr);
    if (g_volumetricCloudRenderPipelineLayout)
      vkDestroyPipelineLayout(g_device, g_volumetricCloudRenderPipelineLayout,
                              nullptr);
    if (g_volumetricCloudResolvePipelineLayout)
      vkDestroyPipelineLayout(g_device, g_volumetricCloudResolvePipelineLayout,
                              nullptr);
    if (g_volumetricCloudCompositePipelineLayout)
      vkDestroyPipelineLayout(
          g_device, g_volumetricCloudCompositePipelineLayout, nullptr);
    if (g_volumetricLightPipelineLayout)
      vkDestroyPipelineLayout(g_device, g_volumetricLightPipelineLayout,
                              nullptr);
    if (g_volumetricCloudDescriptorPool)
      vkDestroyDescriptorPool(g_device, g_volumetricCloudDescriptorPool,
                              nullptr);
    if (g_volumetricCloudRenderSetLayout)
      vkDestroyDescriptorSetLayout(g_device, g_volumetricCloudRenderSetLayout,
                                   nullptr);
    if (g_volumetricCloudResolveSetLayout)
      vkDestroyDescriptorSetLayout(g_device, g_volumetricCloudResolveSetLayout,
                                   nullptr);
    if (g_volumetricCloudCompositeSetLayout)
      vkDestroyDescriptorSetLayout(
          g_device, g_volumetricCloudCompositeSetLayout, nullptr);
    if (g_volumetricLightSetLayout)
      vkDestroyDescriptorSetLayout(g_device, g_volumetricLightSetLayout,
                                   nullptr);
    if (g_volumetricCloudAtrousPipeline)
      vkDestroyPipeline(g_device, g_volumetricCloudAtrousPipeline, nullptr);
    if (g_volumetricCloudAtrousPipelineLayout)
      vkDestroyPipelineLayout(g_device, g_volumetricCloudAtrousPipelineLayout,
                              nullptr);
    if (g_volumetricCloudAtrousDescriptorPool)
      vkDestroyDescriptorPool(g_device, g_volumetricCloudAtrousDescriptorPool,
                              nullptr);
    if (g_volumetricCloudAtrousSetLayout)
      vkDestroyDescriptorSetLayout(g_device, g_volumetricCloudAtrousSetLayout,
                                   nullptr);
    // 2026-11-15：froxel 重构的资源销毁。
    if (g_fogFroxelCompositePipeline)
      vkDestroyPipeline(g_device, g_fogFroxelCompositePipeline, nullptr);
    if (g_fogFroxelCompositePipelineLayout)
      vkDestroyPipelineLayout(g_device, g_fogFroxelCompositePipelineLayout,
                              nullptr);
    if (g_fogFroxelLightPipeline)
      vkDestroyPipeline(g_device, g_fogFroxelLightPipeline, nullptr);
    if (g_fogFroxelLightPipelineLayout)
      vkDestroyPipelineLayout(g_device, g_fogFroxelLightPipelineLayout,
                              nullptr);
    if (g_fogScreenApplyPipeline)
      vkDestroyPipeline(g_device, g_fogScreenApplyPipeline, nullptr);
    if (g_fogScreenApplyPipelineLayout)
      vkDestroyPipelineLayout(g_device, g_fogScreenApplyPipelineLayout,
                              nullptr);
    if (g_fogScreenMarchPipeline)
      vkDestroyPipeline(g_device, g_fogScreenMarchPipeline, nullptr);
    if (g_fogScreenMarchPipelineLayout)
      vkDestroyPipelineLayout(g_device, g_fogScreenMarchPipelineLayout,
                              nullptr);
    g_fogScreenApplyPipeline = VK_NULL_HANDLE;
    g_fogScreenApplyPipelineLayout = VK_NULL_HANDLE;
    g_fogScreenMarchPipeline = VK_NULL_HANDLE;
    g_fogScreenMarchPipelineLayout = VK_NULL_HANDLE;
    if (g_rainGroundPipeline)
      vkDestroyPipeline(g_device, g_rainGroundPipeline, nullptr);
    s_worldFogTimer.destroy();
    s_cloudShadowTimer.destroy();
    s_cloudMsTimer.destroy();
    s_cloudMarchTimer.destroy();
    s_cloudResolveTimer.destroy();
    if (s_worldFog) {
      vkDestroyBuffer(g_device,s_worldFog,nullptr);
      vkFreeMemory(g_device,s_worldFogMemory,nullptr);
      s_worldFog=VK_NULL_HANDLE;
      s_worldFogMemory=VK_NULL_HANDLE;
      s_worldFogWarm=false;
    }
    if (g_lodFogShadowBuffer) {
      vkDestroyBuffer(g_device, g_lodFogShadowBuffer, nullptr);
      vkFreeMemory(g_device, s_lodFogShadowMemory, nullptr);
      g_lodFogShadowBuffer = VK_NULL_HANDLE;
      s_lodFogShadowMemory = VK_NULL_HANDLE;
      ++g_lodFogShadowGeneration;
    }
    if (g_rainGroundBuffer)
      vkDestroyBuffer(g_device, g_rainGroundBuffer, nullptr);
    if (g_rainGroundMemory)
      vkFreeMemory(g_device, g_rainGroundMemory, nullptr);
    g_rainGroundPipeline = VK_NULL_HANDLE;
    g_rainGroundBuffer = VK_NULL_HANDLE;
    g_rainGroundMemory = VK_NULL_HANDLE;
    g_rainGroundBank = -1;
    if (g_fogFroxelDensityPipeline)
      vkDestroyPipeline(g_device, g_fogFroxelDensityPipeline, nullptr);
    if (g_fogFroxelDensityPipelineLayout)
      vkDestroyPipelineLayout(g_device, g_fogFroxelDensityPipelineLayout,
                              nullptr);
    if (g_fogOnlineResidualPipeline)
      vkDestroyPipeline(g_device, g_fogOnlineResidualPipeline, nullptr);
    if (g_fogOnlineResidualPipelineLayout)
      vkDestroyPipelineLayout(g_device, g_fogOnlineResidualPipelineLayout,
                              nullptr);
    if (g_fogOnlineResidualPool)
      vkDestroyDescriptorPool(g_device, g_fogOnlineResidualPool, nullptr);
    if (g_fogOnlineResidualSetLayout)
      vkDestroyDescriptorSetLayout(g_device, g_fogOnlineResidualSetLayout,
                                   nullptr);
    if (g_fogOnlineResidualView)
      vkDestroyImageView(g_device, g_fogOnlineResidualView, nullptr);
    if (g_fogOnlineResidualImage)
      vkDestroyImage(g_device, g_fogOnlineResidualImage, nullptr);
    if (g_fogOnlineResidualMemory)
      vkFreeMemory(g_device, g_fogOnlineResidualMemory, nullptr);
    g_fogOnlineResidualPipeline = VK_NULL_HANDLE;
    g_fogOnlineResidualPipelineLayout = VK_NULL_HANDLE;
    g_fogOnlineResidualPool = VK_NULL_HANDLE;
    g_fogOnlineResidualSetLayout = VK_NULL_HANDLE;
    g_fogOnlineResidualSet = VK_NULL_HANDLE;
    g_fogOnlineResidualView = VK_NULL_HANDLE;
    g_fogOnlineResidualImage = VK_NULL_HANDLE;
    g_fogOnlineResidualMemory = VK_NULL_HANDLE;
    g_fogOnlineResidualFailed = false;
    g_fogOnlineResidualNeedsClear.store(true);
    g_fogOnlineResidualBoundCam = VK_NULL_HANDLE;
    g_fogOnlineResidualBoundTlas = VK_NULL_HANDLE;
    g_fogOnlineResidualBoundCloudShadow = VK_NULL_HANDLE;
    g_fogOnlineResidualBoundDensity = VK_NULL_HANDLE;
    g_fogOnlineResidualBoundSky = VK_NULL_HANDLE;
    g_fogOnlineResidualBoundOut = VK_NULL_HANDLE;
    if (g_fogFroxelShadowView)
      vkDestroyImageView(g_device, g_fogFroxelShadowView, nullptr);
    if (g_fogFroxelShadowImage)
      vkDestroyImage(g_device, g_fogFroxelShadowImage, nullptr);
    if (g_fogFroxelShadowMemory)
      vkFreeMemory(g_device, g_fogFroxelShadowMemory, nullptr);
    if (g_fogFroxelLightHistoryView)
      vkDestroyImageView(g_device, g_fogFroxelLightHistoryView, nullptr);
    if (g_fogFroxelLightHistoryImage)
      vkDestroyImage(g_device, g_fogFroxelLightHistoryImage, nullptr);
    if (g_fogFroxelLightHistoryMemory)
      vkFreeMemory(g_device, g_fogFroxelLightHistoryMemory, nullptr);
    if (g_fogFroxelIntegratedView)
      vkDestroyImageView(g_device, g_fogFroxelIntegratedView, nullptr);
    if (g_fogFroxelIntegratedImage)
      vkDestroyImage(g_device, g_fogFroxelIntegratedImage, nullptr);
    if (g_fogFroxelIntegratedMemory)
      vkFreeMemory(g_device, g_fogFroxelIntegratedMemory, nullptr);
    if (g_fogNeuralMsWeightsBuffer)
      vkDestroyBuffer(g_device, g_fogNeuralMsWeightsBuffer, nullptr);
    if (g_fogNeuralMsWeightsMemory)
      vkFreeMemory(g_device, g_fogNeuralMsWeightsMemory, nullptr);
    g_fogNeuralMsWeightsBuffer = VK_NULL_HANDLE;
    g_fogNeuralMsWeightsMemory = VK_NULL_HANDLE;
    if (g_cloudSrNeuralWeightsBuffer)
      vkDestroyBuffer(g_device, g_cloudSrNeuralWeightsBuffer, nullptr);
    if (g_cloudSrNeuralWeightsMemory)
      vkFreeMemory(g_device, g_cloudSrNeuralWeightsMemory, nullptr);
    g_cloudSrNeuralWeightsBuffer = VK_NULL_HANDLE;
    g_cloudSrNeuralWeightsMemory = VK_NULL_HANDLE;
    if (g_cloudResolveNeuralWeightsBuffer)
      vkDestroyBuffer(g_device, g_cloudResolveNeuralWeightsBuffer, nullptr);
    if (g_cloudResolveNeuralWeightsMemory)
      vkFreeMemory(g_device, g_cloudResolveNeuralWeightsMemory, nullptr);
    g_cloudResolveNeuralWeightsBuffer = VK_NULL_HANDLE;
    g_cloudResolveNeuralWeightsMemory = VK_NULL_HANDLE;
    if (g_cloudSrHistoryView)
      vkDestroyImageView(g_device, g_cloudSrHistoryView, nullptr);
    if (g_cloudSrHistoryImage)
      vkDestroyImage(g_device, g_cloudSrHistoryImage, nullptr);
    if (g_cloudSrHistoryMemory)
      vkFreeMemory(g_device, g_cloudSrHistoryMemory, nullptr);
    if (g_cloudSrCurrentView)
      vkDestroyImageView(g_device, g_cloudSrCurrentView, nullptr);
    if (g_cloudSrCurrentImage)
      vkDestroyImage(g_device, g_cloudSrCurrentImage, nullptr);
    if (g_cloudSrCurrentMemory)
      vkFreeMemory(g_device, g_cloudSrCurrentMemory, nullptr);
    g_cloudSrHistoryView = VK_NULL_HANDLE;
    g_cloudSrHistoryImage = VK_NULL_HANDLE;
    g_cloudSrHistoryMemory = VK_NULL_HANDLE;
    g_cloudSrCurrentView = VK_NULL_HANDLE;
    g_cloudSrCurrentImage = VK_NULL_HANDLE;
    g_cloudSrCurrentMemory = VK_NULL_HANDLE;
    g_cloudSrHistoryWidth = 0u;
    g_cloudSrHistoryHeight = 0u;
    g_cloudSrHistoryLayoutReady = false;
    g_cloudSrHistoryValid = false;
    g_cloudSrHistoryNeedsClear.store(true);
    g_fogFroxelLightPipeline = VK_NULL_HANDLE;
    g_fogFroxelLightPipelineLayout = VK_NULL_HANDLE;
    g_fogFroxelShadowView = VK_NULL_HANDLE;
    g_fogFroxelShadowImage = VK_NULL_HANDLE;
    g_fogFroxelShadowMemory = VK_NULL_HANDLE;
    g_fogFroxelLightHistoryView = VK_NULL_HANDLE;
    g_fogFroxelLightHistoryImage = VK_NULL_HANDLE;
    g_fogFroxelLightHistoryMemory = VK_NULL_HANDLE;
    g_fogFroxelIntegratedView = VK_NULL_HANDLE;
    g_fogFroxelIntegratedImage = VK_NULL_HANDLE;
    g_fogFroxelIntegratedMemory = VK_NULL_HANDLE;
    g_fogFroxelWidth = 0u;
    g_fogFroxelHeight = 0u;
    g_fogFroxelFrameSerial = ~0ull;
    g_fogFroxelHistoryNeedsClear.store(true);
    if (g_fogScreenDistView)
      vkDestroyImageView(g_device, g_fogScreenDistView, nullptr);
    if (g_fogScreenDistImage)
      vkDestroyImage(g_device, g_fogScreenDistImage, nullptr);
    if (g_fogScreenDistMemory)
      vkFreeMemory(g_device, g_fogScreenDistMemory, nullptr);
    if (g_fogScreenColorView)
      vkDestroyImageView(g_device, g_fogScreenColorView, nullptr);
    if (g_fogScreenColorImage)
      vkDestroyImage(g_device, g_fogScreenColorImage, nullptr);
    if (g_fogScreenColorMemory)
      vkFreeMemory(g_device, g_fogScreenColorMemory, nullptr);
    if (g_fogFroxelDensityView)
      vkDestroyImageView(g_device, g_fogFroxelDensityView, nullptr);
    if (g_fogFroxelDensityImage)
      vkDestroyImage(g_device, g_fogFroxelDensityImage, nullptr);
    if (g_fogFroxelDensityMemory)
      vkFreeMemory(g_device, g_fogFroxelDensityMemory, nullptr);
    g_fogFroxelCompositePipeline = VK_NULL_HANDLE;
    g_fogFroxelCompositePipelineLayout = VK_NULL_HANDLE;
    g_fogFroxelDensityPipeline = VK_NULL_HANDLE;
    g_fogFroxelDensityPipelineLayout = VK_NULL_HANDLE;
    g_fogScreenDistView = VK_NULL_HANDLE;
    g_fogScreenDistImage = VK_NULL_HANDLE;
    g_fogScreenDistMemory = VK_NULL_HANDLE;
    g_fogScreenColorView = VK_NULL_HANDLE;
    g_fogScreenColorImage = VK_NULL_HANDLE;
    g_fogScreenColorMemory = VK_NULL_HANDLE;
    g_fogFroxelDensityView = VK_NULL_HANDLE;
    g_fogFroxelDensityImage = VK_NULL_HANDLE;
    g_fogFroxelDensityMemory = VK_NULL_HANDLE;
    if (g_volumetricCloudSampler)
      vkDestroySampler(g_device, g_volumetricCloudSampler, nullptr);
    if (g_volumetricCloudHistoryDepthView)
      vkDestroyImageView(g_device, g_volumetricCloudHistoryDepthView, nullptr);
    if (g_volumetricCloudHistoryDepthImage)
      vkDestroyImage(g_device, g_volumetricCloudHistoryDepthImage, nullptr);
    if (g_volumetricCloudHistoryDepthMemory)
      vkFreeMemory(g_device, g_volumetricCloudHistoryDepthMemory, nullptr);
    if (g_volumetricCloudResolvedDepthView)
      vkDestroyImageView(g_device, g_volumetricCloudResolvedDepthView, nullptr);
    if (g_volumetricCloudResolvedDepthImage)
      vkDestroyImage(g_device, g_volumetricCloudResolvedDepthImage, nullptr);
    if (g_volumetricCloudResolvedDepthMemory)
      vkFreeMemory(g_device, g_volumetricCloudResolvedDepthMemory, nullptr);
    if (g_volumetricCloudDepthView)
      vkDestroyImageView(g_device, g_volumetricCloudDepthView, nullptr);
    if (g_volumetricCloudDepthImage)
      vkDestroyImage(g_device, g_volumetricCloudDepthImage, nullptr);
    if (g_volumetricCloudDepthMemory)
      vkFreeMemory(g_device, g_volumetricCloudDepthMemory, nullptr);
    if (g_volumetricCloudHistoryView)
      vkDestroyImageView(g_device, g_volumetricCloudHistoryView, nullptr);
    if (g_volumetricCloudHistoryImage)
      vkDestroyImage(g_device, g_volumetricCloudHistoryImage, nullptr);
    if (g_volumetricCloudHistoryMemory)
      vkFreeMemory(g_device, g_volumetricCloudHistoryMemory, nullptr);
    if (g_volumetricCloudResolvedView)
      vkDestroyImageView(g_device, g_volumetricCloudResolvedView, nullptr);
    if (g_volumetricCloudResolvedImage)
      vkDestroyImage(g_device, g_volumetricCloudResolvedImage, nullptr);
    if (g_volumetricCloudResolvedMemory)
      vkFreeMemory(g_device, g_volumetricCloudResolvedMemory, nullptr);
    if (g_volumetricCloudView)
      vkDestroyImageView(g_device, g_volumetricCloudView, nullptr);
    if (g_volumetricCloudImage)
      vkDestroyImage(g_device, g_volumetricCloudImage, nullptr);
    if (g_volumetricCloudMemory)
      vkFreeMemory(g_device, g_volumetricCloudMemory, nullptr);
    g_volumetricCloudImage = VK_NULL_HANDLE;
    g_volumetricCloudMemory = VK_NULL_HANDLE;
    g_volumetricCloudView = VK_NULL_HANDLE;
    g_volumetricCloudHistoryImage = VK_NULL_HANDLE;
    g_volumetricCloudHistoryMemory = VK_NULL_HANDLE;
    g_volumetricCloudHistoryView = VK_NULL_HANDLE;
    g_volumetricCloudResolvedImage = VK_NULL_HANDLE;
    g_volumetricCloudResolvedMemory = VK_NULL_HANDLE;
    g_volumetricCloudResolvedView = VK_NULL_HANDLE;
    g_volumetricCloudDepthImage = VK_NULL_HANDLE;
    g_volumetricCloudDepthMemory = VK_NULL_HANDLE;
    g_volumetricCloudDepthView = VK_NULL_HANDLE;
    g_volumetricCloudHistoryDepthImage = VK_NULL_HANDLE;
    g_volumetricCloudHistoryDepthMemory = VK_NULL_HANDLE;
    g_volumetricCloudHistoryDepthView = VK_NULL_HANDLE;
    g_volumetricCloudSampler = VK_NULL_HANDLE;
    ++g_rrGuideViewGeneration;
    if (g_godRayCompositePipeline)
      vkDestroyPipeline(g_device, g_godRayCompositePipeline, nullptr);
    if (g_godRayCompositePipelineLayout)
      vkDestroyPipelineLayout(g_device, g_godRayCompositePipelineLayout,
                              nullptr);
    if (g_godRayDescriptorPool)
      vkDestroyDescriptorPool(g_device, g_godRayDescriptorPool, nullptr);
    if (g_godRayCompositeSetLayout)
      vkDestroyDescriptorSetLayout(g_device, g_godRayCompositeSetLayout,
                                   nullptr);
    if (g_godRayHistoryView)
      vkDestroyImageView(g_device, g_godRayHistoryView, nullptr);
    if (g_godRayHistoryImage)
      vkDestroyImage(g_device, g_godRayHistoryImage, nullptr);
    if (g_godRayHistoryMemory)
      vkFreeMemory(g_device, g_godRayHistoryMemory, nullptr);
    if (g_godRayTargetView)
      vkDestroyImageView(g_device, g_godRayTargetView, nullptr);
    if (g_godRayTargetImage)
      vkDestroyImage(g_device, g_godRayTargetImage, nullptr);
    if (g_godRayTargetMemory)
      vkFreeMemory(g_device, g_godRayTargetMemory, nullptr);

    g_volumetricCloudRenderSetLayout = VK_NULL_HANDLE;
    g_volumetricCloudResolveSetLayout = VK_NULL_HANDLE;
    g_volumetricCloudCompositeSetLayout = VK_NULL_HANDLE;
    g_volumetricCloudDescriptorPool = VK_NULL_HANDLE;
    g_volumetricCloudRenderSet = VK_NULL_HANDLE;
    g_volumetricCloudResolveSet = VK_NULL_HANDLE;
    g_volumetricCloudCompositeSet = VK_NULL_HANDLE;
    g_volumetricCloudResolveSetAlt = VK_NULL_HANDLE;
    g_volumetricCloudCompositeSetAlt = VK_NULL_HANDLE;
    g_cloudPingPongSlot = 0u;
    g_volumetricCloudRenderPipelineLayout = VK_NULL_HANDLE;
    g_volumetricCloudResolvePipelineLayout = VK_NULL_HANDLE;
    g_volumetricCloudCompositePipelineLayout = VK_NULL_HANDLE;
    g_volumetricCloudRenderPipelineV3 = VK_NULL_HANDLE;
    g_volumetricCloudResolvePipeline = VK_NULL_HANDLE;
    g_volumetricCloudCompositePipeline = VK_NULL_HANDLE;
    g_volumetricCloudAtrousPipeline = VK_NULL_HANDLE;
    g_volumetricCloudAtrousPipelineLayout = VK_NULL_HANDLE;
    g_volumetricCloudAtrousDescriptorPool = VK_NULL_HANDLE;
    g_volumetricCloudAtrousSetLayout = VK_NULL_HANDLE;
    g_volumetricCloudAtrousSetForward = VK_NULL_HANDLE;
    g_volumetricCloudAtrousSetBackward = VK_NULL_HANDLE;
    g_volumetricLightPipeline = VK_NULL_HANDLE;
    g_volumetricLightPipelineLayout = VK_NULL_HANDLE;
    g_volumetricLightSetLayout = VK_NULL_HANDLE;
    g_volumetricLightSet = VK_NULL_HANDLE;
    g_volumetricCloudWidth = 0u;
    g_volumetricCloudHeight = 0u;
    g_volumetricCloudBoundRenderWidth = 0u;
    g_volumetricCloudBoundRenderHeight = 0u;
    g_volumetricCloudBoundOutputWidth = 0u;
    g_volumetricCloudBoundOutputHeight = 0u;
    g_volumetricCloudLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    g_volumetricCloudHistoryLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    g_volumetricCloudResolvedLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    g_volumetricCloudDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    g_volumetricCloudResolvedDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    g_volumetricCloudResolvedDepthView = VK_NULL_HANDLE;
    g_volumetricCloudResolvedDepthImage = VK_NULL_HANDLE;
    g_volumetricCloudResolvedDepthMemory = VK_NULL_HANDLE;
    g_volumetricCloudHistoryDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    g_volumetricCloudHistoryNeedsClear.store(true);
    g_godRayCompositePipeline = VK_NULL_HANDLE;
    g_godRayCompositePipelineLayout = VK_NULL_HANDLE;
    g_godRayDescriptorPool = VK_NULL_HANDLE;
    g_godRayCompositeSetLayout = VK_NULL_HANDLE;
    g_godRayCompositeSet = VK_NULL_HANDLE;
    g_godRayTargetView = VK_NULL_HANDLE;
    g_godRayTargetImage = VK_NULL_HANDLE;
    g_godRayTargetMemory = VK_NULL_HANDLE;
    g_godRayHistoryView = VK_NULL_HANDLE;
    g_godRayHistoryImage = VK_NULL_HANDLE;
    g_godRayHistoryMemory = VK_NULL_HANDLE;
    g_godRayTargetLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    g_godRayHistoryLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    g_godRayHistoryNeedsClear.store(true);
    g_godRayWidth = 0u;
    g_godRayHeight = 0u;
    g_cloudCompositeBoundNear = VK_NULL_HANDLE;
    g_cloudCompositeBoundFar = VK_NULL_HANDLE;
    g_cloudSkyLutBoundView = VK_NULL_HANDLE;
    g_cloudSkyLutBoundSet = VK_NULL_HANDLE;
    g_cloudSkyLutBoundGen = 0u;
    g_cloudShadowBoundSet = VK_NULL_HANDLE;
    g_cloudShadowBoundGen = 0u;
    g_cloudShadowLightBoundSet = VK_NULL_HANDLE;
    g_cloudShadowLightBoundGen = 0u;
    g_cloudMsCacheBoundSet = VK_NULL_HANDLE;
    g_cloudMsCacheBoundGen = 0u;
    ++g_volumetricCloudSetGeneration;
  }
}
