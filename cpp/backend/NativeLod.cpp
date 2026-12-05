// Orion backend — Built-in Far-Field LOD Engine (NativeLod Phase 1)
// 统一 5 级硬件光栅架构：8-Byte/Quad SSBO Vertex Pulling、5 分区无驱逐地平线池、
// Per-Chunk 128x128 占用掩码精准裁剪、真实资源包图集平铺与 Mip4 平滑退化。

#include "OrionInternal.h"
#include "TrackingHooks.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
constexpr uint32_t ORION_LOD_MAX_LEVELS = 5u;
constexpr uint32_t ORION_LOD_QUAD_BYTES = 8u;
constexpr uint32_t ORION_LOD_SLICE_DIM = 32u;

// 5 分区 SSBO 池（单位：Quad 数；合计 29,360,128 Quads = 224 MB）
constexpr uint32_t ORION_LOD_LEVEL_QUADS[ORION_LOD_MAX_LEVELS] = {
    12582912u, // L0: 96 MB
    10485760u, // L1: 80 MB
    3145728u,  // L2: 24 MB
    2097152u,  // L3: 16 MB
    1048576u   // L4: 8 MB
};
constexpr uint32_t ORION_LOD_TOTAL_QUADS =
    12582912u + 10485760u + 3145728u + 2097152u + 1048576u;
constexpr VkDeviceSize ORION_LOD_POOL_BYTES =
    static_cast<VkDeviceSize>(ORION_LOD_TOTAL_QUADS) * ORION_LOD_QUAD_BYTES; // 224 MB

constexpr uint32_t ORION_LOD_STAGING_FRAMES = 4u;
constexpr VkDeviceSize ORION_LOD_FRAME_UPLOAD_CAP = 4096ull * 1024ull; // 4.0 MB / frame
constexpr uint32_t ORION_LOD_MAX_COLUMNS_PER_FRAME = 192u;
constexpr uint64_t ORION_LOD_RETIRE_FRAMES = 6u;
constexpr uint32_t ORION_LOD_MAX_DRAW_SLICES = 32768u;

constexpr uint32_t ORION_LOD_MASK_DIM = 128u;
constexpr uint32_t ORION_LOD_MASK_BYTES = ORION_LOD_MASK_DIM * ORION_LOD_MASK_DIM; // 16 KB

constexpr int32_t kXzStep[ORION_LOD_MAX_LEVELS] = {1, 2, 4, 8, 16};
constexpr int32_t kYStep[ORION_LOD_MAX_LEVELS]  = {1, 1, 1, 1, 1};

struct OrionLodSliceMeta
{
    float tileOriginX;
    float tileOriginY;
    float tileOriginZ;
    float xzStep;
    float yStep;
    float lodLevel;
    uint32_t firstQuad;
    uint32_t pad0;
};
static_assert(sizeof(OrionLodSliceMeta) == 32u, "OrionLodSliceMeta must be 32 bytes");

struct OrionLodPushConstants
{
    float jitterNdcX;
    float jitterNdcY;
    uint32_t hasAtlas;
    uint32_t pad0;
    int32_t maskCenterCx;
    int32_t maskCenterCz;
    uint32_t pad1;
    uint32_t pad2;
};
static_assert(sizeof(OrionLodPushConstants) == 32u, "OrionLodPushConstants must be 32 bytes");

struct ColumnKey
{
    int32_t lod;
    int32_t cx;
    int32_t cz;

    bool operator==(const ColumnKey& o) const noexcept
    {
        return lod == o.lod && cx == o.cx && cz == o.cz;
    }
};

struct ColumnKeyHash
{
    size_t operator()(const ColumnKey& k) const noexcept
    {
        uint64_t h = static_cast<uint64_t>(static_cast<uint32_t>(k.lod)) * 0x9e3779b97f4a7c15ull;
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.cx)) * 0xbf58476d1ce4e5b9ull;
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.cz)) * 0x94d049bb133111ebull;
        return static_cast<size_t>(h ^ (h >> 30u));
    }
};

struct PendingSliceMeta
{
    int32_t ty = 0;
    uint32_t opaqueQuads = 0u;
    uint32_t waterQuads = 0u;
};

struct PendingColumnUpload
{
    ColumnKey key{};
    uint64_t epoch = 0u;
    std::vector<PendingSliceMeta> slices;
    std::vector<uint8_t> quadBytes;
};

struct QuadRange
{
    uint32_t offset = 0u;
    uint32_t count = 0u;
};

struct RetiredQuadRange
{
    uint64_t retireAfterFrame = 0u;
    int32_t lod = 0;
    uint32_t offset = 0u;
    uint32_t count = 0u;
};

struct GpuSliceResident
{
    int32_t ty = 0;
    uint32_t quadOffset = 0u;
    uint32_t totalQuads = 0u;
    uint32_t opaqueQuads = 0u;
    uint32_t waterQuads = 0u;
};

struct GpuColumnResident
{
    ColumnKey key{};
    uint64_t lastUsedFrame = 0u;
    std::vector<GpuSliceResident> slices;
};

struct LevelAllocator
{
    uint32_t baseOffset = 0u;
    uint32_t totalQuads = 0u;
    uint32_t freeQuads = 0u;
    std::vector<QuadRange> freeRanges;

    void init(uint32_t base, uint32_t total)
    {
        baseOffset = base;
        totalQuads = total;
        freeQuads = total;
        freeRanges.clear();
        if (total > 0u)
        {
            freeRanges.push_back({base, total});
        }
    }

    bool allocate(uint32_t count, uint32_t& outOffset)
    {
        if (count == 0u)
        {
            outOffset = baseOffset;
            return true;
        }
        if (freeQuads < count)
        {
            return false;
        }
        for (size_t i = 0u; i < freeRanges.size(); ++i)
        {
            if (freeRanges[i].count >= count)
            {
                outOffset = freeRanges[i].offset;
                if (freeRanges[i].count == count)
                {
                    freeRanges.erase(freeRanges.begin() + static_cast<ptrdiff_t>(i));
                }
                else
                {
                    freeRanges[i].offset += count;
                    freeRanges[i].count -= count;
                }
                freeQuads -= count;
                return true;
            }
        }
        return false;
    }

    void freeRange(uint32_t offset, uint32_t count)
    {
        if (count == 0u)
        {
            return;
        }
        freeQuads += count;
        auto it = std::lower_bound(
            freeRanges.begin(), freeRanges.end(), offset,
            [](const QuadRange& r, uint32_t off) { return r.offset < off; });
        it = freeRanges.insert(it, {offset, count});
        if (it != freeRanges.begin())
        {
            auto prev = std::prev(it);
            if (prev->offset + prev->count == it->offset)
            {
                prev->count += it->count;
                freeRanges.erase(it);
                it = prev;
            }
        }
        auto next = std::next(it);
        if (next != freeRanges.end() && it->offset + it->count == next->offset)
        {
            it->count += next->count;
            freeRanges.erase(next);
        }
    }
};

// 状态与队列
static std::atomic<bool> g_lodEnabled{false};
static std::atomic<int32_t> g_lodMaxDistanceChunks{96};
static std::atomic<int32_t> g_lodSeaLevel{63};
static std::atomic<int32_t> g_lodMinY{-64};
static std::atomic<int32_t> g_lodMaxY{320};
static std::atomic<int32_t> g_lodDimKind{0};
static std::atomic<double> g_lodCamX{0.0};
static std::atomic<double> g_lodCamY{80.0};
static std::atomic<double> g_lodCamZ{0.0};
static std::atomic<int32_t> g_lodVanillaRd{12};
static std::atomic<int32_t> g_lodQuality{2};
static std::atomic<uint64_t> g_lodEpoch{1u};

static std::mutex g_lodQueueMutex;
static std::unordered_map<ColumnKey, PendingColumnUpload, ColumnKeyHash> g_pendingQuadColumns;
static std::atomic<int32_t> g_pendingQuadCount{0};
static std::vector<int64_t> g_evictedColKeys;
static std::string g_lodCacheDir;

static int64_t packOrionLodColKey(int32_t lod, int32_t cx, int32_t cz)
{
    const uint64_t xBits = (static_cast<uint64_t>(static_cast<int64_t>(cx)) & 0xFFFFFFFull) << 28u;
    const uint64_t zBits = (static_cast<uint64_t>(static_cast<int64_t>(cz)) & 0xFFFFFFFull);
    return static_cast<int64_t>((static_cast<uint64_t>(lod & 0xF) << 56u) | xBits | zBits);
}

static std::mutex g_lodMaskMutex;
static std::array<uint8_t, ORION_LOD_MASK_BYTES> g_lodMaskShadow{};
static std::array<uint8_t, ORION_LOD_MASK_BYTES> g_tlasChunkAge{};
static std::array<uint8_t, ORION_LOD_MASK_BYTES> g_tlasPresentScratch{};
static int32_t g_lodMaskCenterCx = 0;
static int32_t g_lodMaskCenterCz = 0;
static bool g_lodMaskDirty = false;
static bool g_lodMaskInitialized = false;
static bool g_tlasMaskCenterInit = false;
static size_t g_lastTlasSectionCount = 0u;
static bool g_tlasAnyTransitioning = true;

// Vulkan 资源
static VkImage g_orionLodColorImage = VK_NULL_HANDLE;
static VkDeviceMemory g_orionLodColorMemory = VK_NULL_HANDLE;
static VkImageView g_orionLodColorView = VK_NULL_HANDLE;

static VkImage g_orionLodNormalMatImage = VK_NULL_HANDLE;
static VkDeviceMemory g_orionLodNormalMatMemory = VK_NULL_HANDLE;
static VkImageView g_orionLodNormalMatView = VK_NULL_HANDLE;

static VkImage g_orionLodDepthOutImage = VK_NULL_HANDLE;
static VkDeviceMemory g_orionLodDepthOutMemory = VK_NULL_HANDLE;
static VkImageView g_orionLodDepthOutView = VK_NULL_HANDLE;

static VkImage g_orionLodHwDepthImage = VK_NULL_HANDLE;
static VkDeviceMemory g_orionLodHwDepthMemory = VK_NULL_HANDLE;
static VkImageView g_orionLodHwDepthView = VK_NULL_HANDLE;

static VkImage g_orionLodDummyRgba8Image = VK_NULL_HANDLE;
static VkDeviceMemory g_orionLodDummyRgba8Memory = VK_NULL_HANDLE;
static VkImageView g_orionLodDummyRgba8View = VK_NULL_HANDLE;

static VkImage g_orionLodDummyR32fImage = VK_NULL_HANDLE;
static VkDeviceMemory g_orionLodDummyR32fMemory = VK_NULL_HANDLE;
static VkImageView g_orionLodDummyR32fView = VK_NULL_HANDLE;

static VkImage g_orionLodFallbackAtlasImage = VK_NULL_HANDLE;
static VkDeviceMemory g_orionLodFallbackAtlasMemory = VK_NULL_HANDLE;
static VkImageView g_orionLodFallbackAtlasView = VK_NULL_HANDLE;
static VkSampler g_orionLodAtlasSampler = VK_NULL_HANDLE;

static VkImage g_orionLodMaskImage = VK_NULL_HANDLE;
static VkDeviceMemory g_orionLodMaskMemory = VK_NULL_HANDLE;
static VkImageView g_orionLodMaskView = VK_NULL_HANDLE;
static VkSampler g_orionLodMaskSampler = VK_NULL_HANDLE;
static VkBuffer g_orionLodMaskStagingBuffer[ORION_LOD_STAGING_FRAMES]{};
static VkDeviceMemory g_orionLodMaskStagingMemory[ORION_LOD_STAGING_FRAMES]{};
static void* g_orionLodMaskStagingMapped[ORION_LOD_STAGING_FRAMES]{};

static uint32_t g_orionLodWidth = 0u;
static uint32_t g_orionLodHeight = 0u;

static VkRenderPass g_orionLodRenderPass = VK_NULL_HANDLE;
static VkFramebuffer g_orionLodFramebuffer = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_orionLodSetLayout = VK_NULL_HANDLE;
static VkDescriptorPool g_orionLodDescriptorPool = VK_NULL_HANDLE;
static VkDescriptorSet g_orionLodDescriptorSet[ORION_LOD_STAGING_FRAMES]{};
static VkPipelineLayout g_orionLodPipelineLayout = VK_NULL_HANDLE;
static VkPipeline g_orionLodPipeline = VK_NULL_HANDLE;
static VkPipeline g_orionLodSolidPipeline = VK_NULL_HANDLE;
static float g_lodMaskMaxDistBlocks = 256.0f;
static VkImageView g_orionLodBoundAtlasView = VK_NULL_HANDLE;

static VkBuffer g_orionLodQuadBuffer = VK_NULL_HANDLE;
static VkDeviceMemory g_orionLodQuadMemory = VK_NULL_HANDLE;

static VkBuffer g_orionLodStagingBuffer[ORION_LOD_STAGING_FRAMES]{};
static VkDeviceMemory g_orionLodStagingMemory[ORION_LOD_STAGING_FRAMES]{};
static void* g_orionLodStagingMapped[ORION_LOD_STAGING_FRAMES]{};

static VkBuffer g_orionLodSliceTableBuffer[ORION_LOD_STAGING_FRAMES]{};
static VkDeviceMemory g_orionLodSliceTableMemory[ORION_LOD_STAGING_FRAMES]{};
static void* g_orionLodSliceTableMapped[ORION_LOD_STAGING_FRAMES]{};

static VkDescriptorPool g_orionLodBoundRtPool = VK_NULL_HANDLE;
static VkImageView g_orionLodBoundColorView = VK_NULL_HANDLE;
static VkImageView g_orionLodBoundDepthView = VK_NULL_HANDLE;
static VkImageView g_orionLodBoundNormView = VK_NULL_HANDLE;
static bool g_orionLodBoundActive = false;

static LevelAllocator g_levelAllocs[ORION_LOD_MAX_LEVELS]{};
static std::unordered_map<ColumnKey, GpuColumnResident, ColumnKeyHash> g_gpuColumns;
static std::deque<RetiredQuadRange> g_retiredQuadRanges;
static uint64_t g_lodRenderFrame = 0u;
static uint64_t g_renderedEpoch = 0u;

static void createLodImage2D(
    uint32_t width, uint32_t height,
    VkFormat format,
    VkImageUsageFlags usage,
    VkImageAspectFlags aspect,
    VkImage& outImage,
    VkDeviceMemory& outMemory,
    VkImageView& outView)
{
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {width, height, 1u};
    ii.mipLevels = 1u;
    ii.arrayLayers = 1u;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    check(vkCreateImage(g_device, &ii, nullptr, &outImage), "orion lod create image failed");

    VkMemoryRequirements mr{};
    vkGetImageMemoryRequirements(g_device, outImage, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = findMemoryType(g_physicalDevice, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(g_device, &ai, nullptr, &outMemory), "orion lod alloc image memory failed");
    check(vkBindImageMemory(g_device, outImage, outMemory, 0u), "orion lod bind image memory failed");

    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = outImage;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange.aspectMask = aspect;
    vi.subresourceRange.levelCount = 1u;
    vi.subresourceRange.layerCount = 1u;
    check(vkCreateImageView(g_device, &vi, nullptr, &outView), "orion lod create image view failed");
}

static void destroyLodImage2D(VkImage& img, VkDeviceMemory& mem, VkImageView& view)
{
    if (view != VK_NULL_HANDLE) { vkDestroyImageView(g_device, view, nullptr); view = VK_NULL_HANDLE; }
    if (img != VK_NULL_HANDLE)  { vkDestroyImage(g_device, img, nullptr);      img = VK_NULL_HANDLE; }
    if (mem != VK_NULL_HANDLE)  { vkFreeMemory(g_device, mem, nullptr);        mem = VK_NULL_HANDLE; }
}

static void initStaticFallbackAndMaskImages()
{
    if (g_orionLodDummyRgba8Image == VK_NULL_HANDLE)
    {
        createLodImage2D(1u, 1u, VK_FORMAT_R8G8B8A8_UNORM,
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT,
            g_orionLodDummyRgba8Image, g_orionLodDummyRgba8Memory, g_orionLodDummyRgba8View);
    }
    if (g_orionLodDummyR32fImage == VK_NULL_HANDLE)
    {
        createLodImage2D(1u, 1u, VK_FORMAT_R32_SFLOAT,
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT,
            g_orionLodDummyR32fImage, g_orionLodDummyR32fMemory, g_orionLodDummyR32fView);
    }
    if (g_orionLodFallbackAtlasImage == VK_NULL_HANDLE)
    {
        createLodImage2D(1u, 1u, VK_FORMAT_R8G8B8A8_UNORM,
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT,
            g_orionLodFallbackAtlasImage, g_orionLodFallbackAtlasMemory, g_orionLodFallbackAtlasView);
    }
    if (g_orionLodMaskImage == VK_NULL_HANDLE)
    {
        createLodImage2D(ORION_LOD_MASK_DIM, ORION_LOD_MASK_DIM, VK_FORMAT_R8_UINT,
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT,
            g_orionLodMaskImage, g_orionLodMaskMemory, g_orionLodMaskView);
    }
    for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i)
    {
        if (g_orionLodMaskStagingBuffer[i] == VK_NULL_HANDLE)
        {
            createBuffer(
                g_device, g_physicalDevice, ORION_LOD_MASK_BYTES,
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                g_orionLodMaskStagingBuffer[i], g_orionLodMaskStagingMemory[i], true);
            check(vkMapMemory(g_device, g_orionLodMaskStagingMemory[i], 0u,
                    ORION_LOD_MASK_BYTES, 0u, &g_orionLodMaskStagingMapped[i]),
                "orion lod mask staging map failed");
        }
    }
    if (g_orionLodAtlasSampler == VK_NULL_HANDLE)
    {
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = VK_FILTER_LINEAR;
        si.minFilter = VK_FILTER_LINEAR;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.maxLod = 4.0f;
        check(vkCreateSampler(g_device, &si, nullptr, &g_orionLodAtlasSampler), "orion lod atlas sampler failed");
    }
    if (g_orionLodMaskSampler == VK_NULL_HANDLE)
    {
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = VK_FILTER_NEAREST;
        si.minFilter = VK_FILTER_NEAREST;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        si.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        si.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        check(vkCreateSampler(g_device, &si, nullptr, &g_orionLodMaskSampler), "orion lod mask sampler failed");
    }

    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = g_rtCommandPool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1u;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    check(vkAllocateCommandBuffers(g_device, &cai, &cmd), "orion lod init cmd alloc failed");

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(cmd, &bi), "orion lod init cmd begin failed");

    VkImageMemoryBarrier barriers[4]{};
    VkImage imgs[4] = {
        g_orionLodDummyRgba8Image, g_orionLodDummyR32fImage,
        g_orionLodFallbackAtlasImage, g_orionLodMaskImage
    };
    for (int i = 0; i < 4; ++i)
    {
        barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barriers[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barriers[i].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[i].image = imgs[i];
        barriers[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        barriers[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0u, 0u, nullptr, 0u, nullptr, 4u, barriers);

    VkClearColorValue zero{};
    VkClearColorValue one{};
    one.float32[0] = one.float32[1] = one.float32[2] = one.float32[3] = 1.0f;
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    vkCmdClearColorImage(cmd, g_orionLodDummyRgba8Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1u, &range);
    vkCmdClearColorImage(cmd, g_orionLodDummyR32fImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1u, &range);
    vkCmdClearColorImage(cmd, g_orionLodFallbackAtlasImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &one, 1u, &range);
    vkCmdClearColorImage(cmd, g_orionLodMaskImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1u, &range);

    for (int i = 0; i < 4; ++i)
    {
        barriers[i].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barriers[i].newLayout = (i < 2) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barriers[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0u, 0u, nullptr, 0u, nullptr, 4u, barriers);

    check(vkEndCommandBuffer(cmd), "orion lod init cmd end failed");
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &cmd;
    check(vkQueueSubmit(g_queue, 1u, &si, VK_NULL_HANDLE), "orion lod init submit failed");
    check(vkQueueWaitIdle(g_queue), "orion lod init wait failed");
    vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &cmd);
    g_lodMaskInitialized = true;
}

static void destroyOrionLodRenderTargets()
{
    if (g_orionLodFramebuffer != VK_NULL_HANDLE)
    {
        vkDestroyFramebuffer(g_device, g_orionLodFramebuffer, nullptr);
        g_orionLodFramebuffer = VK_NULL_HANDLE;
    }
    destroyLodImage2D(g_orionLodColorImage, g_orionLodColorMemory, g_orionLodColorView);
    destroyLodImage2D(g_orionLodNormalMatImage, g_orionLodNormalMatMemory, g_orionLodNormalMatView);
    destroyLodImage2D(g_orionLodDepthOutImage, g_orionLodDepthOutMemory, g_orionLodDepthOutView);
    destroyLodImage2D(g_orionLodHwDepthImage, g_orionLodHwDepthMemory, g_orionLodHwDepthView);
    g_orionLodWidth = 0u;
    g_orionLodHeight = 0u;
    g_orionLodBoundRtPool = VK_NULL_HANDLE;
    g_orionLodBoundColorView = VK_NULL_HANDLE;
    g_orionLodBoundDepthView = VK_NULL_HANDLE;
    g_orionLodBoundNormView = VK_NULL_HANDLE;
    g_orionLodBoundActive = false;
}

static void resetPoolAllocators()
{
    uint32_t offset = 0u;
    for (uint32_t l = 0u; l < ORION_LOD_MAX_LEVELS; ++l)
    {
        g_levelAllocs[l].init(offset, ORION_LOD_LEVEL_QUADS[l]);
        offset += ORION_LOD_LEVEL_QUADS[l];
    }
    g_gpuColumns.clear();
    g_retiredQuadRanges.clear();
}

static void destroyOrionLodPoolAndStaging()
{
    if (g_device != VK_NULL_HANDLE)
    {
        for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i)
        {
            if (g_orionLodStagingMapped[i] != nullptr)
            {
                vkUnmapMemory(g_device, g_orionLodStagingMemory[i]);
                g_orionLodStagingMapped[i] = nullptr;
            }
            if (g_orionLodStagingBuffer[i] != VK_NULL_HANDLE)
            {
                vkDestroyBuffer(g_device, g_orionLodStagingBuffer[i], nullptr);
                g_orionLodStagingBuffer[i] = VK_NULL_HANDLE;
            }
            if (g_orionLodStagingMemory[i] != VK_NULL_HANDLE)
            {
                vkFreeMemory(g_device, g_orionLodStagingMemory[i], nullptr);
                g_orionLodStagingMemory[i] = VK_NULL_HANDLE;
            }
            if (g_orionLodSliceTableMapped[i] != nullptr)
            {
                vkUnmapMemory(g_device, g_orionLodSliceTableMemory[i]);
                g_orionLodSliceTableMapped[i] = nullptr;
            }
            if (g_orionLodSliceTableBuffer[i] != VK_NULL_HANDLE)
            {
                vkDestroyBuffer(g_device, g_orionLodSliceTableBuffer[i], nullptr);
                g_orionLodSliceTableBuffer[i] = VK_NULL_HANDLE;
            }
            if (g_orionLodSliceTableMemory[i] != VK_NULL_HANDLE)
            {
                vkFreeMemory(g_device, g_orionLodSliceTableMemory[i], nullptr);
                g_orionLodSliceTableMemory[i] = VK_NULL_HANDLE;
            }
        }
        if (g_orionLodQuadBuffer != VK_NULL_HANDLE)
        {
            vkDestroyBuffer(g_device, g_orionLodQuadBuffer, nullptr);
            g_orionLodQuadBuffer = VK_NULL_HANDLE;
        }
        if (g_orionLodQuadMemory != VK_NULL_HANDLE)
        {
            vkFreeMemory(g_device, g_orionLodQuadMemory, nullptr);
            g_orionLodQuadMemory = VK_NULL_HANDLE;
        }
    }
    resetPoolAllocators();
}

static void refreshOrionLodPipelineDescriptorSet(VkImageView atlasView)
{
    if (g_orionLodDescriptorSet[0] == VK_NULL_HANDLE || g_orionLodQuadBuffer == VK_NULL_HANDLE ||
        g_orionLodSliceTableBuffer[0] == VK_NULL_HANDLE)
    {
        return;
    }
    VkImageView targetAtlas = (atlasView != VK_NULL_HANDLE) ? atlasView : g_orionLodFallbackAtlasView;
    if (targetAtlas == VK_NULL_HANDLE || g_orionLodMaskView == VK_NULL_HANDLE)
    {
        return;
    }

    VkDescriptorBufferInfo camInfo{g_cameraUboBuffer, 0u, sizeof(CameraUBO)};
    VkDescriptorBufferInfo quadInfo{g_orionLodQuadBuffer, 0u, VK_WHOLE_SIZE};
    VkDescriptorImageInfo atlasInfo{g_orionLodAtlasSampler, targetAtlas, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo maskInfo{g_orionLodMaskSampler, g_orionLodMaskView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

    for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i)
    {
        if (g_orionLodDescriptorSet[i] == VK_NULL_HANDLE || g_orionLodSliceTableBuffer[i] == VK_NULL_HANDLE)
        {
            continue;
        }
        VkDescriptorBufferInfo sliceInfo{g_orionLodSliceTableBuffer[i], 0u, VK_WHOLE_SIZE};
        VkWriteDescriptorSet writes[5]{};
        writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_orionLodDescriptorSet[i],
            0u, 0u, 1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &camInfo, nullptr};
        writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_orionLodDescriptorSet[i],
            1u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &quadInfo, nullptr};
        writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_orionLodDescriptorSet[i],
            2u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &atlasInfo, nullptr, nullptr};
        writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_orionLodDescriptorSet[i],
            3u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &maskInfo, nullptr, nullptr};
        writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_orionLodDescriptorSet[i],
            4u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sliceInfo, nullptr};
        vkUpdateDescriptorSets(g_device, 5u, writes, 0u, nullptr);
    }
    g_orionLodBoundAtlasView = atlasView;
}

static void ensureOrionLodRenderPassAndPipeline()
{
    if (g_orionLodPipeline != VK_NULL_HANDLE)
    {
        return;
    }

    VkAttachmentDescription attachments[4]{};
    attachments[0].format = VK_FORMAT_R8G8B8A8_UNORM;
    attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachments[0].finalLayout = VK_IMAGE_LAYOUT_GENERAL;

    attachments[1] = attachments[0];

    attachments[2] = attachments[0];
    attachments[2].format = VK_FORMAT_R32_SFLOAT;

    attachments[3].format = VK_FORMAT_D32_SFLOAT;
    attachments[3].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[3].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachments[3].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[3].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[3].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[3].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachments[3].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkAttachmentReference colorRefs[3] = {
        {0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {1u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {2u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}
    };
    VkAttachmentReference depthRef{3u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 3u;
    subpass.pColorAttachments = colorRefs;
    subpass.pDepthStencilAttachment = &depthRef;

    VkSubpassDependency deps[2]{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0u;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    deps[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

    deps[1].srcSubpass = 0u;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    VkRenderPassCreateInfo rpInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpInfo.attachmentCount = 4u;
    rpInfo.pAttachments = attachments;
    rpInfo.subpassCount = 1u;
    rpInfo.pSubpasses = &subpass;
    rpInfo.dependencyCount = 2u;
    rpInfo.pDependencies = deps;
    check(vkCreateRenderPass(g_device, &rpInfo, nullptr, &g_orionLodRenderPass),
        "orion lod render pass failed");

    VkDescriptorSetLayoutBinding bindings[5]{};
    bindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
    bindings[1] = {1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
    bindings[2] = {2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    bindings[3] = {3u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    bindings[4] = {4u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_VERTEX_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo dslInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslInfo.bindingCount = 5u;
    dslInfo.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(g_device, &dslInfo, nullptr, &g_orionLodSetLayout),
        "orion lod set layout failed");

    VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, ORION_LOD_STAGING_FRAMES},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, ORION_LOD_STAGING_FRAMES * 2u},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, ORION_LOD_STAGING_FRAMES * 2u}
    };
    VkDescriptorPoolCreateInfo dpInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpInfo.maxSets = ORION_LOD_STAGING_FRAMES;
    dpInfo.poolSizeCount = 3u;
    dpInfo.pPoolSizes = poolSizes;
    check(vkCreateDescriptorPool(g_device, &dpInfo, nullptr, &g_orionLodDescriptorPool),
        "orion lod desc pool failed");

    VkDescriptorSetLayout setLayouts[ORION_LOD_STAGING_FRAMES]{};
    for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i)
    {
        setLayouts[i] = g_orionLodSetLayout;
    }
    VkDescriptorSetAllocateInfo dsAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsAlloc.descriptorPool = g_orionLodDescriptorPool;
    dsAlloc.descriptorSetCount = ORION_LOD_STAGING_FRAMES;
    dsAlloc.pSetLayouts = setLayouts;
    check(vkAllocateDescriptorSets(g_device, &dsAlloc, g_orionLodDescriptorSet),
        "orion lod desc set alloc failed");

    VkPushConstantRange pcRange{};
    pcRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pcRange.offset = 0u;
    pcRange.size = sizeof(OrionLodPushConstants);

    VkPipelineLayoutCreateInfo plInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plInfo.setLayoutCount = 1u;
    plInfo.pSetLayouts = &g_orionLodSetLayout;
    plInfo.pushConstantRangeCount = 1u;
    plInfo.pPushConstantRanges = &pcRange;
    check(vkCreatePipelineLayout(g_device, &plInfo, nullptr, &g_orionLodPipelineLayout),
        "orion lod pipeline layout failed");

    const std::vector<uint8_t> vertSpv = loadSpv("shaders/orion_lod.vert.spv");
    const std::vector<uint8_t> fragSpv = loadSpv("shaders/orion_lod.frag.spv");
    VkShaderModule vertMod = createShaderModule(g_device, vertSpv);
    VkShaderModule fragMod = createShaderModule(g_device, fragSpv);
    VkShaderModule solidFragMod = VK_NULL_HANDLE;
    try
    {
        const std::vector<uint8_t> solidFragSpv = loadSpv("shaders/orion_lod_solid.frag.spv");
        if (!solidFragSpv.empty())
        {
            solidFragMod = createShaderModule(g_device, solidFragSpv);
        }
    }
    catch (...)
    {
        solidFragMod = VK_NULL_HANDLE;
    }

    try
    {
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vertMod;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fragMod;
        stages[1].pName = "main";

        // SSBO Vertex Pulling：零顶点缓冲绑定
        VkPipelineVertexInputStateCreateInfo viState{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};

        VkPipelineInputAssemblyStateCreateInfo iaState{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        iaState.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        VkPipelineViewportStateCreateInfo vpState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vpState.viewportCount = 1u;
        vpState.scissorCount = 1u;

        VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dynState{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dynState.dynamicStateCount = 2u;
        dynState.pDynamicStates = dynStates;

        VkPipelineRasterizationStateCreateInfo rsState{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rsState.polygonMode = VK_POLYGON_MODE_FILL;
        rsState.cullMode = VK_CULL_MODE_BACK_BIT;
        rsState.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rsState.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo msState{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        msState.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        VkPipelineDepthStencilStateCreateInfo dsState{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        dsState.depthTestEnable = VK_TRUE;
        dsState.depthWriteEnable = VK_TRUE;
        dsState.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;

        VkPipelineColorBlendAttachmentState cbAtts[3]{};
        for (int i = 0; i < 3; ++i)
        {
            cbAtts[i].blendEnable = VK_FALSE;
            cbAtts[i].colorWriteMask = VK_COLOR_COMPONENT_R_BIT |
                                       VK_COLOR_COMPONENT_G_BIT |
                                       VK_COLOR_COMPONENT_B_BIT |
                                       VK_COLOR_COMPONENT_A_BIT;
        }
        VkPipelineColorBlendStateCreateInfo cbState{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cbState.attachmentCount = 3u;
        cbState.pAttachments = cbAtts;

        VkGraphicsPipelineCreateInfo gpInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gpInfo.stageCount = 2u;
        gpInfo.pStages = stages;
        gpInfo.pVertexInputState = &viState;
        gpInfo.pInputAssemblyState = &iaState;
        gpInfo.pViewportState = &vpState;
        gpInfo.pRasterizationState = &rsState;
        gpInfo.pMultisampleState = &msState;
        gpInfo.pDepthStencilState = &dsState;
        gpInfo.pColorBlendState = &cbState;
        gpInfo.pDynamicState = &dynState;
        gpInfo.layout = g_orionLodPipelineLayout;
        gpInfo.renderPass = g_orionLodRenderPass;
        gpInfo.subpass = 0u;

        check(vkCreateGraphicsPipelines(g_device, getSharedPipelineCache(), 1u, &gpInfo, nullptr, &g_orionLodPipeline),
            "orion lod graphics pipeline failed");

        if (solidFragMod != VK_NULL_HANDLE)
        {
            stages[1].module = solidFragMod;
            if (vkCreateGraphicsPipelines(g_device, getSharedPipelineCache(), 1u, &gpInfo, nullptr, &g_orionLodSolidPipeline) != VK_SUCCESS)
            {
                g_orionLodSolidPipeline = VK_NULL_HANDLE;
            }
        }
    }
    catch (...)
    {
        vkDestroyShaderModule(g_device, vertMod, nullptr);
        vkDestroyShaderModule(g_device, fragMod, nullptr);
        if (solidFragMod != VK_NULL_HANDLE)
        {
            vkDestroyShaderModule(g_device, solidFragMod, nullptr);
        }
        throw;
    }

    vkDestroyShaderModule(g_device, vertMod, nullptr);
    vkDestroyShaderModule(g_device, fragMod, nullptr);
    if (solidFragMod != VK_NULL_HANDLE)
    {
        vkDestroyShaderModule(g_device, solidFragMod, nullptr);
    }
}

static void ensureOrionLodQuadPoolAndStaging()
{
    if (g_orionLodQuadBuffer != VK_NULL_HANDLE)
    {
        return;
    }

    createBuffer(
        g_device, g_physicalDevice, ORION_LOD_POOL_BYTES,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        g_orionLodQuadBuffer, g_orionLodQuadMemory);

    for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i)
    {
        createBuffer(
            g_device, g_physicalDevice, ORION_LOD_FRAME_UPLOAD_CAP,
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            g_orionLodStagingBuffer[i], g_orionLodStagingMemory[i], true);
        check(vkMapMemory(g_device, g_orionLodStagingMemory[i], 0u,
                ORION_LOD_FRAME_UPLOAD_CAP, 0u, &g_orionLodStagingMapped[i]),
            "orion lod staging map failed");

        const VkDeviceSize sliceTableBytes =
            static_cast<VkDeviceSize>(ORION_LOD_MAX_DRAW_SLICES) * sizeof(OrionLodSliceMeta);
        createBuffer(
            g_device, g_physicalDevice, sliceTableBytes,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            g_orionLodSliceTableBuffer[i], g_orionLodSliceTableMemory[i], true);
        check(vkMapMemory(g_device, g_orionLodSliceTableMemory[i], 0u,
                sliceTableBytes, 0u, &g_orionLodSliceTableMapped[i]),
            "orion lod slice table map failed");
    }

    resetPoolAllocators();
    refreshOrionLodPipelineDescriptorSet(g_voxyAtlasView);
}

static void updateOrionLodRtDescriptorsIfNeeded(bool useActiveImages)
{
    if (g_rayTracingDescriptorSet == VK_NULL_HANDLE)
    {
        return;
    }
    if (g_dhRasterLodEnabled || dhTexturesAvailable())
    {
        return;
    }

    VkImageView colorView = useActiveImages && g_orionLodColorView != VK_NULL_HANDLE
        ? g_orionLodColorView : g_orionLodDummyRgba8View;
    VkImageView depthView = useActiveImages && g_orionLodDepthOutView != VK_NULL_HANDLE
        ? g_orionLodDepthOutView : g_orionLodDummyR32fView;
    VkImageView normView = useActiveImages && g_orionLodNormalMatView != VK_NULL_HANDLE
        ? g_orionLodNormalMatView : g_orionLodDummyRgba8View;

    if (colorView == VK_NULL_HANDLE || depthView == VK_NULL_HANDLE || normView == VK_NULL_HANDLE)
    {
        return;
    }

    if (g_orionLodBoundRtPool == g_rayTracingDescriptorPool &&
        g_orionLodBoundColorView == colorView &&
        g_orionLodBoundDepthView == depthView &&
        g_orionLodBoundNormView == normView &&
        g_orionLodBoundActive == useActiveImages)
    {
        return;
    }

    if (g_orionLodBoundRtPool == g_rayTracingDescriptorPool &&
        g_orionLodBoundColorView != VK_NULL_HANDLE)
    {
        FGDeviceWaitIdle(g_device);
    }

    VkDescriptorImageInfo infos[3]{};
    infos[0].imageView = colorView;
    infos[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    infos[1].imageView = depthView;
    infos[1].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    infos[2].imageView = normView;
    infos[2].imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    const uint32_t ringCount = g_rtDescriptorRingReady ? RT_DESCRIPTOR_RING_SIZE : 1u;
    for (uint32_t r = 0u; r < ringCount; ++r)
    {
        VkDescriptorSet dstSet = g_rtDescriptorRingReady
            ? g_rtDescriptorRingSets[r]
            : g_rayTracingDescriptorSet;
        if (dstSet == VK_NULL_HANDLE)
        {
            continue;
        }
        VkWriteDescriptorSet writes[3]{};
        writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dstSet,
            96u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &infos[0], nullptr, nullptr};
        writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dstSet,
            97u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &infos[1], nullptr, nullptr};
        writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dstSet,
            101u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &infos[2], nullptr, nullptr};
        vkUpdateDescriptorSets(g_device, 3u, writes, 0u, nullptr);
    }

    g_orionLodBoundRtPool = g_rayTracingDescriptorPool;
    g_orionLodBoundColorView = colorView;
    g_orionLodBoundDepthView = depthView;
    g_orionLodBoundNormView = normView;
    g_orionLodBoundActive = useActiveImages;
}

struct FrustumPlane
{
    float a, b, c, d;
};

static void extractFrustumPlanes(const float m[16], FrustumPlane planes[6])
{
    auto row = [&](int r, int col) { return m[col * 4 + r]; };
    planes[0] = {row(3, 0) + row(0, 0), row(3, 1) + row(0, 1), row(3, 2) + row(0, 2), row(3, 3) + row(0, 3)};
    planes[1] = {row(3, 0) - row(0, 0), row(3, 1) - row(0, 1), row(3, 2) - row(0, 2), row(3, 3) - row(0, 3)};
    planes[2] = {row(3, 0) + row(1, 0), row(3, 1) + row(1, 1), row(3, 2) + row(1, 2), row(3, 3) + row(1, 3)};
    planes[3] = {row(3, 0) - row(1, 0), row(3, 1) - row(1, 1), row(3, 2) - row(1, 2), row(3, 3) - row(1, 3)};
    planes[4] = {row(3, 0) + row(2, 0), row(3, 1) + row(2, 1), row(3, 2) + row(2, 2), row(3, 3) + row(2, 3)};
    planes[5] = {row(3, 0) - row(2, 0), row(3, 1) - row(2, 1), row(3, 2) - row(2, 2), row(3, 3) - row(2, 3)};
}

static bool aabbInsideFrustum(
    const FrustumPlane planes[6],
    float minX, float minY, float minZ,
    float maxX, float maxY, float maxZ)
{
    // Skip planes[5] (Minecraft's finite vanilla far plane) so Infinite-Reverse-Z LODs never pop on rotation.
    for (int i = 0; i < 5; ++i)
    {
        const FrustumPlane& p = planes[i];
        const float px = (p.a >= 0.0f) ? maxX : minX;
        const float py = (p.b >= 0.0f) ? maxY : minY;
        const float pz = (p.c >= 0.0f) ? maxZ : minZ;
        if (p.a * px + p.b * py + p.c * pz + p.d < -12.0f)
        {
            return false;
        }
    }
    return true;
}

static void retireColumnSlices(const GpuColumnResident& col, uint64_t curFrame)
{
    for (const auto& s : col.slices)
    {
        if (s.totalQuads > 0u)
        {
            g_retiredQuadRanges.push_back({curFrame + ORION_LOD_RETIRE_FRAMES, col.key.lod, s.quadOffset, s.totalQuads});
        }
    }
}

static uint32_t evictFurthestColumnsForLevel(
    int32_t lod, uint32_t neededQuads, uint64_t curFrame, double camX, double camZ,
    double ringMaxBlocks, std::vector<int64_t>& evictedOut)
{
    if (lod < 0 || lod >= static_cast<int32_t>(ORION_LOD_MAX_LEVELS))
    {
        return 0u;
    }
    const double colBlocks = static_cast<double>(ORION_LOD_SLICE_DIM * kXzStep[lod]);
    const double outOfRingCutoff = ringMaxBlocks + colBlocks;
    std::vector<std::pair<double, ColumnKey>> ranked;
    for (const auto& kv : g_gpuColumns)
    {
        if (kv.first.lod != lod)
        {
            continue;
        }
        const double cx = (static_cast<double>(kv.first.cx) + 0.5) * colBlocks;
        const double cz = (static_cast<double>(kv.first.cz) + 0.5) * colBlocks;
        const double distSq = (cx - camX) * (cx - camX) + (cz - camZ) * (cz - camZ);
        const double outBonus = (std::sqrt(distSq) > outOfRingCutoff) ? 1.0e12 : 0.0;
        const double ageBonus = static_cast<double>(curFrame - kv.second.lastUsedFrame) * 65536.0;
        ranked.push_back({outBonus + distSq + ageBonus, kv.first});
    }
    if (ranked.empty())
    {
        return 0u;
    }
    std::sort(ranked.begin(), ranked.end(),
        [](const auto& a, const auto& b) { return a.first > b.first; });

    uint32_t reclaimed = 0u;
    const uint32_t target = neededQuads * 2u;
    for (size_t i = 0u; i < ranked.size() && reclaimed < target; ++i)
    {
        auto it = g_gpuColumns.find(ranked[i].second);
        if (it == g_gpuColumns.end())
        {
            continue;
        }
        for (const auto& s : it->second.slices)
        {
            reclaimed += s.totalQuads;
        }
        evictedOut.push_back(packOrionLodColKey(it->first.lod, it->first.cx, it->first.cz));
        retireColumnSlices(it->second, curFrame);
        g_gpuColumns.erase(it);
    }
    return reclaimed;
}
} // namespace

// ---------------------------------------------------------------------------
// 公共后端接口（由 Frame.cpp / Cleanup.cpp / Streamline.cpp 调用）
// ---------------------------------------------------------------------------
bool orionBuiltinLodActive()
{
    return g_lodEnabled.load() &&
           !g_dhRasterLodEnabled &&
           !dhTexturesAvailable() &&
           g_orionLodPipeline != VK_NULL_HANDLE;
}

float orionLodVanillaDistanceBlocks()
{
    if (!orionBuiltinLodActive())
    {
        return 0.0f;
    }
    return static_cast<float>(std::max(g_lodVanillaRd.load(), 4)) * 16.0f;
}

void createOrionLodResources(uint32_t renderWidth, uint32_t renderHeight)
{
    if (g_device == VK_NULL_HANDLE || g_physicalDevice == VK_NULL_HANDLE)
    {
        return;
    }

    initStaticFallbackAndMaskImages();

    const bool wantFullTargets = g_lodEnabled.load() && !g_dhRasterLodEnabled && !dhTexturesAvailable();
    if (!wantFullTargets)
    {
        updateOrionLodRtDescriptorsIfNeeded(false);
        if (g_orionLodFramebuffer != VK_NULL_HANDLE || g_orionLodQuadBuffer != VK_NULL_HANDLE)
        {
            FGDeviceWaitIdle(g_device);
            destroyOrionLodRenderTargets();
            destroyOrionLodPoolAndStaging();
        }
        return;
    }

    const uint32_t w = std::max(renderWidth, 1u);
    const uint32_t h = std::max(renderHeight, 1u);

    ensureOrionLodRenderPassAndPipeline();
    ensureOrionLodQuadPoolAndStaging();

    if (g_orionLodWidth != w || g_orionLodHeight != h || g_orionLodFramebuffer == VK_NULL_HANDLE)
    {
        if (g_orionLodFramebuffer != VK_NULL_HANDLE)
        {
            FGDeviceWaitIdle(g_device);
            destroyOrionLodRenderTargets();
        }
        createLodImage2D(w, h, VK_FORMAT_R8G8B8A8_UNORM,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT,
            g_orionLodColorImage, g_orionLodColorMemory, g_orionLodColorView);
        createLodImage2D(w, h, VK_FORMAT_R8G8B8A8_UNORM,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT,
            g_orionLodNormalMatImage, g_orionLodNormalMatMemory, g_orionLodNormalMatView);
        createLodImage2D(w, h, VK_FORMAT_R32_SFLOAT,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT,
            g_orionLodDepthOutImage, g_orionLodDepthOutMemory, g_orionLodDepthOutView);
        createLodImage2D(w, h, VK_FORMAT_D32_SFLOAT,
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
            VK_IMAGE_ASPECT_DEPTH_BIT,
            g_orionLodHwDepthImage, g_orionLodHwDepthMemory, g_orionLodHwDepthView);

        VkImageView fbViews[4] = {
            g_orionLodColorView,
            g_orionLodNormalMatView,
            g_orionLodDepthOutView,
            g_orionLodHwDepthView
        };
        VkFramebufferCreateInfo fbInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fbInfo.renderPass = g_orionLodRenderPass;
        fbInfo.attachmentCount = 4u;
        fbInfo.pAttachments = fbViews;
        fbInfo.width = w;
        fbInfo.height = h;
        fbInfo.layers = 1u;
        check(vkCreateFramebuffer(g_device, &fbInfo, nullptr, &g_orionLodFramebuffer),
            "orion lod framebuffer failed");

        g_orionLodWidth = w;
        g_orionLodHeight = h;

        RTLog("[ORION-LOD] Phase1 统一光栅就绪 " + std::to_string(w) + "x" + std::to_string(h) +
              " (SSBO 5分区池=" + std::to_string(ORION_LOD_POOL_BYTES / (1024ull * 1024ull)) + "MB / 8B Quad)");
    }

    updateOrionLodRtDescriptorsIfNeeded(true);
}

void recordOrionLodPass(VkCommandBuffer cmd)
{
    if (cmd == VK_NULL_HANDLE || !orionBuiltinLodActive() ||
        g_orionLodFramebuffer == VK_NULL_HANDLE ||
        g_orionLodQuadBuffer == VK_NULL_HANDLE ||
        g_orionLodWidth == 0u || g_orionLodHeight == 0u)
    {
        return;
    }

    updateOrionLodRtDescriptorsIfNeeded(true);
    if (g_orionLodBoundAtlasView != g_voxyAtlasView)
    {
        FGDeviceWaitIdle(g_device);
        refreshOrionLodPipelineDescriptorSet(g_voxyAtlasView);
    }

    ++g_lodRenderFrame;
    const uint64_t curEpoch = g_lodEpoch.load();
    if (g_renderedEpoch != curEpoch)
    {
        for (const auto& kv : g_gpuColumns)
        {
            retireColumnSlices(kv.second, g_lodRenderFrame);
        }
        g_gpuColumns.clear();
        g_renderedEpoch = curEpoch;
    }

    while (!g_retiredQuadRanges.empty() && g_retiredQuadRanges.front().retireAfterFrame <= g_lodRenderFrame)
    {
        const RetiredQuadRange r = g_retiredQuadRanges.front();
        g_retiredQuadRanges.pop_front();
        if (r.lod >= 0 && r.lod < static_cast<int32_t>(ORION_LOD_MAX_LEVELS))
        {
            g_levelAllocs[r.lod].freeRange(r.offset, r.count);
        }
    }

    const double camX = g_lodCamX.load();
    const double camY = g_lodCamY.load();
    const double camZ = g_lodCamZ.load();
    const int32_t maxDistChunks = g_lodMaxDistanceChunks.load();
    const int32_t vanillaRd = g_lodVanillaRd.load();
    const float outerRadiusBlocks = static_cast<float>(std::max(32, maxDistChunks) * 16);
    const float vanillaBlocks = static_cast<float>(std::max(4, vanillaRd) * 16);
    constexpr double kDhUnitBlocks[5] = { 64.0, 128.0, 192.0, 256.0, 320.0 };
    constexpr double kDhQuadBase[5]   = { 2.0,  2.0,   2.0,   2.2,   2.2   };
    const int32_t qIdx = std::clamp(g_lodQuality.load(), 0, 4);
    const double dhUnit = std::max(kDhUnitBlocks[qIdx], static_cast<double>(vanillaBlocks) + 32.0);
    auto ringMaxForLevel = [&](int32_t lod) -> double {
        if (lod >= 4)
        {
            return static_cast<double>(outerRadiusBlocks);
        }
        return std::min<double>(
            static_cast<double>(outerRadiusBlocks),
            dhUnit * std::pow(kDhQuadBase[qIdx], lod + 1) + 64.0 * static_cast<double>(kXzStep[lod]));
    };

    // 2. 分帧上传就绪的 8B Quad 列（粗到细 + 由近到远，零卡顿）
    const uint32_t ringIdx = static_cast<uint32_t>(g_lodRenderFrame % ORION_LOD_STAGING_FRAMES);
    uint8_t* stagingPtr = static_cast<uint8_t*>(g_orionLodStagingMapped[ringIdx]);
    VkBuffer stagingBuf = g_orionLodStagingBuffer[ringIdx];
    static std::vector<PendingColumnUpload> toUpload;
    static std::vector<std::pair<double, ColumnKey>> ranked;
    toUpload.clear();

    if (stagingPtr != nullptr)
    {
        std::unique_lock<std::mutex> ql(g_lodQueueMutex, std::try_to_lock);
        if (ql.owns_lock() && !g_pendingQuadColumns.empty())
        {
            ranked.clear();
            ranked.reserve(g_pendingQuadColumns.size());
            for (const auto& kv : g_pendingQuadColumns)
            {
                if (kv.second.epoch != curEpoch)
                {
                    continue;
                }
                const int32_t lod = std::clamp(kv.first.lod, 0, static_cast<int32_t>(ORION_LOD_MAX_LEVELS - 1u));
                const double colBlocks = static_cast<double>(ORION_LOD_SLICE_DIM * kXzStep[lod]);
                const double cx = (static_cast<double>(kv.first.cx) + 0.5) * colBlocks;
                const double cz = (static_cast<double>(kv.first.cz) + 0.5) * colBlocks;
                const double dSq = (cx - camX) * (cx - camX) + (cz - camZ) * (cz - camZ);
                ranked.push_back({dSq, kv.first});
            }
            std::sort(ranked.begin(), ranked.end(),
                [](const auto& a, const auto& b) {
                    if (a.second.lod != b.second.lod) return a.second.lod > b.second.lod;
                    return a.first < b.first;
                });

            VkDeviceSize usedBytes = 0u;
            for (size_t i = 0u; i < ranked.size() && toUpload.size() < ORION_LOD_MAX_COLUMNS_PER_FRAME; ++i)
            {
                auto it = g_pendingQuadColumns.find(ranked[i].second);
                if (it == g_pendingQuadColumns.end())
                {
                    continue;
                }
                const VkDeviceSize bytes = static_cast<VkDeviceSize>(it->second.quadBytes.size());
                if (bytes > ORION_LOD_FRAME_UPLOAD_CAP)
                {
                    g_pendingQuadColumns.erase(it);
                    continue;
                }
                if (usedBytes + bytes > ORION_LOD_FRAME_UPLOAD_CAP && !toUpload.empty())
                {
                    break;
                }
                toUpload.push_back(std::move(it->second));
                g_pendingQuadColumns.erase(it);
                usedBytes += bytes;
            }
            g_pendingQuadCount.store(static_cast<int32_t>(g_pendingQuadColumns.size()), std::memory_order_relaxed);
        }
    }

    uint32_t retiringQuads[ORION_LOD_MAX_LEVELS]{};
    for (const auto& r : g_retiredQuadRanges)
    {
        if (r.lod >= 0 && r.lod < static_cast<int32_t>(ORION_LOD_MAX_LEVELS))
        {
            retiringQuads[r.lod] += r.count;
        }
    }
    static std::vector<PendingColumnUpload> retryUploads;
    static std::vector<int64_t> evictedThisFrame;
    retryUploads.clear();
    evictedThisFrame.clear();

    VkDeviceSize stagingOffset = 0u;
    static std::vector<VkBufferCopy> copies;
    copies.clear();
    copies.reserve(toUpload.size() * 4u);

    for (auto& col : toUpload)
    {
        if (col.epoch != curEpoch || col.key.lod < 0 || col.key.lod >= static_cast<int32_t>(ORION_LOD_MAX_LEVELS))
        {
            continue;
        }
        uint32_t totalColQuads = 0u;
        for (const auto& s : col.slices)
        {
            totalColQuads += s.opaqueQuads + s.waterQuads;
        }

        // 先淘汰旧版本（延迟 6 帧回收），再分配新范围
        auto oldIt = g_gpuColumns.find(col.key);
        if (oldIt != g_gpuColumns.end())
        {
            retireColumnSlices(oldIt->second, g_lodRenderFrame);
            g_gpuColumns.erase(oldIt);
        }

        if (totalColQuads == 0u || col.quadBytes.empty())
        {
            GpuColumnResident emptyCol{};
            emptyCol.key = col.key;
            emptyCol.lastUsedFrame = g_lodRenderFrame;
            g_gpuColumns[col.key] = std::move(emptyCol);
            continue;
        }

        LevelAllocator& alloc = g_levelAllocs[col.key.lod];
        uint32_t baseQuadOff = 0u;
        if (!alloc.allocate(totalColQuads, baseQuadOff))
        {
            if (retiringQuads[col.key.lod] < totalColQuads * 2u)
            {
                retiringQuads[col.key.lod] += evictFurthestColumnsForLevel(
                    col.key.lod, totalColQuads, g_lodRenderFrame, camX, camZ,
                    ringMaxForLevel(col.key.lod), evictedThisFrame);
            }
            if (!alloc.allocate(totalColQuads, baseQuadOff))
            {
                retryUploads.push_back(std::move(col));
                continue;
            }
        }

        const VkDeviceSize byteSize = static_cast<VkDeviceSize>(totalColQuads) * ORION_LOD_QUAD_BYTES;
        if (byteSize > col.quadBytes.size())
        {
            alloc.freeRange(baseQuadOff, totalColQuads);
            continue;
        }
        if (stagingOffset + byteSize > ORION_LOD_FRAME_UPLOAD_CAP)
        {
            alloc.freeRange(baseQuadOff, totalColQuads);
            retryUploads.push_back(std::move(col));
            continue;
        }

        std::memcpy(stagingPtr + stagingOffset, col.quadBytes.data(), static_cast<size_t>(byteSize));
        VkBufferCopy cp{};
        cp.srcOffset = stagingOffset;
        cp.dstOffset = static_cast<VkDeviceSize>(baseQuadOff) * ORION_LOD_QUAD_BYTES;
        cp.size = byteSize;
        copies.push_back(cp);
        stagingOffset += byteSize;

        GpuColumnResident res{};
        res.key = col.key;
        res.lastUsedFrame = g_lodRenderFrame;
        uint32_t runningOff = baseQuadOff;
        for (const auto& s : col.slices)
        {
            const uint32_t sc = s.opaqueQuads + s.waterQuads;
            if (sc == 0u)
            {
                continue;
            }
            res.slices.push_back({s.ty, runningOff, sc, s.opaqueQuads, s.waterQuads});
            runningOff += sc;
        }
        g_gpuColumns[col.key] = std::move(res);
    }

    if (!retryUploads.empty() || !evictedThisFrame.empty())
    {
        std::lock_guard<std::mutex> ql(g_lodQueueMutex);
        if (g_lodEpoch.load() == curEpoch)
        {
            for (auto& r : retryUploads)
            {
                if (g_pendingQuadColumns.find(r.key) == g_pendingQuadColumns.end())
                {
                    g_pendingQuadColumns[r.key] = std::move(r);
                }
            }
        }
        for (int64_t ek : evictedThisFrame)
        {
            if (g_evictedColKeys.size() < 32768u)
            {
                g_evictedColKeys.push_back(ek);
            }
        }
        g_pendingQuadCount.store(static_cast<int32_t>(g_pendingQuadColumns.size()), std::memory_order_relaxed);
    }

    if (!copies.empty())
    {
        vkCmdCopyBuffer(cmd, stagingBuf, g_orionLodQuadBuffer,
            static_cast<uint32_t>(copies.size()), copies.data());

        VkBufferMemoryBarrier bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.buffer = g_orionLodQuadBuffer;
        bb.offset = 0u;
        bb.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
            0u, 0u, nullptr, 1u, &bb, 0u, nullptr);
    }

    // 2.5. 单一事实源：直接从当帧 Vulkan TLAS (g_sectionBLAS) 生成 128x128 R8UI 占用掩码
    //      入场 4 帧稳定滞后防闪，退场立即解除遮罩；零 4 邻域侵蚀、同命令缓冲绝对同步。
    const int32_t maskCenterCx = static_cast<int32_t>(std::floor(camX / 16.0));
    const int32_t maskCenterCz = static_cast<int32_t>(std::floor(camZ / 16.0));
    {
        std::lock_guard<std::mutex> ml(g_lodMaskMutex);
        const size_t tlasCount = g_sectionBLAS.size();
        const bool needMaskScan = !g_tlasMaskCenterInit ||
            maskCenterCx != g_lodMaskCenterCx || maskCenterCz != g_lodMaskCenterCz ||
            tlasCount != g_lastTlasSectionCount || g_tlasAnyTransitioning ||
            (g_lodRenderFrame & 3u) == 0u;
        if (needMaskScan)
        {
            if (!g_tlasMaskCenterInit || std::abs(maskCenterCx - g_lodMaskCenterCx) > 32
                || std::abs(maskCenterCz - g_lodMaskCenterCz) > 32)
            {
                g_tlasChunkAge.fill(0u);
            }
            g_tlasPresentScratch.fill(0u);
            float maxOccChunkDist = 0.0f;
            for (const auto& kv : g_sectionBLAS)
            {
                const RTSectionAS& sec = kv.second;
                const uint64_t classBits = sec.sectionKey & ~SPATIAL_SECTION_KEY_MASK;
                const bool isStaticTerrainClass =
                    classBits == 0ull ||
                    classBits == SECTION_AS_CLASS_OPAQUE ||
                    classBits == SECTION_AS_CLASS_OMM ||
                    classBits == SECTION_AS_CLASS_ALPHA ||
                    classBits == SECTION_AS_CLASS_WATER ||
                    classBits == SECTION_AS_CLASS_OMM_LEAVES;
                if (sec.blas == VK_NULL_HANDLE
                    || (sec.activeTriangleCount == 0u && sec.triangleCount == 0u)
                    || !isStaticTerrainClass
                    || isDynamicSpatialKey(sec.sectionKey)
                    || (sec.sectionKey & VOXY_LOD_RESERVED_Y) == VOXY_LOD_RESERVED_Y
                    || sectionRoleOf(sec) != SECTION_ROLE_TERRAIN)
                {
                    continue;
                }
                const uint64_t spatialKey = sec.sectionKey & SPATIAL_SECTION_KEY_MASK;
                const int32_t scx = sectionKeyColumnX(spatialKey);
                const int32_t scz = sectionKeyColumnZ(spatialKey);
                if (std::abs(scx - maskCenterCx) <= 63 && std::abs(scz - maskCenterCz) <= 63)
                {
                    g_tlasPresentScratch[((scz & 127) << 7) | (scx & 127)] = 1u;
                    const float cdx = static_cast<float>(scx - maskCenterCx);
                    const float cdz = static_cast<float>(scz - maskCenterCz);
                    maxOccChunkDist = std::max(maxOccChunkDist, std::sqrt(cdx * cdx + cdz * cdz));
                }
            }
            g_lodMaskMaxDistBlocks = maxOccChunkDist * 16.0f + 48.0f;

            bool maskChanged = !g_lodMaskInitialized || !g_tlasMaskCenterInit
                || maskCenterCx != g_lodMaskCenterCx || maskCenterCz != g_lodMaskCenterCz;
            bool anyTransitioning = false;
            uint32_t maskedChunks = 0u;
            for (size_t i = 0u; i < ORION_LOD_MASK_BYTES; ++i)
            {
                if (g_tlasPresentScratch[i] != 0u)
                {
                    if (g_tlasChunkAge[i] < 2u)
                    {
                        ++g_tlasChunkAge[i];
                        anyTransitioning = true;
                    }
                }
                else
                {
                    g_tlasChunkAge[i] = 0u;
                }
                const uint8_t nextVal = (g_tlasChunkAge[i] >= 2u) ? 1u : 0u;
                maskedChunks += nextVal;
                if (g_lodMaskShadow[i] != nextVal)
                {
                    g_lodMaskShadow[i] = nextVal;
                    maskChanged = true;
                }
            }
            static bool s_loggedNonZeroMask = false;
            if (!s_loggedNonZeroMask && maskedChunks > 0u)
            {
                s_loggedNonZeroMask = true;
                RTLog("[ORION-LOD] TLAS occupancy mask active: maskedChunks=" + std::to_string(maskedChunks));
            }
            g_lodMaskCenterCx = maskCenterCx;
            g_lodMaskCenterCz = maskCenterCz;
            g_tlasMaskCenterInit = true;
            g_lodMaskInitialized = true;
            g_lastTlasSectionCount = tlasCount;
            g_tlasAnyTransitioning = anyTransitioning;
            if (maskChanged)
            {
                g_lodMaskDirty = true;
            }
        }

        void* maskMapped = g_orionLodMaskStagingMapped[ringIdx];
        VkBuffer maskStagingBuf = g_orionLodMaskStagingBuffer[ringIdx];
        if (g_lodMaskDirty && maskMapped != nullptr && maskStagingBuf != VK_NULL_HANDLE)
        {
            std::memcpy(maskMapped, g_lodMaskShadow.data(), ORION_LOD_MASK_BYTES);
            g_lodMaskDirty = false;

            VkImageMemoryBarrier toDst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            toDst.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toDst.image = g_orionLodMaskImage;
            toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
            toDst.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0u, 0u, nullptr, 0u, nullptr, 1u, &toDst);

            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            region.imageExtent = {ORION_LOD_MASK_DIM, ORION_LOD_MASK_DIM, 1u};
            vkCmdCopyBufferToImage(cmd, maskStagingBuf, g_orionLodMaskImage,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &region);

            VkImageMemoryBarrier toRead = toDst;
            toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                0u, 0u, nullptr, 0u, nullptr, 1u, &toRead);
        }
    }

    // 3. 严格不相交 DH 四叉树遍历（自顶向下 L4->L0，绝对零重叠/零闪烁）
    FrustumPlane frustum[6]{};
    bool hasFrustum = false;
    if (g_cameraUboMapped != nullptr)
    {
        const CameraUBO* ubo = static_cast<const CameraUBO*>(g_cameraUboMapped);
        extractFrustumPlanes(ubo->viewProj, frustum);
        hasFrustum = true;
    }

    const float innerFullSkipRadius = std::max(0.0f, vanillaBlocks - 64.0f);
    const float minWorldY = static_cast<float>(g_lodMinY.load());
    const float maxWorldY = static_cast<float>(g_lodMaxY.load());
    const float lodSnapCamX = std::floor(static_cast<float>(camX) / 16.0f) * 16.0f + 8.0f;
    const float lodSnapCamZ = std::floor(static_cast<float>(camZ) / 16.0f) * 16.0f + 8.0f;

    const double dhLogBase = std::log(kDhQuadBase[qIdx]);
    auto dhExpectedLod = [&](double distBlocks) -> int32_t {
        if (distBlocks < dhUnit) return 0;
        const int32_t raw = static_cast<int32_t>(std::floor(std::log(distBlocks / dhUnit) / dhLogBase));
        return std::clamp(raw, 0, static_cast<int32_t>(ORION_LOD_MAX_LEVELS - 1u));
    };

    struct ReadyEntry
    {
        ColumnKey key;
        uint32_t gen;
        uint8_t val;
    };
    static std::vector<ReadyEntry> readyTable;
    static uint32_t readyGen = 0u;
    const size_t neededReady = std::max<size_t>(32768u, g_gpuColumns.size() * 4u);
    size_t readyCap = 32768u;
    while (readyCap < neededReady) readyCap <<= 1u;
    if (readyTable.size() != readyCap)
    {
        readyTable.assign(readyCap, ReadyEntry{});
        readyGen = 1u;
    }
    else
    {
        ++readyGen;
        if (readyGen == 0u)
        {
            std::fill(readyTable.begin(), readyTable.end(), ReadyEntry{});
            readyGen = 1u;
        }
    }
    const size_t readyMask = readyCap - 1u;
    const uint32_t curReadyGen = readyGen;
    auto readyFind = [&](const ColumnKey& k, uint8_t& outVal) -> bool {
        size_t idx = ColumnKeyHash{}(k) & readyMask;
        while (readyTable[idx].gen == curReadyGen)
        {
            if (readyTable[idx].key == k)
            {
                outVal = readyTable[idx].val;
                return true;
            }
            idx = (idx + 1u) & readyMask;
        }
        return false;
    };
    auto readyInsert = [&](const ColumnKey& k, uint8_t v) {
        size_t idx = ColumnKeyHash{}(k) & readyMask;
        while (readyTable[idx].gen == curReadyGen)
        {
            if (readyTable[idx].key == k)
            {
                readyTable[idx].val = v;
                return;
            }
            idx = (idx + 1u) & readyMask;
        }
        readyTable[idx] = ReadyEntry{k, curReadyGen, v};
    };

    auto hasRenderableTree = [&](auto& selfRef, int32_t lod, int32_t cx, int32_t cz) -> bool {
        const ColumnKey key{lod, cx, cz};
        uint8_t cachedVal = 0u;
        if (readyFind(key, cachedVal))
        {
            return cachedVal != 0u;
        }
        if (lod == 0 && innerFullSkipRadius > 0.0f)
        {
            const float cBlocks = static_cast<float>(ORION_LOD_SLICE_DIM);
            const float cMinX = static_cast<float>(cx) * cBlocks;
            const float cMinZ = static_cast<float>(cz) * cBlocks;
            const float cMaxX = cMinX + cBlocks;
            const float cMaxZ = cMinZ + cBlocks;
            const float cFarDx = std::max(std::abs(cMinX - static_cast<float>(camX)), std::abs(cMaxX - static_cast<float>(camX)));
            const float cFarDz = std::max(std::abs(cMinZ - static_cast<float>(camZ)), std::abs(cMaxZ - static_cast<float>(camZ)));
            if (cFarDx * cFarDx + cFarDz * cFarDz < innerFullSkipRadius * innerFullSkipRadius)
            {
                readyInsert(key, 1u);
                return true;
            }
        }
        if (g_gpuColumns.find(key) != g_gpuColumns.end())
        {
            readyInsert(key, 1u);
            return true;
        }
        bool ok = false;
        if (lod > 0)
        {
            ok = selfRef(selfRef, lod - 1, cx * 2,     cz * 2)
              && selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2)
              && selfRef(selfRef, lod - 1, cx * 2,     cz * 2 + 1)
              && selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2 + 1);
        }
        readyInsert(key, ok ? 1u : 0u);
        return ok;
    };

    struct SliceDraw
    {
        double distSq;
        int32_t lod;
        float originX;
        float originY;
        float originZ;
        uint32_t firstQuad;
        uint32_t quadCount;
    };
    static std::vector<SliceDraw> opaqueCutoutDraws;
    static std::vector<SliceDraw> opaqueSolidDraws;
    static std::vector<SliceDraw> waterCutoutDraws;
    static std::vector<SliceDraw> waterSolidDraws;
    opaqueCutoutDraws.clear();
    opaqueSolidDraws.clear();
    waterCutoutDraws.clear();
    waterSolidDraws.clear();
    opaqueCutoutDraws.reserve(g_gpuColumns.size());
    opaqueSolidDraws.reserve(g_gpuColumns.size() * 2u);

    const bool hasSolidPipeline = (g_orionLodSolidPipeline != VK_NULL_HANDLE);
    const float opaqueCutoutRadius = std::max(std::max(g_lodMaskMaxDistBlocks, vanillaBlocks + 64.0f), 240.0f);
    const float opaqueCutoutRadiusSq = opaqueCutoutRadius * opaqueCutoutRadius;
    const float waterCutoutRadius = std::max(g_lodMaskMaxDistBlocks, vanillaBlocks + 64.0f);
    const float waterCutoutRadiusSq = waterCutoutRadius * waterCutoutRadius;

    auto visitNode = [&](auto& selfRef, int32_t lod, int32_t cx, int32_t cz) -> void {
        const float xzStep = static_cast<float>(kXzStep[lod]);
        const float yStep = static_cast<float>(kYStep[lod]);
        const float colBlocks = static_cast<float>(ORION_LOD_SLICE_DIM) * xzStep;
        const float sliceHeight = static_cast<float>(ORION_LOD_SLICE_DIM) * yStep;

        const float minX = static_cast<float>(cx) * colBlocks;
        const float minZ = static_cast<float>(cz) * colBlocks;
        const float maxX = minX + colBlocks;
        const float maxZ = minZ + colBlocks;

        const float clampedX = std::clamp(static_cast<float>(camX), minX, maxX);
        const float clampedZ = std::clamp(static_cast<float>(camZ), minZ, maxZ);
        const float nearDx = clampedX - static_cast<float>(camX);
        const float nearDz = clampedZ - static_cast<float>(camZ);
        const float nearDistSq = nearDx * nearDx + nearDz * nearDz;
        if (nearDistSq > (outerRadiusBlocks + colBlocks) * (outerRadiusBlocks + colBlocks))
        {
            return;
        }

        const float farDx = std::max(std::abs(minX - static_cast<float>(camX)), std::abs(maxX - static_cast<float>(camX)));
        const float farDz = std::max(std::abs(minZ - static_cast<float>(camZ)), std::abs(maxZ - static_cast<float>(camZ)));
        const float farDistSq = farDx * farDx + farDz * farDz;
        if (farDistSq < innerFullSkipRadius * innerFullSkipRadius)
        {
            return;
        }

        if (hasFrustum && !aabbInsideFrustum(frustum, minX, minWorldY, minZ, maxX, maxWorldY, maxZ))
        {
            return;
        }

        const float snapDx = std::clamp(lodSnapCamX, minX, maxX) - lodSnapCamX;
        const float snapDz = std::clamp(lodSnapCamZ, minZ, maxZ) - lodSnapCamZ;
        const int32_t expectedLod = dhExpectedLod(std::sqrt(static_cast<double>(snapDx * snapDx + snapDz * snapDz)));
        auto selfIt = g_gpuColumns.find(ColumnKey{lod, cx, cz});
        const bool selfResident = (selfIt != g_gpuColumns.end());

        if (lod > 0 && lod > expectedLod)
        {
            bool canSubdivide = !selfResident;
            if (selfResident)
            {
                canSubdivide = hasRenderableTree(hasRenderableTree, lod - 1, cx * 2,     cz * 2)
                            && hasRenderableTree(hasRenderableTree, lod - 1, cx * 2 + 1, cz * 2)
                            && hasRenderableTree(hasRenderableTree, lod - 1, cx * 2,     cz * 2 + 1)
                            && hasRenderableTree(hasRenderableTree, lod - 1, cx * 2 + 1, cz * 2 + 1);
            }
            if (canSubdivide)
            {
                if (selfResident)
                {
                    selfIt->second.lastUsedFrame = g_lodRenderFrame;
                }
                selfRef(selfRef, lod - 1, cx * 2,     cz * 2);
                selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2);
                selfRef(selfRef, lod - 1, cx * 2,     cz * 2 + 1);
                selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2 + 1);
                return;
            }
        }

        if (selfResident)
        {
            GpuColumnResident& col = selfIt->second;
            col.lastUsedFrame = g_lodRenderFrame;
            if (col.slices.empty())
            {
                return;
            }
            const double centerX = 0.5 * (minX + maxX) - camX;
            const double centerZ = 0.5 * (minZ + maxZ) - camZ;
            for (const auto& s : col.slices)
            {
                const float minY = static_cast<float>(s.ty) * sliceHeight;
                const float maxY = minY + sliceHeight;
                if (hasFrustum && !aabbInsideFrustum(frustum, minX, minY, minZ, maxX, maxY, maxZ))
                {
                    continue;
                }
                const double centerY = 0.5 * (minY + maxY) - camY;
                const double distSq = centerX * centerX + centerY * centerY + centerZ * centerZ;
                if (s.opaqueQuads > 0u)
                {
                    const SliceDraw sd{distSq, lod, minX, minY, minZ, s.quadOffset, s.opaqueQuads};
                    if (!hasSolidPipeline || nearDistSq <= opaqueCutoutRadiusSq)
                    {
                        opaqueCutoutDraws.push_back(sd);
                    }
                    else
                    {
                        opaqueSolidDraws.push_back(sd);
                    }
                }
                if (s.waterQuads > 0u)
                {
                    const SliceDraw sd{distSq, lod, minX, minY, minZ, s.quadOffset + s.opaqueQuads, s.waterQuads};
                    if (!hasSolidPipeline || nearDistSq <= waterCutoutRadiusSq)
                    {
                        waterCutoutDraws.push_back(sd);
                    }
                    else
                    {
                        waterSolidDraws.push_back(sd);
                    }
                }
            }
            return;
        }

        if (lod > 0)
        {
            selfRef(selfRef, lod - 1, cx * 2,     cz * 2);
            selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2);
            selfRef(selfRef, lod - 1, cx * 2,     cz * 2 + 1);
            selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2 + 1);
        }
    };

    const double rootColBlocks = static_cast<double>(ORION_LOD_SLICE_DIM * kXzStep[4]); // 512.0
    const int32_t camRootX = static_cast<int32_t>(std::floor(camX / rootColBlocks));
    const int32_t camRootZ = static_cast<int32_t>(std::floor(camZ / rootColBlocks));
    const int32_t rootR = std::max(1, static_cast<int32_t>(std::ceil((static_cast<double>(outerRadiusBlocks) + rootColBlocks) / rootColBlocks)));
    for (int32_t dz = -rootR; dz <= rootR; ++dz)
    {
        for (int32_t dx = -rootR; dx <= rootR; ++dx)
        {
            visitNode(visitNode, 4, camRootX + dx, camRootZ + dz);
        }
    }

    auto frontToBack = [](const SliceDraw& a, const SliceDraw& b) { return a.distSq < b.distSq; };
    std::sort(opaqueCutoutDraws.begin(), opaqueCutoutDraws.end(), frontToBack);
    std::sort(opaqueSolidDraws.begin(), opaqueSolidDraws.end(), frontToBack);
    std::sort(waterCutoutDraws.begin(), waterCutoutDraws.end(), frontToBack);
    std::sort(waterSolidDraws.begin(), waterSolidDraws.end(), frontToBack);

    // 4. 硬件光栅 RenderPass
    VkClearValue clears[4]{};
    clears[0].color.float32[3] = 1.0f;
    clears[1].color.float32[0] = 0.5f;
    clears[1].color.float32[1] = 0.5f;
    clears[3].depthStencil.depth = 0.0f; // Reverse-Z far clear

    VkRenderPassBeginInfo rpBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rpBegin.renderPass = g_orionLodRenderPass;
    rpBegin.framebuffer = g_orionLodFramebuffer;
    rpBegin.renderArea = {{0, 0}, {g_orionLodWidth, g_orionLodHeight}};
    rpBegin.clearValueCount = 4u;
    rpBegin.pClearValues = clears;

    vkCmdBeginRenderPass(cmd, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);

    OrionLodSliceMeta* sliceOut = static_cast<OrionLodSliceMeta*>(g_orionLodSliceTableMapped[ringIdx]);
    if (sliceOut != nullptr &&
        (!opaqueCutoutDraws.empty() || !opaqueSolidDraws.empty() ||
         !waterCutoutDraws.empty() || !waterSolidDraws.empty()))
    {
        VkViewport viewport{0.0f, 0.0f,
            static_cast<float>(g_orionLodWidth), static_cast<float>(g_orionLodHeight),
            0.0f, 1.0f};
        vkCmdSetViewport(cmd, 0u, 1u, &viewport);

        VkRect2D scissor{{0, 0}, {g_orionLodWidth, g_orionLodHeight}};
        vkCmdSetScissor(cmd, 0u, 1u, &scissor);

        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
            g_orionLodPipelineLayout, 0u, 1u, &g_orionLodDescriptorSet[ringIdx], 0u, nullptr);

        float jitterNdcX = 0.0f;
        float jitterNdcY = 0.0f;
        if (g_cameraUboMapped != nullptr && g_orionLodWidth > 0u && g_orionLodHeight > 0u)
        {
            const CameraUBO* ubo = static_cast<const CameraUBO*>(g_cameraUboMapped);
            float jx = 0.0f;
            float jy = 0.0f;
            GetDLSSFrameJitter(ubo->frameCount, jx, jy);
            jitterNdcX = -2.0f * jx / static_cast<float>(g_orionLodWidth);
            jitterNdcY = -2.0f * jy / static_cast<float>(g_orionLodHeight);
        }

        const uint32_t hasAtlas = (g_voxyAtlasView != VK_NULL_HANDLE) ? 1u : 0u;
        OrionLodPushConstants pc{};
        pc.jitterNdcX = jitterNdcX;
        pc.jitterNdcY = jitterNdcY;
        pc.hasAtlas = hasAtlas;
        pc.maskCenterCx = maskCenterCx;
        pc.maskCenterCz = maskCenterCz;
        vkCmdPushConstants(cmd, g_orionLodPipelineLayout,
            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
            0u, sizeof(pc), &pc);

        uint32_t sliceIdx = 0u;
        auto emitDraws = [&](const std::vector<SliceDraw>& list) {
            for (const auto& d : list)
            {
                if (sliceIdx >= ORION_LOD_MAX_DRAW_SLICES)
                {
                    break;
                }
                OrionLodSliceMeta& sm = sliceOut[sliceIdx];
                sm.tileOriginX = d.originX;
                sm.tileOriginY = d.originY;
                sm.tileOriginZ = d.originZ;
                sm.xzStep = static_cast<float>(kXzStep[d.lod]);
                sm.yStep = static_cast<float>(kYStep[d.lod]);
                sm.lodLevel = static_cast<float>(d.lod);
                sm.firstQuad = d.firstQuad;
                sm.pad0 = 0u;

                vkCmdDraw(cmd, d.quadCount * 6u, 1u, 0u, sliceIdx);
                ++sliceIdx;
            }
        };

        if (!opaqueCutoutDraws.empty())
        {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_orionLodPipeline);
            emitDraws(opaqueCutoutDraws);
        }
        if (!opaqueSolidDraws.empty())
        {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_orionLodSolidPipeline);
            emitDraws(opaqueSolidDraws);
        }
        if (!waterCutoutDraws.empty())
        {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_orionLodPipeline);
            emitDraws(waterCutoutDraws);
        }
        if (!waterSolidDraws.empty())
        {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_orionLodSolidPipeline);
            emitDraws(waterSolidDraws);
        }
    }

    vkCmdEndRenderPass(cmd);
}

namespace
{
constexpr uint32_t LOD_NN_MLP_PARAMS = 1216u;
constexpr uint32_t LOD_NN_TOTAL_PARAMS = 1216u;
constexpr VkDeviceSize LOD_NN_WEIGHTS_BYTES = static_cast<VkDeviceSize>(LOD_NN_TOTAL_PARAMS) * sizeof(float);
constexpr VkDeviceSize LOD_NN_ADAM_BYTES = static_cast<VkDeviceSize>(LOD_NN_TOTAL_PARAMS) * 2ull * sizeof(float);
constexpr VkDeviceSize LOD_NN_GRADS_BYTES = static_cast<VkDeviceSize>(LOD_NN_TOTAL_PARAMS) * sizeof(int32_t);
constexpr VkDeviceSize LOD_NN_META_BYTES = 32ull;

struct LodNnPushConstants
{
    uint32_t width;
    uint32_t height;
    uint32_t frameSeed;
    uint32_t flags;
    float jitterX;
    float jitterY;
    float strength;
    float pad0;
};
static_assert(sizeof(LodNnPushConstants) == 32u, "LodNnPushConstants must be 32 bytes");

struct LodNnMetaReadback
{
    uint32_t trainStep;
    uint32_t validSamples;
    int32_t lossSumFix;
    uint32_t lastValidSamples;
    float lastMeanLoss;
    uint32_t pad0;
    uint32_t pad1;
    uint32_t pad2;
};
static_assert(sizeof(LodNnMetaReadback) == 32u, "LodNnMetaReadback must be 32 bytes");

std::atomic<int32_t> g_lodNeuralMode{2};
std::atomic<bool> g_lodNeuralResetRequested{true};
int32_t g_lodNeuralLastDimKind = -1;

VkDescriptorSetLayout g_lodNnSetLayout = VK_NULL_HANDLE;
VkDescriptorPool g_lodNnDescPool = VK_NULL_HANDLE;
VkDescriptorSet g_lodNnDescSet = VK_NULL_HANDLE;
VkPipelineLayout g_lodNnPipeLayout = VK_NULL_HANDLE;
VkPipeline g_lodNnTrainPipeline = VK_NULL_HANDLE;
VkPipeline g_lodNnAdamPipeline = VK_NULL_HANDLE;
VkPipeline g_lodNnInferPipeline = VK_NULL_HANDLE;
bool g_lodNnPipelinesFailed = false;

VkBuffer g_lodNnWeightsBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_lodNnWeightsMemory = VK_NULL_HANDLE;
VkBuffer g_lodNnInferWeightsBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_lodNnInferWeightsMemory = VK_NULL_HANDLE;
VkBuffer g_lodNnAdamBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_lodNnAdamMemory = VK_NULL_HANDLE;
VkBuffer g_lodNnGradsBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_lodNnGradsMemory = VK_NULL_HANDLE;
VkBuffer g_lodNnMetaBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_lodNnMetaMemory = VK_NULL_HANDLE;

VkBuffer g_lodNnInitStagingBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_lodNnInitStagingMemory = VK_NULL_HANDLE;
VkBuffer g_lodNnReadbackBuffer = VK_NULL_HANDLE;
VkDeviceMemory g_lodNnReadbackMemory = VK_NULL_HANDLE;
void* g_lodNnReadbackMapped = nullptr;
bool g_lodNnHasReadback = false;
uint64_t g_lodNnLogCounter = 0u;
uint32_t g_lodNnLastTrainStep = 0u;

VkImage g_lodNnDummyR8uiImage = VK_NULL_HANDLE;
VkDeviceMemory g_lodNnDummyR8uiMemory = VK_NULL_HANDLE;
VkImageView g_lodNnDummyR8uiView = VK_NULL_HANDLE;

VkImageView g_lodNnBoundRtOut = VK_NULL_HANDLE;
VkImageView g_lodNnBoundDepth = VK_NULL_HANDLE;
VkImageView g_lodNnBoundDiffAlb = VK_NULL_HANDLE;
VkImageView g_lodNnBoundNormRough = VK_NULL_HANDLE;
VkImageView g_lodNnBoundLodCol = VK_NULL_HANDLE;
VkImageView g_lodNnBoundLodNorm = VK_NULL_HANDLE;
VkImageView g_lodNnBoundLodDepth = VK_NULL_HANDLE;
VkImageView g_lodNnBoundSkyScat = VK_NULL_HANDLE;
VkImageView g_lodNnBoundSkyTrans = VK_NULL_HANDLE;
VkImageView g_lodNnBoundSkyAerial = VK_NULL_HANDLE;
VkImageView g_lodNnBoundSunFar = VK_NULL_HANDLE;
VkBuffer g_lodNnBoundCamUbo = VK_NULL_HANDLE;
VkImageView g_lodNnBoundK2Gi = VK_NULL_HANDLE;
VkImageView g_lodNnBoundK2Dir = VK_NULL_HANDLE;
VkBuffer g_lodNnBoundK1Landing = VK_NULL_HANDLE;
VkImageView g_lodNnBoundSparseMask = VK_NULL_HANDLE;
VkImageView g_lodNnBoundSpecHitDist = VK_NULL_HANDLE;

void destroyLodNnBuffer(VkBuffer& buf, VkDeviceMemory& mem)
{
    if (buf != VK_NULL_HANDLE) { vkDestroyBuffer(g_device, buf, nullptr); buf = VK_NULL_HANDLE; }
    if (mem != VK_NULL_HANDLE) { vkFreeMemory(g_device, mem, nullptr); mem = VK_NULL_HANDLE; }
}

void destroyOrionLodNeuralResources()
{
    if (g_device != VK_NULL_HANDLE)
    {
        if (g_lodNnReadbackMapped != nullptr)
        {
            vkUnmapMemory(g_device, g_lodNnReadbackMemory);
            g_lodNnReadbackMapped = nullptr;
        }
        destroyLodNnBuffer(g_lodNnReadbackBuffer, g_lodNnReadbackMemory);
        destroyLodNnBuffer(g_lodNnInitStagingBuffer, g_lodNnInitStagingMemory);
        destroyLodNnBuffer(g_lodNnWeightsBuffer, g_lodNnWeightsMemory);
        destroyLodNnBuffer(g_lodNnInferWeightsBuffer, g_lodNnInferWeightsMemory);
        destroyLodNnBuffer(g_lodNnAdamBuffer, g_lodNnAdamMemory);
        destroyLodNnBuffer(g_lodNnGradsBuffer, g_lodNnGradsMemory);
        destroyLodNnBuffer(g_lodNnMetaBuffer, g_lodNnMetaMemory);
        destroyLodImage2D(g_lodNnDummyR8uiImage, g_lodNnDummyR8uiMemory, g_lodNnDummyR8uiView);

        if (g_lodNnTrainPipeline != VK_NULL_HANDLE) { vkDestroyPipeline(g_device, g_lodNnTrainPipeline, nullptr); g_lodNnTrainPipeline = VK_NULL_HANDLE; }
        if (g_lodNnAdamPipeline != VK_NULL_HANDLE)  { vkDestroyPipeline(g_device, g_lodNnAdamPipeline, nullptr);  g_lodNnAdamPipeline = VK_NULL_HANDLE; }
        if (g_lodNnInferPipeline != VK_NULL_HANDLE) { vkDestroyPipeline(g_device, g_lodNnInferPipeline, nullptr); g_lodNnInferPipeline = VK_NULL_HANDLE; }
        if (g_lodNnPipeLayout != VK_NULL_HANDLE)    { vkDestroyPipelineLayout(g_device, g_lodNnPipeLayout, nullptr); g_lodNnPipeLayout = VK_NULL_HANDLE; }
        if (g_lodNnDescPool != VK_NULL_HANDLE)      { vkDestroyDescriptorPool(g_device, g_lodNnDescPool, nullptr); g_lodNnDescPool = VK_NULL_HANDLE; g_lodNnDescSet = VK_NULL_HANDLE; }
        if (g_lodNnSetLayout != VK_NULL_HANDLE)     { vkDestroyDescriptorSetLayout(g_device, g_lodNnSetLayout, nullptr); g_lodNnSetLayout = VK_NULL_HANDLE; }
    }
    g_lodNnPipelinesFailed = false;
    g_lodNnHasReadback = false;
    g_lodNnLogCounter = 0u;
    g_lodNnLastTrainStep = 0u;
    g_lodNnBoundRtOut = VK_NULL_HANDLE;
    g_lodNnBoundDepth = VK_NULL_HANDLE;
    g_lodNnBoundDiffAlb = VK_NULL_HANDLE;
    g_lodNnBoundNormRough = VK_NULL_HANDLE;
    g_lodNnBoundLodCol = VK_NULL_HANDLE;
    g_lodNnBoundLodNorm = VK_NULL_HANDLE;
    g_lodNnBoundLodDepth = VK_NULL_HANDLE;
    g_lodNnBoundSkyScat = VK_NULL_HANDLE;
    g_lodNnBoundSkyTrans = VK_NULL_HANDLE;
    g_lodNnBoundSkyAerial = VK_NULL_HANDLE;
    g_lodNnBoundSunFar = VK_NULL_HANDLE;
    g_lodNnBoundCamUbo = VK_NULL_HANDLE;
    g_lodNnBoundK2Gi = VK_NULL_HANDLE;
    g_lodNnBoundK2Dir = VK_NULL_HANDLE;
    g_lodNnBoundK1Landing = VK_NULL_HANDLE;
    g_lodNnBoundSparseMask = VK_NULL_HANDLE;
    g_lodNnBoundSpecHitDist = VK_NULL_HANDLE;
    g_lodNeuralResetRequested.store(true);
}

bool ensureOrionLodNeuralResources()
{
    if (g_lodNnPipelinesFailed)
    {
        return false;
    }
    if (g_lodNnTrainPipeline != VK_NULL_HANDLE && g_lodNnAdamPipeline != VK_NULL_HANDLE &&
        g_lodNnInferPipeline != VK_NULL_HANDLE && g_lodNnWeightsBuffer != VK_NULL_HANDLE &&
        g_lodNnInferWeightsBuffer != VK_NULL_HANDLE && g_lodNnDummyR8uiView != VK_NULL_HANDLE)
    {
        return true;
    }

    if (g_lodNnSetLayout == VK_NULL_HANDLE)
    {
        std::array<VkDescriptorSetLayoutBinding, 22> bindings{};
        bindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        for (uint32_t i = 1u; i <= 7u; ++i)
        {
            bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        for (uint32_t i = 8u; i <= 11u; ++i)
        {
            bindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        for (uint32_t i = 12u; i <= 16u; ++i)
        {
            bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        bindings[17] = {17u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        bindings[18] = {18u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        bindings[19] = {19u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        bindings[20] = {20u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        bindings[21] = {21u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = static_cast<uint32_t>(bindings.size());
        li.pBindings = bindings.data();
        check(vkCreateDescriptorSetLayout(g_device, &li, nullptr, &g_lodNnSetLayout),
            "lod neural descriptor set layout failed");
    }

    if (g_lodNnDescPool == VK_NULL_HANDLE)
    {
        VkDescriptorPoolSize poolSizes[4]{
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 11u},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4u},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6u}
        };
        VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pi.maxSets = 1u;
        pi.poolSizeCount = 4u;
        pi.pPoolSizes = poolSizes;
        check(vkCreateDescriptorPool(g_device, &pi, nullptr, &g_lodNnDescPool),
            "lod neural descriptor pool failed");

        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = g_lodNnDescPool;
        ai.descriptorSetCount = 1u;
        ai.pSetLayouts = &g_lodNnSetLayout;
        check(vkAllocateDescriptorSets(g_device, &ai, &g_lodNnDescSet),
            "lod neural descriptor set alloc failed");
    }

    if (g_lodNnPipeLayout == VK_NULL_HANDLE)
    {
        VkPushConstantRange pcRange{VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(LodNnPushConstants)};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1u;
        pli.pSetLayouts = &g_lodNnSetLayout;
        pli.pushConstantRangeCount = 1u;
        pli.pPushConstantRanges = &pcRange;
        check(vkCreatePipelineLayout(g_device, &pli, nullptr, &g_lodNnPipeLayout),
            "lod neural pipeline layout failed");
    }

    auto makeCompPipe = [](const char* path, VkPipeline& outPipe) -> bool {
        if (outPipe != VK_NULL_HANDLE) return true;
        const std::vector<uint8_t> spv = loadSpv(path);
        if (spv.empty())
        {
            RTLog(std::string("[ORION-LOD-NN] missing spv: ") + path);
            return false;
        }
        VkShaderModule mod = createShaderModule(g_device, spv);
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = mod;
        ci.stage.pName = "main";
        ci.layout = g_lodNnPipeLayout;
        VkResult res = vkCreateComputePipelines(g_device, VK_NULL_HANDLE, 1u, &ci, nullptr, &outPipe);
        vkDestroyShaderModule(g_device, mod, nullptr);
        if (res != VK_SUCCESS)
        {
            RTLog(std::string("[ORION-LOD-NN] pipeline create failed: ") + path);
            return false;
        }
        return true;
    };

    if (!makeCompPipe("shaders/lod_neural_train.comp.spv", g_lodNnTrainPipeline) ||
        !makeCompPipe("shaders/lod_neural_adam.comp.spv", g_lodNnAdamPipeline) ||
        !makeCompPipe("shaders/lod_neural_infer.comp.spv", g_lodNnInferPipeline))
    {
        g_lodNnPipelinesFailed = true;
        return false;
    }

    if (g_lodNnDummyR8uiImage == VK_NULL_HANDLE)
    {
        createLodImage2D(1u, 1u, VK_FORMAT_R8_UINT,
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT,
            g_lodNnDummyR8uiImage, g_lodNnDummyR8uiMemory, g_lodNnDummyR8uiView);

        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = g_rtCommandPool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1u;
        VkCommandBuffer initCmd = VK_NULL_HANDLE;
        check(vkAllocateCommandBuffers(g_device, &cai, &initCmd), "lod nn dummy r8ui cmd alloc failed");

        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(initCmd, &bi), "lod nn dummy r8ui cmd begin failed");

        VkImageMemoryBarrier toDst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.image = g_lodNnDummyR8uiImage;
        toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(initCmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0u, 0u, nullptr, 0u, nullptr, 1u, &toDst);

        VkClearColorValue zero{};
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        vkCmdClearColorImage(initCmd, g_lodNnDummyR8uiImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1u, &range);

        VkImageMemoryBarrier toGen = toDst;
        toGen.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toGen.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toGen.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toGen.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(initCmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0u, 0u, nullptr, 0u, nullptr, 1u, &toGen);

        check(vkEndCommandBuffer(initCmd), "lod nn dummy r8ui cmd end failed");
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1u;
        si.pCommandBuffers = &initCmd;
        check(vkQueueSubmit(g_queue, 1u, &si, VK_NULL_HANDLE), "lod nn dummy r8ui submit failed");
        check(vkQueueWaitIdle(g_queue), "lod nn dummy r8ui wait failed");
        vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &initCmd);
    }

    if (g_lodNnWeightsBuffer == VK_NULL_HANDLE)
    {
        createBuffer(g_device, g_physicalDevice, LOD_NN_WEIGHTS_BYTES,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_lodNnWeightsBuffer, g_lodNnWeightsMemory, false);
        createBuffer(g_device, g_physicalDevice, LOD_NN_WEIGHTS_BYTES,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_lodNnInferWeightsBuffer, g_lodNnInferWeightsMemory, false);
        createBuffer(g_device, g_physicalDevice, LOD_NN_ADAM_BYTES,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_lodNnAdamBuffer, g_lodNnAdamMemory, false);
        createBuffer(g_device, g_physicalDevice, LOD_NN_GRADS_BYTES,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_lodNnGradsBuffer, g_lodNnGradsMemory, false);
        createBuffer(g_device, g_physicalDevice, LOD_NN_META_BYTES,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_lodNnMetaBuffer, g_lodNnMetaMemory, false);

        createBuffer(g_device, g_physicalDevice, LOD_NN_WEIGHTS_BYTES,
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            g_lodNnInitStagingBuffer, g_lodNnInitStagingMemory, true);
        void* initPtr = nullptr;
        check(vkMapMemory(g_device, g_lodNnInitStagingMemory, 0u, LOD_NN_WEIGHTS_BYTES, 0u, &initPtr),
            "lod neural init staging map failed");
        std::memset(initPtr, 0, static_cast<size_t>(LOD_NN_WEIGHTS_BYTES));
        float* wInit = static_cast<float*>(initPtr);
        uint32_t rng = 0x9E3779B9u;
        auto nextSigned = [&rng]() -> float {
            rng = rng * 1664525u + 1013904223u;
            return static_cast<float>((rng >> 8u) & 0xFFFFu) * (2.0f / 65535.0f) - 1.0f;
        };
        const float lim0 = std::sqrt(6.0f / (16.0f + 24.0f));
        for (uint32_t i = 0u; i < 384u; ++i)
        {
            wInit[i] = nextSigned() * lim0;
        }
        const float lim1 = std::sqrt(6.0f / (24.0f + 24.0f));
        for (uint32_t i = 408u; i < 984u; ++i)
        {
            wInit[i] = nextSigned() * lim1;
        }
        vkUnmapMemory(g_device, g_lodNnInitStagingMemory);

        createBuffer(g_device, g_physicalDevice, LOD_NN_META_BYTES,
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            g_lodNnReadbackBuffer, g_lodNnReadbackMemory, true);
        check(vkMapMemory(g_device, g_lodNnReadbackMemory, 0u, LOD_NN_META_BYTES, 0u, &g_lodNnReadbackMapped),
            "lod neural readback map failed");
        std::memset(g_lodNnReadbackMapped, 0, static_cast<size_t>(LOD_NN_META_BYTES));
        g_lodNeuralResetRequested.store(true);
    }

    return true;
}
} // namespace

void recordOrionLodNeuralRadiance(VkCommandBuffer cmd, uint32_t renderWidth, uint32_t renderHeight)
{
    const int32_t mode = g_lodNeuralMode.load();
    if (cmd == VK_NULL_HANDLE || !orionBuiltinLodActive() ||
        renderWidth == 0u || renderHeight == 0u ||
        g_cameraUboBuffer == VK_NULL_HANDLE ||
        g_rtOutputView == VK_NULL_HANDLE || g_rtOutputImage == VK_NULL_HANDLE ||
        g_dlssDepthView == VK_NULL_HANDLE || g_dlssDepthImage == VK_NULL_HANDLE ||
        g_rrDiffuseAlbedoView == VK_NULL_HANDLE || g_rrDiffuseAlbedoImage == VK_NULL_HANDLE ||
        g_rrNormalRoughnessView == VK_NULL_HANDLE || g_rrNormalRoughnessImage == VK_NULL_HANDLE ||
        g_rrSpecularHitDistanceView == VK_NULL_HANDLE || g_rrSpecularHitDistanceImage == VK_NULL_HANDLE ||
        g_orionLodColorView == VK_NULL_HANDLE || g_orionLodColorImage == VK_NULL_HANDLE ||
        g_orionLodNormalMatView == VK_NULL_HANDLE || g_orionLodNormalMatImage == VK_NULL_HANDLE ||
        g_orionLodDepthOutView == VK_NULL_HANDLE || g_orionLodDepthOutImage == VK_NULL_HANDLE ||
        g_skyAerialView == VK_NULL_HANDLE || g_hilLutSampler == VK_NULL_HANDLE)
    {
        return;
    }

    if (!ensureOrionLodNeuralResources())
    {
        return;
    }

    const bool hasSkyScat = (g_skyScatteringView != VK_NULL_HANDLE);
    const bool hasSkyTrans = (g_skyTransmittanceView != VK_NULL_HANDLE);
    const bool hasSkyAerial = (g_skyAerialView != VK_NULL_HANDLE && g_skyAerialLayout == VK_IMAGE_LAYOUT_GENERAL);
    const bool hasSunFar = (g_sunShadowFarView != VK_NULL_HANDLE && g_sunShadowFarSampler != VK_NULL_HANDLE &&
                            g_sunShadowFarLayout != VK_IMAGE_LAYOUT_UNDEFINED);

    const VkImageView skyScatView = hasSkyScat ? g_skyScatteringView : g_orionLodFallbackAtlasView;
    const VkImageView skyTransView = hasSkyTrans ? g_skyTransmittanceView : g_orionLodFallbackAtlasView;
    const VkImageView skyAerialView = g_skyAerialView;
    const VkImageView sunFarView = hasSunFar ? g_sunShadowFarView : g_orionLodFallbackAtlasView;

    const bool hasK1Landing = k1k2SplitEnabled() && g_k1LandingBuffer != VK_NULL_HANDLE;
    const bool hasK2GiTrace = hasK1Landing && k2DirectIndirectSplitEnabled() &&
                              g_k2GiTraceView != VK_NULL_HANDLE &&
                              g_k2DirectView != VK_NULL_HANDLE &&
                              g_cameraUboHost.giHalfParams[0] == 0.0f &&
                              g_perfGiBounces.load(std::memory_order_relaxed) > 0u;
    const bool checkSparseMask = hasK2GiTrace &&
                                 g_sparseActiveMaskView != VK_NULL_HANDLE &&
                                 g_sparseActiveMaskLayout == VK_IMAGE_LAYOUT_GENERAL &&
                                 sparseRatePercent() > 0 && sparseRatePercent() < 100;

    const VkImageView k2GiView = (g_k2GiTraceView != VK_NULL_HANDLE)
                                     ? g_k2GiTraceView : g_rtOutputView;
    const VkImageView k2DirView = (g_k2DirectView != VK_NULL_HANDLE)
                                      ? g_k2DirectView : g_rtOutputView;
    const VkBuffer k1LandingBuf = (g_k1LandingBuffer != VK_NULL_HANDLE) ? g_k1LandingBuffer : g_lodNnMetaBuffer;
    const VkImageView sparseMaskView = (g_sparseActiveMaskView != VK_NULL_HANDLE && g_sparseActiveMaskLayout == VK_IMAGE_LAYOUT_GENERAL)
                                           ? g_sparseActiveMaskView : g_lodNnDummyR8uiView;

    if (g_lodNnBoundCamUbo != g_cameraUboBuffer ||
        g_lodNnBoundRtOut != g_rtOutputView ||
        g_lodNnBoundDepth != g_dlssDepthView ||
        g_lodNnBoundDiffAlb != g_rrDiffuseAlbedoView ||
        g_lodNnBoundNormRough != g_rrNormalRoughnessView ||
        g_lodNnBoundLodCol != g_orionLodColorView ||
        g_lodNnBoundLodNorm != g_orionLodNormalMatView ||
        g_lodNnBoundLodDepth != g_orionLodDepthOutView ||
        g_lodNnBoundSkyScat != skyScatView ||
        g_lodNnBoundSkyTrans != skyTransView ||
        g_lodNnBoundSkyAerial != skyAerialView ||
        g_lodNnBoundSunFar != sunFarView ||
        g_lodNnBoundK2Gi != k2GiView ||
        g_lodNnBoundK2Dir != k2DirView ||
        g_lodNnBoundK1Landing != k1LandingBuf ||
        g_lodNnBoundSparseMask != sparseMaskView ||
        g_lodNnBoundSpecHitDist != g_rrSpecularHitDistanceView)
    {
        if (g_lodNnBoundRtOut != VK_NULL_HANDLE)
        {
            FGDeviceWaitIdle(g_device);
        }
        VkDescriptorBufferInfo camInfo{g_cameraUboBuffer, 0u, sizeof(CameraUBO)};
        VkDescriptorImageInfo imgInfos[7]{
            {VK_NULL_HANDLE, g_rtOutputView, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, g_dlssDepthView, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, g_rrDiffuseAlbedoView, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, g_rrNormalRoughnessView, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, g_orionLodColorView, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, g_orionLodNormalMatView, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, g_orionLodDepthOutView, VK_IMAGE_LAYOUT_GENERAL}
        };
        VkDescriptorImageInfo sampInfos[4]{
            {g_hilLutSampler, skyScatView, hasSkyScat ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {g_hilLutSampler, skyTransView, hasSkyTrans ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {g_hilLutSampler, skyAerialView, hasSkyAerial ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {hasSunFar ? g_sunShadowFarSampler : g_orionLodAtlasSampler, sunFarView,
             hasSunFar ? g_sunShadowFarLayout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}
        };
        VkDescriptorBufferInfo ssboInfos[5]{
            {g_lodNnWeightsBuffer, 0u, LOD_NN_WEIGHTS_BYTES},
            {g_lodNnAdamBuffer, 0u, LOD_NN_ADAM_BYTES},
            {g_lodNnGradsBuffer, 0u, LOD_NN_GRADS_BYTES},
            {g_lodNnMetaBuffer, 0u, LOD_NN_META_BYTES},
            {g_lodNnInferWeightsBuffer, 0u, LOD_NN_WEIGHTS_BYTES}
        };
        VkDescriptorImageInfo extraImgInfos[4]{
            {VK_NULL_HANDLE, k2GiView, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, k2DirView, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, sparseMaskView, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, g_rrSpecularHitDistanceView, VK_IMAGE_LAYOUT_GENERAL}
        };
        VkDescriptorBufferInfo landingInfo{k1LandingBuf, 0u, VK_WHOLE_SIZE};

        std::array<VkWriteDescriptorSet, 22> writes{};
        writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_lodNnDescSet, 0u, 0u, 1u,
                     VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &camInfo, nullptr};
        for (uint32_t i = 0u; i < 7u; ++i)
        {
            writes[1u + i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_lodNnDescSet, 1u + i, 0u, 1u,
                              VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &imgInfos[i], nullptr, nullptr};
        }
        for (uint32_t i = 0u; i < 4u; ++i)
        {
            writes[8u + i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_lodNnDescSet, 8u + i, 0u, 1u,
                              VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sampInfos[i], nullptr, nullptr};
        }
        for (uint32_t i = 0u; i < 5u; ++i)
        {
            writes[12u + i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_lodNnDescSet, 12u + i, 0u, 1u,
                               VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ssboInfos[i], nullptr};
        }
        writes[17] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_lodNnDescSet, 17u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &extraImgInfos[0], nullptr, nullptr};
        writes[18] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_lodNnDescSet, 18u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &extraImgInfos[1], nullptr, nullptr};
        writes[19] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_lodNnDescSet, 19u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &landingInfo, nullptr};
        writes[20] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_lodNnDescSet, 20u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &extraImgInfos[2], nullptr, nullptr};
        writes[21] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_lodNnDescSet, 21u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &extraImgInfos[3], nullptr, nullptr};
        vkUpdateDescriptorSets(g_device, static_cast<uint32_t>(writes.size()), writes.data(), 0u, nullptr);

        g_lodNnBoundCamUbo = g_cameraUboBuffer;
        g_lodNnBoundRtOut = g_rtOutputView;
        g_lodNnBoundDepth = g_dlssDepthView;
        g_lodNnBoundDiffAlb = g_rrDiffuseAlbedoView;
        g_lodNnBoundNormRough = g_rrNormalRoughnessView;
        g_lodNnBoundLodCol = g_orionLodColorView;
        g_lodNnBoundLodNorm = g_orionLodNormalMatView;
        g_lodNnBoundLodDepth = g_orionLodDepthOutView;
        g_lodNnBoundSkyScat = skyScatView;
        g_lodNnBoundSkyTrans = skyTransView;
        g_lodNnBoundSkyAerial = skyAerialView;
        g_lodNnBoundSunFar = sunFarView;
        g_lodNnBoundK2Gi = k2GiView;
        g_lodNnBoundK2Dir = k2DirView;
        g_lodNnBoundK1Landing = k1LandingBuf;
        g_lodNnBoundSparseMask = sparseMaskView;
        g_lodNnBoundSpecHitDist = g_rrSpecularHitDistanceView;
    }

    if (g_lodNeuralResetRequested.exchange(false))
    {
        g_lodNnLastTrainStep = 0u;
        VkBufferCopy copyReg{0u, 0u, LOD_NN_WEIGHTS_BYTES};
        vkCmdCopyBuffer(cmd, g_lodNnInitStagingBuffer, g_lodNnWeightsBuffer, 1u, &copyReg);
        vkCmdCopyBuffer(cmd, g_lodNnInitStagingBuffer, g_lodNnInferWeightsBuffer, 1u, &copyReg);
        vkCmdFillBuffer(cmd, g_lodNnAdamBuffer, 0u, LOD_NN_ADAM_BYTES, 0u);
        vkCmdFillBuffer(cmd, g_lodNnGradsBuffer, 0u, LOD_NN_GRADS_BYTES, 0u);
        vkCmdFillBuffer(cmd, g_lodNnMetaBuffer, 0u, LOD_NN_META_BYTES, 0u);

        VkMemoryBarrier transferBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        transferBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        transferBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0u, 1u, &transferBar, 0u, nullptr, 0u, nullptr);
    }

    VkImageMemoryBarrier preBarriers[5]{};
    auto setPre = [](VkImageMemoryBarrier& b, VkImage img, VkAccessFlags dst) {
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask = dst;
        b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    };
    setPre(preBarriers[0], g_rtOutputImage, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    setPre(preBarriers[1], g_dlssDepthImage, VK_ACCESS_SHADER_READ_BIT);
    setPre(preBarriers[2], g_rrDiffuseAlbedoImage, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    setPre(preBarriers[3], g_rrNormalRoughnessImage, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    setPre(preBarriers[4], g_rrSpecularHitDistanceImage, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    VkMemoryBarrier memPreBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    memPreBar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    memPreBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd,
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0u, 1u, &memPreBar, 0u, nullptr, 5u, preBarriers);

    uint32_t frameCount = 0u;
    float jx = 0.0f;
    float jy = 0.0f;
    if (g_cameraUboMapped != nullptr)
    {
        const CameraUBO* ubo = static_cast<const CameraUBO*>(g_cameraUboMapped);
        frameCount = ubo->frameCount;
        GetDLSSFrameJitter(frameCount, jx, jy);
    }

    static constexpr float kModeStrengths[4] = {0.0f, 0.50f, 0.85f, 1.00f};
    LodNnPushConstants pc{};
    pc.width = renderWidth;
    pc.height = renderHeight;
    pc.frameSeed = frameCount;
    pc.flags = (hasSkyScat ? 1u : 0u) | (hasSkyTrans ? 2u : 0u) | (hasSkyAerial ? 4u : 0u) | (hasSunFar ? 8u : 0u) |
               (hasK1Landing ? 16u : 0u) | (hasK2GiTrace ? 32u : 0u) | (checkSparseMask ? 64u : 0u);
    pc.jitterX = jx;
    pc.jitterY = jy;
    pc.strength = kModeStrengths[std::clamp(mode, 0, 3)];

    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_lodNnPipeLayout,
        0u, 1u, &g_lodNnDescSet, 0u, nullptr);
    vkCmdPushConstants(cmd, g_lodNnPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), &pc);

    const bool runTrainThisFrame = (mode > 0) && (g_lodNnLastTrainStep < 120u || (frameCount & 1u) == 0u);
    if (runTrainThisFrame)
    {
        // Pass 1: Self-Supervised Online Training (2,048 samples)
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_lodNnTrainPipeline);
        vkCmdDispatch(cmd, 32u, 1u, 1u);

        VkMemoryBarrier ssboBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        ssboBar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        ssboBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0u, 1u, &ssboBar, 0u, nullptr, 0u, nullptr);

        // Pass 2: Sparse Adam Update + Gradient Clear
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_lodNnAdamPipeline);
        vkCmdDispatch(cmd, (LOD_NN_TOTAL_PARAMS + 255u) / 256u, 1u, 1u);

        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0u, 1u, &ssboBar, 0u, nullptr, 0u, nullptr);
    }

    // Pass 3: True Light Color Restoration + Far-Field Differential Radiance Inference
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_lodNnInferPipeline);
    vkCmdDispatch(cmd, (renderWidth + 7u) / 8u, (renderHeight + 7u) / 8u, 1u);

    VkImageMemoryBarrier postRtBarriers[4]{};
    for (uint32_t i = 0u; i < 4u; ++i)
    {
        postRtBarriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        postRtBarriers[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        postRtBarriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        postRtBarriers[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        postRtBarriers[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        postRtBarriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        postRtBarriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        postRtBarriers[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    }
    postRtBarriers[0].image = g_rtOutputImage;
    postRtBarriers[1].image = g_rrDiffuseAlbedoImage;
    postRtBarriers[2].image = g_rrNormalRoughnessImage;
    postRtBarriers[3].image = g_rrSpecularHitDistanceImage;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
        0u, 0u, nullptr, 0u, nullptr, 4u, postRtBarriers);

    if (mode > 0)
    {
        ++g_lodNnLogCounter;
        if ((g_lodNnLogCounter % 300u) == 0u)
        {
            if (g_lodNnHasReadback && g_lodNnReadbackMapped != nullptr)
            {
                const LodNnMetaReadback* meta = static_cast<const LodNnMetaReadback*>(g_lodNnReadbackMapped);
                g_lodNnLastTrainStep = meta->trainStep;
                char logBuf[192];
                std::snprintf(logBuf, sizeof(logBuf),
                    "[ORION-LOD-NN] step=%u valid=%u/2048 meanLoss=%.4f strength=%.2f k2gi=%d",
                    meta->trainStep, meta->lastValidSamples, meta->lastMeanLoss, pc.strength,
                    hasK2GiTrace ? 1 : 0);
                RTLog(std::string(logBuf));
            }
            VkBufferCopy rbCopy{0u, 0u, LOD_NN_META_BYTES};
            vkCmdCopyBuffer(cmd, g_lodNnMetaBuffer, g_lodNnReadbackBuffer, 1u, &rbCopy);
            g_lodNnHasReadback = true;
        }
    }
}

void clearOrionLodState()
{
    g_lodEpoch.fetch_add(1u);
    g_lodNeuralResetRequested.store(true);
    std::lock_guard<std::mutex> ql(g_lodQueueMutex);
    g_pendingQuadColumns.clear();
    g_evictedColKeys.clear();
    g_pendingQuadCount.store(0, std::memory_order_relaxed);
}

void destroyOrionLodResources()
{
    destroyOrionLodNeuralResources();
    if (g_device != VK_NULL_HANDLE)
    {
        destroyOrionLodRenderTargets();
        destroyOrionLodPoolAndStaging();

        destroyLodImage2D(g_orionLodDummyRgba8Image, g_orionLodDummyRgba8Memory, g_orionLodDummyRgba8View);
        destroyLodImage2D(g_orionLodDummyR32fImage, g_orionLodDummyR32fMemory, g_orionLodDummyR32fView);
        destroyLodImage2D(g_orionLodFallbackAtlasImage, g_orionLodFallbackAtlasMemory, g_orionLodFallbackAtlasView);
        destroyLodImage2D(g_orionLodMaskImage, g_orionLodMaskMemory, g_orionLodMaskView);

        for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i)
        {
            if (g_orionLodMaskStagingMapped[i] != nullptr)
            {
                vkUnmapMemory(g_device, g_orionLodMaskStagingMemory[i]);
                g_orionLodMaskStagingMapped[i] = nullptr;
            }
            if (g_orionLodMaskStagingBuffer[i] != VK_NULL_HANDLE)
            {
                vkDestroyBuffer(g_device, g_orionLodMaskStagingBuffer[i], nullptr);
                g_orionLodMaskStagingBuffer[i] = VK_NULL_HANDLE;
            }
            if (g_orionLodMaskStagingMemory[i] != VK_NULL_HANDLE)
            {
                vkFreeMemory(g_device, g_orionLodMaskStagingMemory[i], nullptr);
                g_orionLodMaskStagingMemory[i] = VK_NULL_HANDLE;
            }
        }
        if (g_orionLodAtlasSampler != VK_NULL_HANDLE)
        {
            vkDestroySampler(g_device, g_orionLodAtlasSampler, nullptr);
            g_orionLodAtlasSampler = VK_NULL_HANDLE;
        }
        if (g_orionLodMaskSampler != VK_NULL_HANDLE)
        {
            vkDestroySampler(g_device, g_orionLodMaskSampler, nullptr);
            g_orionLodMaskSampler = VK_NULL_HANDLE;
        }

        if (g_orionLodSolidPipeline != VK_NULL_HANDLE)
        {
            vkDestroyPipeline(g_device, g_orionLodSolidPipeline, nullptr);
            g_orionLodSolidPipeline = VK_NULL_HANDLE;
        }
        if (g_orionLodPipeline != VK_NULL_HANDLE)
        {
            vkDestroyPipeline(g_device, g_orionLodPipeline, nullptr);
            g_orionLodPipeline = VK_NULL_HANDLE;
        }
        if (g_orionLodPipelineLayout != VK_NULL_HANDLE)
        {
            vkDestroyPipelineLayout(g_device, g_orionLodPipelineLayout, nullptr);
            g_orionLodPipelineLayout = VK_NULL_HANDLE;
        }
        if (g_orionLodDescriptorPool != VK_NULL_HANDLE)
        {
            vkDestroyDescriptorPool(g_device, g_orionLodDescriptorPool, nullptr);
            g_orionLodDescriptorPool = VK_NULL_HANDLE;
            for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i)
            {
                g_orionLodDescriptorSet[i] = VK_NULL_HANDLE;
            }
        }
        if (g_orionLodSetLayout != VK_NULL_HANDLE)
        {
            vkDestroyDescriptorSetLayout(g_device, g_orionLodSetLayout, nullptr);
            g_orionLodSetLayout = VK_NULL_HANDLE;
        }
        if (g_orionLodRenderPass != VK_NULL_HANDLE)
        {
            vkDestroyRenderPass(g_device, g_orionLodRenderPass, nullptr);
            g_orionLodRenderPass = VK_NULL_HANDLE;
        }
    }
    g_orionLodBoundAtlasView = VK_NULL_HANDLE;
    g_orionLodBoundRtPool = VK_NULL_HANDLE;
    g_orionLodBoundColorView = VK_NULL_HANDLE;
    g_orionLodBoundDepthView = VK_NULL_HANDLE;
    g_orionLodBoundNormView = VK_NULL_HANDLE;
    g_orionLodBoundActive = false;
    g_lodMaskInitialized = false;
}

// ---------------------------------------------------------------------------
// JNI 入口
// ---------------------------------------------------------------------------
extern "C" JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_configureOrionLod(
    JNIEnv* env, jclass,
    jboolean enabled, jint maxDistanceChunks,
    jint seaLevel, jint minY, jint maxY, jint dimKind, jstring cacheDir)
{
    const bool en = (enabled == JNI_TRUE);
    const int32_t clampedDist = std::clamp<int32_t>(maxDistanceChunks, 32, 256);

    const bool prevEn = g_lodEnabled.exchange(en);
    if (prevEn != en)
    {
        g_fogFroxelHistoryNeedsClear.store(true);
    }
    g_lodMaxDistanceChunks.store(clampedDist);
    g_lodSeaLevel.store(seaLevel);
    g_lodMinY.store(minY);
    g_lodMaxY.store(maxY);
    g_lodDimKind.store(dimKind);
    if (g_lodNeuralLastDimKind != dimKind)
    {
        g_lodNeuralLastDimKind = dimKind;
        g_lodNeuralResetRequested.store(true);
    }

    std::string dirStr;
    if (cacheDir != nullptr)
    {
        const char* utf = env->GetStringUTFChars(cacheDir, nullptr);
        if (utf != nullptr)
        {
            dirStr.assign(utf);
            env->ReleaseStringUTFChars(cacheDir, utf);
        }
    }

    bool changedWorld = false;
    {
        std::lock_guard<std::mutex> ql(g_lodQueueMutex);
        if (g_lodCacheDir != dirStr)
        {
            g_lodCacheDir = std::move(dirStr);
            changedWorld = true;
        }
    }
    if (changedWorld)
    {
        clearOrionLodState();
    }
}

extern "C" JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_updateOrionLodCamera(
    JNIEnv*, jclass,
    jdouble camX, jdouble camY, jdouble camZ, jint vanillaRenderDistanceChunks)
{
    g_lodCamX.store(camX);
    g_lodCamY.store(camY);
    g_lodCamZ.store(camZ);
    g_lodVanillaRd.store(vanillaRenderDistanceChunks);
}

extern "C" JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_setOrionLodQuality(
    JNIEnv*, jclass, jint quality)
{
    g_lodQuality.store(std::clamp(static_cast<int32_t>(quality), 0, 4));
}

extern "C" JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_submitOrionLodColumnQuads(
    JNIEnv* env, jclass,
    jint lodLevel, jint colX, jint colZ,
    jintArray sliceTys, jintArray opaqueCounts, jintArray waterCounts,
    jbyteArray quadBytes)
{
    if (!g_lodEnabled.load() || lodLevel < 0 || lodLevel >= static_cast<jint>(ORION_LOD_MAX_LEVELS) ||
        sliceTys == nullptr || opaqueCounts == nullptr || waterCounts == nullptr || quadBytes == nullptr)
    {
        return;
    }

    const jsize sliceLen = env->GetArrayLength(sliceTys);
    if (sliceLen < 0 || env->GetArrayLength(opaqueCounts) != sliceLen ||
        env->GetArrayLength(waterCounts) != sliceLen)
    {
        return;
    }

    const jsize byteLen = env->GetArrayLength(quadBytes);
    if (byteLen < 0 || (byteLen % static_cast<jsize>(ORION_LOD_QUAD_BYTES)) != 0)
    {
        return;
    }

    std::vector<int32_t> tys(static_cast<size_t>(sliceLen));
    std::vector<int32_t> opa(static_cast<size_t>(sliceLen));
    std::vector<int32_t> wat(static_cast<size_t>(sliceLen));
    if (sliceLen > 0)
    {
        env->GetIntArrayRegion(sliceTys, 0, sliceLen, reinterpret_cast<jint*>(tys.data()));
        env->GetIntArrayRegion(opaqueCounts, 0, sliceLen, reinterpret_cast<jint*>(opa.data()));
        env->GetIntArrayRegion(waterCounts, 0, sliceLen, reinterpret_cast<jint*>(wat.data()));
    }

    uint64_t expectedQuads = 0u;
    std::vector<PendingSliceMeta> slices;
    slices.reserve(static_cast<size_t>(sliceLen));
    for (jsize i = 0; i < sliceLen; ++i)
    {
        const uint32_t oq = static_cast<uint32_t>(std::max(0, opa[static_cast<size_t>(i)]));
        const uint32_t wq = static_cast<uint32_t>(std::max(0, wat[static_cast<size_t>(i)]));
        expectedQuads += static_cast<uint64_t>(oq) + wq;
        slices.push_back({tys[static_cast<size_t>(i)], oq, wq});
    }
    if (expectedQuads * ORION_LOD_QUAD_BYTES != static_cast<uint64_t>(byteLen))
    {
        return;
    }

    PendingColumnUpload col{};
    col.key = {lodLevel, colX, colZ};
    col.epoch = g_lodEpoch.load();
    col.slices = std::move(slices);
    col.quadBytes.resize(static_cast<size_t>(byteLen));
    if (byteLen > 0)
    {
        env->GetByteArrayRegion(quadBytes, 0, byteLen, reinterpret_cast<jbyte*>(col.quadBytes.data()));
    }

    std::lock_guard<std::mutex> ql(g_lodQueueMutex);
    if (g_pendingQuadColumns.size() < 16384u || g_pendingQuadColumns.find(col.key) != g_pendingQuadColumns.end())
    {
        g_pendingQuadColumns[col.key] = std::move(col);
        g_pendingQuadCount.store(static_cast<int32_t>(g_pendingQuadColumns.size()), std::memory_order_relaxed);
    }
    else if (g_evictedColKeys.size() < 32768u)
    {
        g_evictedColKeys.push_back(packOrionLodColKey(lodLevel, colX, colZ));
    }
}

extern "C" JNIEXPORT jint JNICALL Java_com_example_vulkan_NativeVulkan_getOrionLodPendingCount(
    JNIEnv*, jclass)
{
    return static_cast<jint>(g_pendingQuadCount.load(std::memory_order_relaxed));
}

extern "C" JNIEXPORT jlongArray JNICALL Java_com_example_vulkan_NativeVulkan_drainEvictedOrionLodKeys(
    JNIEnv* env, jclass)
{
    std::vector<int64_t> drained;
    {
        std::lock_guard<std::mutex> ql(g_lodQueueMutex);
        if (g_evictedColKeys.empty())
        {
            return nullptr;
        }
        drained.swap(g_evictedColKeys);
    }
    const jsize count = static_cast<jsize>(drained.size());
    jlongArray arr = env->NewLongArray(count);
    if (arr != nullptr && count > 0)
    {
        env->SetLongArrayRegion(arr, 0, count, reinterpret_cast<const jlong*>(drained.data()));
    }
    return arr;
}

extern "C" JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_updateOrionLodChunkMask(
    JNIEnv*, jclass, jint, jint, jbyteArray)
{
    // 掩码已由 recordOrionLodPass 直接从当帧 g_sectionBLAS 生成，保留空 JNI 签名保持二进制兼容
}

// 兼容保留旧 JNI 签名（空实现）
extern "C" JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_submitOrionLodRealChunk(
    JNIEnv*, jclass, jint, jint, jbyteArray)
{
}

extern "C" JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_submitOrionLodTile(
    JNIEnv*, jclass, jint, jint, jint, jbyteArray, jboolean)
{
}

extern "C" JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_setOrionLodNeuralMode(
    JNIEnv*, jclass, jint mode)
{
    g_lodNeuralMode.store(std::clamp(static_cast<int32_t>(mode), 0, 3));
}

extern "C" JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_clearOrionLod(
    JNIEnv*, jclass)
{
    clearOrionLodState();
}
