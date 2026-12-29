// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Orion backend — Built-in Far-Field LOD Engine (NativeLod Phase 1)
// 统一 5 级硬件光栅架构：8-Byte/Quad SSBO Vertex Pulling、5
// 分区无驱逐地平线池、 Per-Chunk 128x128 占用掩码精准裁剪、真实资源包图集平铺与
// Mip4 平滑退化。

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

namespace {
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
    static_cast<VkDeviceSize>(ORION_LOD_TOTAL_QUADS) *
    ORION_LOD_QUAD_BYTES; // 224 MB

constexpr uint32_t ORION_LOD_STAGING_FRAMES = 4u;
constexpr VkDeviceSize ORION_LOD_FRAME_UPLOAD_CAP =
    4096ull * 1024ull; // 4.0 MB / frame
constexpr uint32_t ORION_LOD_MAX_COLUMNS_PER_FRAME = 192u;
constexpr uint64_t ORION_LOD_RETIRE_FRAMES = 6u;
constexpr uint32_t ORION_LOD_MAX_DRAW_SLICES = 32768u;

constexpr uint32_t ORION_LOD_MASK_DIM = 128u;
constexpr uint32_t ORION_LOD_MASK_BYTES =
    ORION_LOD_MASK_DIM * ORION_LOD_MASK_DIM; // 16 KB

constexpr int32_t kXzStep[ORION_LOD_MAX_LEVELS] = {1, 2, 4, 8, 16};
constexpr int32_t kYStep[ORION_LOD_MAX_LEVELS] = {1, 1, 1, 1, 1};

struct OrionLodSliceMeta {
  float tileOriginX;
  float tileOriginY;
  float tileOriginZ;
  float xzStep;
  float yStep;
  float lodLevel;
  uint32_t firstQuad;
  uint32_t pad0;
};
static_assert(sizeof(OrionLodSliceMeta) == 32u,
              "OrionLodSliceMeta must be 32 bytes");

struct OrionLodPushConstants {
  float jitterNdcX;
  float jitterNdcY;
  uint32_t hasAtlas;
  uint32_t pad0;
  int32_t maskCenterCx;
  int32_t maskCenterCz;
  uint32_t pad1;
  uint32_t pad2;
};
static_assert(sizeof(OrionLodPushConstants) == 32u,
              "OrionLodPushConstants must be 32 bytes");

struct ColumnKey {
  int32_t lod;
  int32_t cx;
  int32_t cz;

  bool operator==(const ColumnKey &o) const noexcept {
    return lod == o.lod && cx == o.cx && cz == o.cz;
  }
};

using RankedColumn = std::pair<double, ColumnKey>;

static void rankUploadColumns(std::vector<RankedColumn> &ranked,
                              bool hasOversizedColumn) {
  const auto before = [](const auto &a, const auto &b) {
    if (a.second.lod != b.second.lod)
      return a.second.lod > b.second.lod;
    return a.first < b.first;
  };
  constexpr size_t limit = ORION_LOD_MAX_COLUMNS_PER_FRAME;
  // An oversized entry is discarded without consuming a slot. In that case
  // the upload loop may need more than 'limit' entries from the sorted list.
  if (!hasOversizedColumn && ranked.size() >= 4u * limit) {
    // Keep the input intact for the original std::sort tie ordering. The
    // extra entry detects a tie straddling the last selectable position.
    std::array<RankedColumn, limit + 1u> prefix;
    std::partial_sort_copy(ranked.begin(), ranked.end(), prefix.begin(),
                           prefix.end(), before);
    bool unique = true;
    for (size_t i = 0; i < limit; ++i) {
      if (!before(prefix[i], prefix[i + 1u])) {
        unique = false;
        break;
      }
    }
    if (unique) {
      ranked.resize(limit);
      std::copy_n(prefix.begin(), limit, ranked.begin());
      return;
    }
  }
  std::sort(ranked.begin(), ranked.end(), before);
}

struct ColumnKeyHash {
  size_t operator()(const ColumnKey &k) const noexcept {
    uint64_t h = static_cast<uint64_t>(static_cast<uint32_t>(k.lod)) *
                 0x9e3779b97f4a7c15ull;
    h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.cx)) *
         0xbf58476d1ce4e5b9ull;
    h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.cz)) *
         0x94d049bb133111ebull;
    return static_cast<size_t>(h ^ (h >> 30u));
  }
};

// 2026-12-13 R5-1: 六朝向分桶背面剔除 + 紧包围盒裁剪（纯 C++ 零冷编，100% 位等价）。
constexpr bool kOrionLodFaceBucketCullOpt = true;
// 2026-12-13 R6-2: GPU Hi-Z 遮挡剔除（纯 Compute，零 RT 冷编）。
constexpr bool kOrionLodHiZCullOpt = true;

struct OrionLodSliceCullMeta {
  float minX;
  float minY;
  float minZ;
  float xzStep;
  float maxX;
  float maxY;
  float maxZ;
  float canCull;
};
static_assert(sizeof(OrionLodSliceCullMeta) == 32u,
              "OrionLodSliceCullMeta must be 32 bytes");

struct OrionLodHiZStats {
  uint32_t culledCmds;
  uint32_t culledQuads;
  uint32_t testedCmds;
  uint32_t pad0;
};
static_assert(sizeof(OrionLodHiZStats) == 16u,
              "OrionLodHiZStats must be 16 bytes");
constexpr uint32_t kLodBucketToFace[6] = {0u, 4u, 2u, 1u, 5u, 3u};
constexpr uint32_t kLodFaceToBucket[6] = {0u, 3u, 2u, 5u, 1u, 4u};

struct SliceFaceBuckets {
  uint32_t count[6]{};
  uint8_t minBound[3]{32u, 32u, 32u};
  uint8_t maxBound[3]{0u, 0u, 0u};
  uint8_t dirPlane[6]{32u, 0u, 32u, 0u, 32u, 0u};
};

static void sortAndAnalyzeLodSliceQuads(uint8_t *quadData, uint32_t quadCount,
                                        SliceFaceBuckets &out,
                                        std::vector<uint8_t> &scratch) {
  out = SliceFaceBuckets{};
  if (quadData == nullptr || quadCount == 0u) {
    return;
  }
  for (uint32_t i = 0u; i < quadCount; ++i) {
    uint32_t w0 = 0u;
    std::memcpy(&w0, quadData + static_cast<size_t>(i) * 8u, sizeof(uint32_t));
    const uint8_t lx = static_cast<uint8_t>(w0 & 31u);
    const uint8_t ly = static_cast<uint8_t>((w0 >> 5u) & 31u);
    const uint8_t lz = static_cast<uint8_t>((w0 >> 10u) & 31u);
    const uint8_t gw = static_cast<uint8_t>(((w0 >> 15u) & 31u) + 1u);
    const uint8_t gh = static_cast<uint8_t>(((w0 >> 20u) & 31u) + 1u);
    const uint32_t faceDir = std::min((w0 >> 25u) & 7u, 5u);
    ++out.count[kLodFaceToBucket[faceDir]];

    uint8_t x0 = lx, x1 = lx, y0 = ly, y1 = ly, z0 = lz, z1 = lz;
    switch (faceDir) {
      case 0u: { // +X
        x0 = static_cast<uint8_t>(lx + 1u);
        x1 = x0;
        y1 = static_cast<uint8_t>(ly + gh);
        z1 = static_cast<uint8_t>(lz + gw);
        out.dirPlane[0] = std::min(out.dirPlane[0], x0);
        break;
      }
      case 1u: { // -X
        x1 = x0;
        y1 = static_cast<uint8_t>(ly + gh);
        z1 = static_cast<uint8_t>(lz + gw);
        out.dirPlane[1] = std::max(out.dirPlane[1], x0);
        break;
      }
      case 2u: { // +Y
        x1 = static_cast<uint8_t>(lx + gw);
        y0 = static_cast<uint8_t>(ly + 1u);
        y1 = y0;
        z1 = static_cast<uint8_t>(lz + gh);
        out.dirPlane[2] = std::min(out.dirPlane[2], y0);
        break;
      }
      case 3u: { // -Y
        x1 = static_cast<uint8_t>(lx + gw);
        y1 = y0;
        z1 = static_cast<uint8_t>(lz + gh);
        out.dirPlane[3] = std::max(out.dirPlane[3], y0);
        break;
      }
      case 4u: { // +Z
        x1 = static_cast<uint8_t>(lx + gw);
        y1 = static_cast<uint8_t>(ly + gh);
        z0 = static_cast<uint8_t>(lz + 1u);
        z1 = z0;
        out.dirPlane[4] = std::min(out.dirPlane[4], z0);
        break;
      }
      default: { // -Z
        x1 = static_cast<uint8_t>(lx + gw);
        y1 = static_cast<uint8_t>(ly + gh);
        z1 = z0;
        out.dirPlane[5] = std::max(out.dirPlane[5], z0);
        break;
      }
    }
    out.minBound[0] = std::min(out.minBound[0], x0);
    out.minBound[1] = std::min(out.minBound[1], y0);
    out.minBound[2] = std::min(out.minBound[2], z0);
    out.maxBound[0] = std::max(out.maxBound[0], x1);
    out.maxBound[1] = std::max(out.maxBound[1], y1);
    out.maxBound[2] = std::max(out.maxBound[2], z1);
  }

  uint32_t writeOff[6]{};
  uint32_t running = 0u;
  for (uint32_t b = 0u; b < 6u; ++b) {
    writeOff[b] = running;
    running += out.count[b];
  }
  const size_t totalBytes = static_cast<size_t>(quadCount) * 8u;
  if (scratch.size() < totalBytes) {
    scratch.resize(totalBytes);
  }
  for (uint32_t i = 0u; i < quadCount; ++i) {
    const uint8_t *src = quadData + static_cast<size_t>(i) * 8u;
    uint32_t w0 = 0u;
    std::memcpy(&w0, src, sizeof(uint32_t));
    const uint32_t faceDir = std::min((w0 >> 25u) & 7u, 5u);
    const uint32_t dstIdx = writeOff[kLodFaceToBucket[faceDir]]++;
    std::memcpy(scratch.data() + static_cast<size_t>(dstIdx) * 8u, src, 8u);
  }
  std::memcpy(quadData, scratch.data(), totalBytes);
}

struct PendingSliceMeta {
  int32_t ty = 0;
  uint32_t opaqueQuads = 0u;
  uint32_t waterQuads = 0u;
  SliceFaceBuckets opaqueBuckets{};
  SliceFaceBuckets waterBuckets{};
};

struct PendingColumnUpload {
  ColumnKey key{};
  uint64_t epoch = 0u;
  std::vector<PendingSliceMeta> slices;
  std::vector<uint8_t> quadBytes;
};

struct QuadRange {
  uint32_t offset = 0u;
  uint32_t count = 0u;
};

struct RetiredQuadRange {
  uint64_t retireAfterFrame = 0u;
  int32_t lod = 0;
  uint32_t offset = 0u;
  uint32_t count = 0u;
};

struct GpuSliceResident {
  int32_t ty = 0;
  uint32_t quadOffset = 0u;
  uint32_t totalQuads = 0u;
  uint32_t opaqueQuads = 0u;
  uint32_t waterQuads = 0u;
  SliceFaceBuckets opaqueBuckets{};
  SliceFaceBuckets waterBuckets{};
};

struct GpuColumnResident {
  ColumnKey key{};
  uint64_t lastUsedFrame = 0u;
  std::vector<GpuSliceResident> slices;
};

struct LevelAllocator {
  uint32_t baseOffset = 0u;
  uint32_t totalQuads = 0u;
  uint32_t freeQuads = 0u;
  std::vector<QuadRange> freeRanges;

  void init(uint32_t base, uint32_t total) {
    baseOffset = base;
    totalQuads = total;
    freeQuads = total;
    freeRanges.clear();
    if (total > 0u) {
      freeRanges.push_back({base, total});
    }
  }

  bool allocate(uint32_t count, uint32_t &outOffset) {
    if (count == 0u) {
      outOffset = baseOffset;
      return true;
    }
    if (freeQuads < count) {
      return false;
    }
    for (size_t i = 0u; i < freeRanges.size(); ++i) {
      if (freeRanges[i].count >= count) {
        outOffset = freeRanges[i].offset;
        if (freeRanges[i].count == count) {
          freeRanges.erase(freeRanges.begin() + static_cast<ptrdiff_t>(i));
        } else {
          freeRanges[i].offset += count;
          freeRanges[i].count -= count;
        }
        freeQuads -= count;
        return true;
      }
    }
    return false;
  }

  void freeRange(uint32_t offset, uint32_t count) {
    if (count == 0u) {
      return;
    }
    freeQuads += count;
    auto it = std::lower_bound(
        freeRanges.begin(), freeRanges.end(), offset,
        [](const QuadRange &r, uint32_t off) { return r.offset < off; });
    it = freeRanges.insert(it, {offset, count});
    if (it != freeRanges.begin()) {
      auto prev = std::prev(it);
      if (prev->offset + prev->count == it->offset) {
        prev->count += it->count;
        freeRanges.erase(it);
        it = prev;
      }
    }
    auto next = std::next(it);
    if (next != freeRanges.end() && it->offset + it->count == next->offset) {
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
static std::unordered_map<ColumnKey, PendingColumnUpload, ColumnKeyHash>
    g_pendingQuadColumns;
static std::atomic<int32_t> g_pendingQuadCount{0};
static std::vector<int64_t> g_evictedColKeys;
static std::string g_lodCacheDir;

static int64_t packOrionLodColKey(int32_t lod, int32_t cx, int32_t cz) {
  const uint64_t xBits =
      (static_cast<uint64_t>(static_cast<int64_t>(cx)) & 0xFFFFFFFull) << 28u;
  const uint64_t zBits =
      (static_cast<uint64_t>(static_cast<int64_t>(cz)) & 0xFFFFFFFull);
  return static_cast<int64_t>((static_cast<uint64_t>(lod & 0xF) << 56u) |
                              xBits | zBits);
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
static void *g_orionLodMaskStagingMapped[ORION_LOD_STAGING_FRAMES]{};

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
static uint64_t g_orionLodBoundAtlasGeneration = 0u;

static VkBuffer g_orionLodQuadBuffer = VK_NULL_HANDLE;
static VkDeviceMemory g_orionLodQuadMemory = VK_NULL_HANDLE;
static VkBuffer g_orionLodIndexBuffer = VK_NULL_HANDLE;
static VkDeviceMemory g_orionLodIndexMemory = VK_NULL_HANDLE;

// 2026-12-13 R4-3: 每个 quad 4 个顶点槽位（0,1,2,0,2,3），shader 用 vIdx >> 2u / vIdx & 3u 零除法解码。
// Shadow shader uses non-indexed vkCmdDrawIndirect and keeps its own corner decoder.
constexpr uint32_t kLodIndexQuads = 16380u;
static_assert(kLodIndexQuads * 4u <= 65535u);

static void createLodQuadIndices() {
  constexpr uint16_t ids[] = {0, 1, 2, 0, 2, 3};
  std::vector<uint16_t> indices(kLodIndexQuads * 6u);
  for (uint32_t q = 0u; q < kLodIndexQuads; ++q) {
    const uint32_t vBase = q * 4u;
    const uint32_t iBase = q * 6u;
    for (uint32_t i = 0u; i < 6u; ++i)
      indices[iBase + i] = static_cast<uint16_t>(vBase + ids[i]);
  }
  uploadDeviceLocalBufferOnce(indices.data(), indices.size() * sizeof(uint16_t),
                              VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                              g_orionLodIndexBuffer, g_orionLodIndexMemory);
  RTLog("[ORION-LOD] terrain indices ready: uint16, 16380 quads per draw");
}

// Commands follow the slice metadata in the same coherent frame slot.
// Allow a partial batch per slice plus every full batch in the quad pool.
static std::atomic<bool> g_lodMultiDrawRequested{false};
static uint32_t g_lodMultiDrawLimit = 0u;
constexpr VkDeviceSize kLodMetaBytes =
    VkDeviceSize(ORION_LOD_MAX_DRAW_SLICES) * sizeof(OrionLodSliceMeta);
constexpr uint32_t kLodCommandCapacity =
    ORION_LOD_MAX_DRAW_SLICES * 3u + ORION_LOD_TOTAL_QUADS / kLodIndexQuads;
constexpr VkDeviceSize kLodCommandBytes =
    VkDeviceSize(kLodCommandCapacity) * sizeof(VkDrawIndexedIndirectCommand);
static_assert(kLodMetaBytes % 4u == 0u);
static_assert(kLodMetaBytes % 256u == 0u,
              "kLodMetaBytes must satisfy minStorageBufferOffsetAlignment");

constexpr uint32_t ORION_LOD_HIZ_MAX_MIPS = 12u;
static VkImage g_orionLodHiZImage = VK_NULL_HANDLE;
static VkDeviceMemory g_orionLodHiZMemory = VK_NULL_HANDLE;
static VkImageView g_orionLodHiZFullView = VK_NULL_HANDLE;
static VkImageView g_orionLodHiZMipViews[ORION_LOD_HIZ_MAX_MIPS]{};
static uint32_t g_orionLodHiZWidth = 0u;
static uint32_t g_orionLodHiZHeight = 0u;
static uint32_t g_orionLodHiZMipLevels = 0u;
static VkSampler g_orionLodHiZSampler = VK_NULL_HANDLE;

static VkDescriptorSetLayout g_orionLodHiZBuildSetLayout = VK_NULL_HANDLE;
static VkDescriptorPool g_orionLodHiZBuildPool = VK_NULL_HANDLE;
static VkDescriptorSet g_orionLodHiZBuildSets[ORION_LOD_HIZ_MAX_MIPS]{};
static VkPipelineLayout g_orionLodHiZBuildPipeLayout = VK_NULL_HANDLE;
static VkPipeline g_orionLodHiZBuildPipeline = VK_NULL_HANDLE;

static VkDescriptorSetLayout g_orionLodHiZCullSetLayout = VK_NULL_HANDLE;
static VkDescriptorPool g_orionLodHiZCullPool = VK_NULL_HANDLE;
static VkDescriptorSet g_orionLodHiZCullSets[ORION_LOD_STAGING_FRAMES]{};
static VkPipelineLayout g_orionLodHiZCullPipeLayout = VK_NULL_HANDLE;
static VkPipeline g_orionLodHiZCullPipeline = VK_NULL_HANDLE;

static VkBuffer g_orionLodHiZMetaBuffer[ORION_LOD_STAGING_FRAMES]{};
static VkDeviceMemory g_orionLodHiZMetaMemory[ORION_LOD_STAGING_FRAMES]{};
static void *g_orionLodHiZMetaMapped[ORION_LOD_STAGING_FRAMES]{};
static VkBuffer g_orionLodHiZStatsBuffer[ORION_LOD_STAGING_FRAMES]{};
static VkDeviceMemory g_orionLodHiZStatsMemory[ORION_LOD_STAGING_FRAMES]{};
static void *g_orionLodHiZStatsMapped[ORION_LOD_STAGING_FRAMES]{};

static VkImageView g_orionLodHiZBoundDepthView = VK_NULL_HANDLE;
static VkImageView g_orionLodHiZBoundPyramidView = VK_NULL_HANDLE;
static VkBuffer g_orionLodHiZBoundCamBuffer = VK_NULL_HANDLE;
static VkBuffer g_orionLodHiZBoundSliceBuf = VK_NULL_HANDLE;
static bool g_orionLodHiZPipelinesFailed = false;
static uint32_t g_orionLodHiZLastCulledCmds = 0u;
static uint32_t g_orionLodHiZLastCulledQuads = 0u;

static void destroyOrionLodHiZPyramid() {
  if (g_device != VK_NULL_HANDLE) {
    for (uint32_t m = 0u; m < ORION_LOD_HIZ_MAX_MIPS; ++m) {
      if (g_orionLodHiZMipViews[m] != VK_NULL_HANDLE) {
        vkDestroyImageView(g_device, g_orionLodHiZMipViews[m], nullptr);
        g_orionLodHiZMipViews[m] = VK_NULL_HANDLE;
      }
    }
    if (g_orionLodHiZFullView != VK_NULL_HANDLE) {
      vkDestroyImageView(g_device, g_orionLodHiZFullView, nullptr);
      g_orionLodHiZFullView = VK_NULL_HANDLE;
    }
    if (g_orionLodHiZImage != VK_NULL_HANDLE) {
      vkDestroyImage(g_device, g_orionLodHiZImage, nullptr);
      g_orionLodHiZImage = VK_NULL_HANDLE;
    }
    if (g_orionLodHiZMemory != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, g_orionLodHiZMemory, nullptr);
      g_orionLodHiZMemory = VK_NULL_HANDLE;
    }
  }
  g_orionLodHiZWidth = 0u;
  g_orionLodHiZHeight = 0u;
  g_orionLodHiZMipLevels = 0u;
  g_orionLodHiZBoundDepthView = VK_NULL_HANDLE;
  g_orionLodHiZBoundPyramidView = VK_NULL_HANDLE;
  g_orionLodHiZBoundCamBuffer = VK_NULL_HANDLE;
  g_orionLodHiZBoundSliceBuf = VK_NULL_HANDLE;
}

static void destroyOrionLodHiZResources() {
  destroyOrionLodHiZPyramid();
  if (g_device != VK_NULL_HANDLE) {
    for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
      if (g_orionLodHiZMetaMapped[i] != nullptr) {
        vkUnmapMemory(g_device, g_orionLodHiZMetaMemory[i]);
        g_orionLodHiZMetaMapped[i] = nullptr;
      }
      if (g_orionLodHiZMetaBuffer[i] != VK_NULL_HANDLE) {
        vkDestroyBuffer(g_device, g_orionLodHiZMetaBuffer[i], nullptr);
        g_orionLodHiZMetaBuffer[i] = VK_NULL_HANDLE;
      }
      if (g_orionLodHiZMetaMemory[i] != VK_NULL_HANDLE) {
        vkFreeMemory(g_device, g_orionLodHiZMetaMemory[i], nullptr);
        g_orionLodHiZMetaMemory[i] = VK_NULL_HANDLE;
      }
      if (g_orionLodHiZStatsMapped[i] != nullptr) {
        vkUnmapMemory(g_device, g_orionLodHiZStatsMemory[i]);
        g_orionLodHiZStatsMapped[i] = nullptr;
      }
      if (g_orionLodHiZStatsBuffer[i] != VK_NULL_HANDLE) {
        vkDestroyBuffer(g_device, g_orionLodHiZStatsBuffer[i], nullptr);
        g_orionLodHiZStatsBuffer[i] = VK_NULL_HANDLE;
      }
      if (g_orionLodHiZStatsMemory[i] != VK_NULL_HANDLE) {
        vkFreeMemory(g_device, g_orionLodHiZStatsMemory[i], nullptr);
        g_orionLodHiZStatsMemory[i] = VK_NULL_HANDLE;
      }
    }
    if (g_orionLodHiZBuildPipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(g_device, g_orionLodHiZBuildPipeline, nullptr);
      g_orionLodHiZBuildPipeline = VK_NULL_HANDLE;
    }
    if (g_orionLodHiZBuildPipeLayout != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(g_device, g_orionLodHiZBuildPipeLayout, nullptr);
      g_orionLodHiZBuildPipeLayout = VK_NULL_HANDLE;
    }
    if (g_orionLodHiZBuildPool != VK_NULL_HANDLE) {
      vkDestroyDescriptorPool(g_device, g_orionLodHiZBuildPool, nullptr);
      g_orionLodHiZBuildPool = VK_NULL_HANDLE;
    }
    if (g_orionLodHiZBuildSetLayout != VK_NULL_HANDLE) {
      vkDestroyDescriptorSetLayout(g_device, g_orionLodHiZBuildSetLayout,
                                   nullptr);
      g_orionLodHiZBuildSetLayout = VK_NULL_HANDLE;
    }
    if (g_orionLodHiZCullPipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(g_device, g_orionLodHiZCullPipeline, nullptr);
      g_orionLodHiZCullPipeline = VK_NULL_HANDLE;
    }
    if (g_orionLodHiZCullPipeLayout != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(g_device, g_orionLodHiZCullPipeLayout, nullptr);
      g_orionLodHiZCullPipeLayout = VK_NULL_HANDLE;
    }
    if (g_orionLodHiZCullPool != VK_NULL_HANDLE) {
      vkDestroyDescriptorPool(g_device, g_orionLodHiZCullPool, nullptr);
      g_orionLodHiZCullPool = VK_NULL_HANDLE;
    }
    if (g_orionLodHiZCullSetLayout != VK_NULL_HANDLE) {
      vkDestroyDescriptorSetLayout(g_device, g_orionLodHiZCullSetLayout,
                                   nullptr);
      g_orionLodHiZCullSetLayout = VK_NULL_HANDLE;
    }
    if (g_orionLodHiZSampler != VK_NULL_HANDLE) {
      vkDestroySampler(g_device, g_orionLodHiZSampler, nullptr);
      g_orionLodHiZSampler = VK_NULL_HANDLE;
    }
  }
  g_orionLodHiZPipelinesFailed = false;
  g_orionLodHiZLastCulledCmds = 0u;
  g_orionLodHiZLastCulledQuads = 0u;
}

static bool ensureOrionLodHiZPipelines() {
  if (g_orionLodHiZPipelinesFailed) {
    return false;
  }
  if (g_orionLodHiZBuildPipeline != VK_NULL_HANDLE &&
      g_orionLodHiZCullPipeline != VK_NULL_HANDLE) {
    return true;
  }
  if (g_device == VK_NULL_HANDLE) {
    return false;
  }

  if (g_orionLodHiZSampler == VK_NULL_HANDLE) {
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = VK_FILTER_NEAREST;
    si.minFilter = VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.minLod = 0.0f;
    si.maxLod = static_cast<float>(ORION_LOD_HIZ_MAX_MIPS);
    check(vkCreateSampler(g_device, &si, nullptr, &g_orionLodHiZSampler),
          "orion lod hiz sampler failed");
  }

  if (g_orionLodHiZBuildSetLayout == VK_NULL_HANDLE) {
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0] = {0u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[1] = {1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo ci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    ci.bindingCount = 2u;
    ci.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(g_device, &ci, nullptr,
                                      &g_orionLodHiZBuildSetLayout),
          "orion lod hiz build set layout failed");
  }

  if (g_orionLodHiZBuildPool == VK_NULL_HANDLE) {
    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                  ORION_LOD_HIZ_MAX_MIPS * 2u};
    VkDescriptorPoolCreateInfo pi{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = ORION_LOD_HIZ_MAX_MIPS;
    pi.poolSizeCount = 1u;
    pi.pPoolSizes = &poolSize;
    check(vkCreateDescriptorPool(g_device, &pi, nullptr,
                                 &g_orionLodHiZBuildPool),
          "orion lod hiz build pool failed");
    VkDescriptorSetLayout layouts[ORION_LOD_HIZ_MAX_MIPS]{};
    for (uint32_t m = 0u; m < ORION_LOD_HIZ_MAX_MIPS; ++m) {
      layouts[m] = g_orionLodHiZBuildSetLayout;
    }
    VkDescriptorSetAllocateInfo ai{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g_orionLodHiZBuildPool;
    ai.descriptorSetCount = ORION_LOD_HIZ_MAX_MIPS;
    ai.pSetLayouts = layouts;
    check(vkAllocateDescriptorSets(g_device, &ai, g_orionLodHiZBuildSets),
          "orion lod hiz build sets alloc failed");
  }

  if (g_orionLodHiZBuildPipeLayout == VK_NULL_HANDLE) {
    VkPushConstantRange pcRange{VK_SHADER_STAGE_COMPUTE_BIT, 0u, 16u};
    VkPipelineLayoutCreateInfo pli{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1u;
    pli.pSetLayouts = &g_orionLodHiZBuildSetLayout;
    pli.pushConstantRangeCount = 1u;
    pli.pPushConstantRanges = &pcRange;
    check(vkCreatePipelineLayout(g_device, &pli, nullptr,
                                 &g_orionLodHiZBuildPipeLayout),
          "orion lod hiz build pipe layout failed");
  }

  if (g_orionLodHiZCullSetLayout == VK_NULL_HANDLE) {
    VkDescriptorSetLayoutBinding bindings[5]{};
    bindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[1] = {1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[2] = {2u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[3] = {3u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[4] = {4u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo ci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    ci.bindingCount = 5u;
    ci.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(g_device, &ci, nullptr,
                                      &g_orionLodHiZCullSetLayout),
          "orion lod hiz cull set layout failed");
  }

  if (g_orionLodHiZCullPool == VK_NULL_HANDLE) {
    VkDescriptorPoolSize poolSizes[3]{
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, ORION_LOD_STAGING_FRAMES},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, ORION_LOD_STAGING_FRAMES * 3u},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, ORION_LOD_STAGING_FRAMES}};
    VkDescriptorPoolCreateInfo pi{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = ORION_LOD_STAGING_FRAMES;
    pi.poolSizeCount = 3u;
    pi.pPoolSizes = poolSizes;
    check(
        vkCreateDescriptorPool(g_device, &pi, nullptr, &g_orionLodHiZCullPool),
        "orion lod hiz cull pool failed");
    VkDescriptorSetLayout layouts[ORION_LOD_STAGING_FRAMES]{};
    for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
      layouts[i] = g_orionLodHiZCullSetLayout;
    }
    VkDescriptorSetAllocateInfo ai{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g_orionLodHiZCullPool;
    ai.descriptorSetCount = ORION_LOD_STAGING_FRAMES;
    ai.pSetLayouts = layouts;
    check(vkAllocateDescriptorSets(g_device, &ai, g_orionLodHiZCullSets),
          "orion lod hiz cull sets alloc failed");
  }

  if (g_orionLodHiZCullPipeLayout == VK_NULL_HANDLE) {
    VkPushConstantRange pcRange{VK_SHADER_STAGE_COMPUTE_BIT, 0u, 32u};
    VkPipelineLayoutCreateInfo pli{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1u;
    pli.pSetLayouts = &g_orionLodHiZCullSetLayout;
    pli.pushConstantRangeCount = 1u;
    pli.pPushConstantRanges = &pcRange;
    check(vkCreatePipelineLayout(g_device, &pli, nullptr,
                                 &g_orionLodHiZCullPipeLayout),
          "orion lod hiz cull pipe layout failed");
  }

  const VkDeviceSize metaBytes =
      VkDeviceSize(ORION_LOD_MAX_DRAW_SLICES) * sizeof(OrionLodSliceCullMeta);
  const VkDeviceSize statsBytes = sizeof(OrionLodHiZStats);
  for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
    if (g_orionLodHiZMetaBuffer[i] == VK_NULL_HANDLE) {
      createBuffer(g_device, g_physicalDevice, metaBytes,
                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                   g_orionLodHiZMetaBuffer[i], g_orionLodHiZMetaMemory[i],
                   true);
      check(vkMapMemory(g_device, g_orionLodHiZMetaMemory[i], 0u, metaBytes, 0u,
                        &g_orionLodHiZMetaMapped[i]),
            "orion lod hiz meta map failed");
    }
    if (g_orionLodHiZStatsBuffer[i] == VK_NULL_HANDLE) {
      createBuffer(g_device, g_physicalDevice, statsBytes,
                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                   g_orionLodHiZStatsBuffer[i], g_orionLodHiZStatsMemory[i],
                   true);
      check(vkMapMemory(g_device, g_orionLodHiZStatsMemory[i], 0u, statsBytes,
                        0u, &g_orionLodHiZStatsMapped[i]),
            "orion lod hiz stats map failed");
      std::memset(g_orionLodHiZStatsMapped[i], 0, statsBytes);
    }
  }

  auto makeCompPipe = [](const char *path, VkPipelineLayout layout,
                         VkPipeline &outPipe) -> bool {
    if (outPipe != VK_NULL_HANDLE) {
      return true;
    }
    const std::vector<uint8_t> spv = loadSpv(path);
    if (spv.empty()) {
      RTLog(std::string("[ORION-LOD-HIZ] missing spv: ") + path);
      return false;
    }
    VkShaderModule mod = createShaderModule(g_device, spv);
    VkComputePipelineCreateInfo ci{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = mod;
    ci.stage.pName = "main";
    ci.layout = layout;
    VkResult res = vkCreateComputePipelines(g_device, VK_NULL_HANDLE, 1u, &ci,
                                            nullptr, &outPipe);
    vkDestroyShaderModule(g_device, mod, nullptr);
    if (res != VK_SUCCESS) {
      RTLog(std::string("[ORION-LOD-HIZ] pipeline create failed: ") + path);
      return false;
    }
    return true;
  };

  if (!makeCompPipe("shaders/orion_lod_hiz_build.comp.spv",
                    g_orionLodHiZBuildPipeLayout, g_orionLodHiZBuildPipeline) ||
      !makeCompPipe("shaders/orion_lod_hiz_cull.comp.spv",
                    g_orionLodHiZCullPipeLayout, g_orionLodHiZCullPipeline)) {
    g_orionLodHiZPipelinesFailed = true;
    return false;
  }
  return true;
}

static bool ensureOrionLodHiZPyramid(uint32_t depthW, uint32_t depthH) {
  if (depthW < 2u || depthH < 2u || g_device == VK_NULL_HANDLE) {
    return false;
  }
  const uint32_t w0 = std::max(1u, depthW >> 1u);
  const uint32_t h0 = std::max(1u, depthH >> 1u);
  if (g_orionLodHiZImage != VK_NULL_HANDLE && g_orionLodHiZWidth == w0 &&
      g_orionLodHiZHeight == h0) {
    return true;
  }

  if (g_orionLodHiZImage != VK_NULL_HANDLE) {
    FGDeviceWaitIdle(g_device);
    destroyOrionLodHiZPyramid();
  }

  uint32_t mips = 1u;
  uint32_t mw = w0;
  uint32_t mh = h0;
  while ((mw > 1u || mh > 1u) && mips < ORION_LOD_HIZ_MAX_MIPS) {
    mw = std::max(1u, mw >> 1u);
    mh = std::max(1u, mh >> 1u);
    ++mips;
  }

  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = VK_FORMAT_R32_SFLOAT;
  ci.extent = {w0, h0, 1u};
  ci.mipLevels = mips;
  ci.arrayLayers = 1u;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  check(vkCreateImage(g_device, &ci, nullptr, &g_orionLodHiZImage),
        "orion lod hiz image failed");

  VkMemoryRequirements mr{};
  vkGetImageMemoryRequirements(g_device, g_orionLodHiZImage, &mr);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = mr.size;
  ai.memoryTypeIndex = findMemoryType(g_physicalDevice, mr.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(g_device, &ai, nullptr, &g_orionLodHiZMemory),
        "orion lod hiz memory failed");
  check(vkBindImageMemory(g_device, g_orionLodHiZImage, g_orionLodHiZMemory,
                          0u),
        "orion lod hiz bind failed");

  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = g_orionLodHiZImage;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = VK_FORMAT_R32_SFLOAT;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, mips, 0u, 1u};
  check(vkCreateImageView(g_device, &vi, nullptr, &g_orionLodHiZFullView),
        "orion lod hiz full view failed");

  for (uint32_t m = 0u; m < mips; ++m) {
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, m, 1u, 0u, 1u};
    check(vkCreateImageView(g_device, &vi, nullptr, &g_orionLodHiZMipViews[m]),
          "orion lod hiz mip view failed");
  }

  g_orionLodHiZWidth = w0;
  g_orionLodHiZHeight = h0;
  g_orionLodHiZMipLevels = mips;
  RTLog("[ORION-LOD-HIZ] pyramid ready " + std::to_string(w0) + "x" +
        std::to_string(h0) + " mips=" + std::to_string(mips));
  return true;
}

static VkBuffer g_orionLodStagingBuffer[ORION_LOD_STAGING_FRAMES]{};
static VkDeviceMemory g_orionLodStagingMemory[ORION_LOD_STAGING_FRAMES]{};
static void *g_orionLodStagingMapped[ORION_LOD_STAGING_FRAMES]{};

static VkBuffer g_orionLodSliceTableBuffer[ORION_LOD_STAGING_FRAMES]{};
static VkDeviceMemory g_orionLodSliceTableMemory[ORION_LOD_STAGING_FRAMES]{};
static void *g_orionLodSliceTableMapped[ORION_LOD_STAGING_FRAMES]{};

static VkDescriptorPool g_orionLodBoundRtPool = VK_NULL_HANDLE;
static VkImageView g_orionLodBoundColorView = VK_NULL_HANDLE;
static VkImageView g_orionLodBoundDepthView = VK_NULL_HANDLE;
static VkImageView g_orionLodBoundNormView = VK_NULL_HANDLE;
static bool g_orionLodBoundActive = false;

static LevelAllocator g_levelAllocs[ORION_LOD_MAX_LEVELS]{};
static std::unordered_map<ColumnKey, GpuColumnResident, ColumnKeyHash>
    g_gpuColumns;
static std::deque<RetiredQuadRange> g_retiredQuadRanges;
static uint64_t g_lodRenderFrame = 0u;
static uint64_t g_renderedEpoch = 0u;

constexpr uint32_t ORION_LOD_SHADOW_RES = 2048u;
constexpr float ORION_LOD_SHADOW_HALF_EXTENT = 640.0f;
constexpr float ORION_LOD_SHADOW_Z_HALF = 768.0f;

static VkImage g_orionLodShadowImage = VK_NULL_HANDLE;
static VkDeviceMemory g_orionLodShadowMemory = VK_NULL_HANDLE;
static VkImageView g_orionLodShadowView = VK_NULL_HANDLE;
static VkSampler g_orionLodShadowSampler = VK_NULL_HANDLE;
static VkRenderPass g_orionLodShadowRenderPass = VK_NULL_HANDLE;
static VkFramebuffer g_orionLodShadowFramebuffer = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_orionLodShadowSetLayout = VK_NULL_HANDLE;
static VkDescriptorPool g_orionLodShadowDescPool = VK_NULL_HANDLE;
static VkDescriptorSet g_orionLodShadowDescSet[ORION_LOD_STAGING_FRAMES]{};
static VkPipelineLayout g_orionLodShadowPipelineLayout = VK_NULL_HANDLE;
static VkPipeline g_orionLodShadowPipeline = VK_NULL_HANDLE;
static VkBuffer g_orionLodShadowSliceBuffer[ORION_LOD_STAGING_FRAMES]{};
static VkDeviceMemory g_orionLodShadowSliceMemory[ORION_LOD_STAGING_FRAMES]{};
static void *g_orionLodShadowSliceMapped[ORION_LOD_STAGING_FRAMES]{};
static bool g_orionLodShadowPipelineFailed = false;
static bool g_orionLodShadowHasIndirect = false;
static bool g_orionLodShadowValid = false;
static bool g_orionLodShadowMeshDirty = true;
static uint64_t g_orionLodShadowLastFrame = 0u;
static float g_orionLodShadowLastCamX = 0.0f;
static float g_orionLodShadowLastCamZ = 0.0f;
static float g_orionLodShadowLastSunDir[3] = {0.0f, -1.0f, 0.0f};
static float g_orionLodShadowViewProj[16]{};

constexpr VkDeviceSize kLodShadowCommandBytes =
    VkDeviceSize(ORION_LOD_MAX_DRAW_SLICES) * sizeof(VkDrawIndirectCommand);

static void destroyOrionLodShadowResources() {
  if (g_device != VK_NULL_HANDLE) {
    if (g_orionLodShadowPipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(g_device, g_orionLodShadowPipeline, nullptr);
      g_orionLodShadowPipeline = VK_NULL_HANDLE;
    }
    if (g_orionLodShadowPipelineLayout != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(g_device, g_orionLodShadowPipelineLayout, nullptr);
      g_orionLodShadowPipelineLayout = VK_NULL_HANDLE;
    }
    if (g_orionLodShadowDescPool != VK_NULL_HANDLE) {
      vkDestroyDescriptorPool(g_device, g_orionLodShadowDescPool, nullptr);
      g_orionLodShadowDescPool = VK_NULL_HANDLE;
      for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
        g_orionLodShadowDescSet[i] = VK_NULL_HANDLE;
      }
    }
    if (g_orionLodShadowSetLayout != VK_NULL_HANDLE) {
      vkDestroyDescriptorSetLayout(g_device, g_orionLodShadowSetLayout, nullptr);
      g_orionLodShadowSetLayout = VK_NULL_HANDLE;
    }
    if (g_orionLodShadowFramebuffer != VK_NULL_HANDLE) {
      vkDestroyFramebuffer(g_device, g_orionLodShadowFramebuffer, nullptr);
      g_orionLodShadowFramebuffer = VK_NULL_HANDLE;
    }
    if (g_orionLodShadowRenderPass != VK_NULL_HANDLE) {
      vkDestroyRenderPass(g_device, g_orionLodShadowRenderPass, nullptr);
      g_orionLodShadowRenderPass = VK_NULL_HANDLE;
    }
    if (g_orionLodShadowSampler != VK_NULL_HANDLE) {
      vkDestroySampler(g_device, g_orionLodShadowSampler, nullptr);
      g_orionLodShadowSampler = VK_NULL_HANDLE;
    }
    for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
      if (g_orionLodShadowSliceMapped[i] != nullptr) {
        vkUnmapMemory(g_device, g_orionLodShadowSliceMemory[i]);
        g_orionLodShadowSliceMapped[i] = nullptr;
      }
      if (g_orionLodShadowSliceBuffer[i] != VK_NULL_HANDLE) {
        vkDestroyBuffer(g_device, g_orionLodShadowSliceBuffer[i], nullptr);
        g_orionLodShadowSliceBuffer[i] = VK_NULL_HANDLE;
      }
      if (g_orionLodShadowSliceMemory[i] != VK_NULL_HANDLE) {
        vkFreeMemory(g_device, g_orionLodShadowSliceMemory[i], nullptr);
        g_orionLodShadowSliceMemory[i] = VK_NULL_HANDLE;
      }
    }
    if (g_orionLodShadowView != VK_NULL_HANDLE) {
      vkDestroyImageView(g_device, g_orionLodShadowView, nullptr);
      g_orionLodShadowView = VK_NULL_HANDLE;
    }
    if (g_orionLodShadowImage != VK_NULL_HANDLE) {
      vkDestroyImage(g_device, g_orionLodShadowImage, nullptr);
      g_orionLodShadowImage = VK_NULL_HANDLE;
    }
    if (g_orionLodShadowMemory != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, g_orionLodShadowMemory, nullptr);
      g_orionLodShadowMemory = VK_NULL_HANDLE;
    }
  }
  g_orionLodShadowPipelineFailed = false;
  g_orionLodShadowHasIndirect = false;
  g_orionLodShadowValid = false;
  g_orionLodShadowMeshDirty = true;
  g_orionLodShadowLastFrame = 0u;
}

static bool ensureOrionLodShadowResources() {
  if (g_orionLodShadowPipelineFailed || g_device == VK_NULL_HANDLE ||
      g_orionLodQuadBuffer == VK_NULL_HANDLE) {
    return false;
  }
  if (g_orionLodShadowPipeline != VK_NULL_HANDLE &&
      g_orionLodShadowFramebuffer != VK_NULL_HANDLE &&
      g_orionLodShadowView != VK_NULL_HANDLE &&
      g_orionLodShadowSampler != VK_NULL_HANDLE) {
    return true;
  }

  try {
    if (g_orionLodShadowImage == VK_NULL_HANDLE) {
      VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ii.imageType = VK_IMAGE_TYPE_2D;
      ii.format = VK_FORMAT_D32_SFLOAT;
      ii.extent = {ORION_LOD_SHADOW_RES, ORION_LOD_SHADOW_RES, 1u};
      ii.mipLevels = 1u;
      ii.arrayLayers = 1u;
      ii.samples = VK_SAMPLE_COUNT_1_BIT;
      ii.tiling = VK_IMAGE_TILING_OPTIMAL;
      ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT;
      ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      check(vkCreateImage(g_device, &ii, nullptr, &g_orionLodShadowImage),
            "orion lod shadow image failed");

      VkMemoryRequirements mr{};
      vkGetImageMemoryRequirements(g_device, g_orionLodShadowImage, &mr);
      VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      ai.allocationSize = mr.size;
      ai.memoryTypeIndex = findMemoryType(g_physicalDevice, mr.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      check(vkAllocateMemory(g_device, &ai, nullptr, &g_orionLodShadowMemory),
            "orion lod shadow mem failed");
      check(vkBindImageMemory(g_device, g_orionLodShadowImage,
                              g_orionLodShadowMemory, 0u),
            "orion lod shadow bind failed");

      VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vi.image = g_orionLodShadowImage;
      vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vi.format = VK_FORMAT_D32_SFLOAT;
      vi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 1u, 0u, 1u};
      check(vkCreateImageView(g_device, &vi, nullptr, &g_orionLodShadowView),
            "orion lod shadow view failed");
    }

    if (g_orionLodShadowSampler == VK_NULL_HANDLE) {
      VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      si.magFilter = VK_FILTER_NEAREST;
      si.minFilter = VK_FILTER_NEAREST;
      si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
      si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
      si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
      si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
      si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
      si.compareEnable = VK_FALSE;
      check(vkCreateSampler(g_device, &si, nullptr, &g_orionLodShadowSampler),
            "orion lod shadow sampler failed");
    }

    if (g_orionLodShadowRenderPass == VK_NULL_HANDLE) {
      VkAttachmentDescription att{};
      att.format = VK_FORMAT_D32_SFLOAT;
      att.samples = VK_SAMPLE_COUNT_1_BIT;
      att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
      att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      att.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

      VkAttachmentReference depthRef{
          0u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
      VkSubpassDescription subpass{};
      subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
      subpass.pDepthStencilAttachment = &depthRef;

      VkSubpassDependency deps[2]{};
      deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
      deps[0].dstSubpass = 0u;
      deps[0].srcStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      deps[0].dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                             VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
      deps[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
      deps[0].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

      deps[1].srcSubpass = 0u;
      deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
      deps[1].srcStageMask = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
      deps[1].dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      deps[1].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
      deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

      VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
      rpi.attachmentCount = 1u;
      rpi.pAttachments = &att;
      rpi.subpassCount = 1u;
      rpi.pSubpasses = &subpass;
      rpi.dependencyCount = 2u;
      rpi.pDependencies = deps;
      check(vkCreateRenderPass(g_device, &rpi, nullptr,
                               &g_orionLodShadowRenderPass),
            "orion lod shadow render pass failed");
    }

    if (g_orionLodShadowFramebuffer == VK_NULL_HANDLE) {
      VkFramebufferCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      fbi.renderPass = g_orionLodShadowRenderPass;
      fbi.attachmentCount = 1u;
      fbi.pAttachments = &g_orionLodShadowView;
      fbi.width = ORION_LOD_SHADOW_RES;
      fbi.height = ORION_LOD_SHADOW_RES;
      fbi.layers = 1u;
      check(vkCreateFramebuffer(g_device, &fbi, nullptr,
                                &g_orionLodShadowFramebuffer),
            "orion lod shadow framebuffer failed");
    }

    const bool wantShadowIndirect = (g_lodMultiDrawLimit > 0u);
    const VkDeviceSize sliceBytes =
        kLodMetaBytes + (wantShadowIndirect ? kLodShadowCommandBytes : 0u);
    VkBufferUsageFlags shadowSliceUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (wantShadowIndirect) {
      shadowSliceUsage |= VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    }
    for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
      if (g_orionLodShadowSliceBuffer[i] == VK_NULL_HANDLE) {
        createBuffer(g_device, g_physicalDevice, sliceBytes,
                     shadowSliceUsage,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     g_orionLodShadowSliceBuffer[i],
                     g_orionLodShadowSliceMemory[i], true);
        check(vkMapMemory(g_device, g_orionLodShadowSliceMemory[i], 0u,
                          sliceBytes, 0u, &g_orionLodShadowSliceMapped[i]),
              "orion lod shadow slice map failed");
      }
    }
    g_orionLodShadowHasIndirect = wantShadowIndirect;

    if (g_orionLodShadowSetLayout == VK_NULL_HANDLE) {
      VkDescriptorSetLayoutBinding bindings[2]{};
      bindings[0] = {1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                     VK_SHADER_STAGE_VERTEX_BIT, nullptr};
      bindings[1] = {4u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                     VK_SHADER_STAGE_VERTEX_BIT, nullptr};
      VkDescriptorSetLayoutCreateInfo dsl{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      dsl.bindingCount = 2u;
      dsl.pBindings = bindings;
      check(vkCreateDescriptorSetLayout(g_device, &dsl, nullptr,
                                        &g_orionLodShadowSetLayout),
            "orion lod shadow set layout failed");
    }

    if (g_orionLodShadowDescPool == VK_NULL_HANDLE) {
      VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                              ORION_LOD_STAGING_FRAMES * 2u};
      VkDescriptorPoolCreateInfo pi{
          VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      pi.maxSets = ORION_LOD_STAGING_FRAMES;
      pi.poolSizeCount = 1u;
      pi.pPoolSizes = &ps;
      check(vkCreateDescriptorPool(g_device, &pi, nullptr,
                                   &g_orionLodShadowDescPool),
            "orion lod shadow desc pool failed");

      VkDescriptorSetLayout layouts[ORION_LOD_STAGING_FRAMES]{};
      for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
        layouts[i] = g_orionLodShadowSetLayout;
      }
      VkDescriptorSetAllocateInfo ai{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      ai.descriptorPool = g_orionLodShadowDescPool;
      ai.descriptorSetCount = ORION_LOD_STAGING_FRAMES;
      ai.pSetLayouts = layouts;
      check(vkAllocateDescriptorSets(g_device, &ai, g_orionLodShadowDescSet),
            "orion lod shadow desc alloc failed");

      for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
        VkDescriptorBufferInfo qInfo{g_orionLodQuadBuffer, 0u, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo sInfo{g_orionLodShadowSliceBuffer[i], 0u,
                                     kLodMetaBytes};
        VkWriteDescriptorSet writes[2]{};
        writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                     g_orionLodShadowDescSet[i], 1u, 0u, 1u,
                     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &qInfo,
                     nullptr};
        writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                     g_orionLodShadowDescSet[i], 4u, 0u, 1u,
                     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sInfo,
                     nullptr};
        vkUpdateDescriptorSets(g_device, 2u, writes, 0u, nullptr);
      }
    }

    if (g_orionLodShadowPipelineLayout == VK_NULL_HANDLE) {
      VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT, 0u,
                              sizeof(float) * 16u};
      VkPipelineLayoutCreateInfo pli{
          VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      pli.setLayoutCount = 1u;
      pli.pSetLayouts = &g_orionLodShadowSetLayout;
      pli.pushConstantRangeCount = 1u;
      pli.pPushConstantRanges = &pcr;
      check(vkCreatePipelineLayout(g_device, &pli, nullptr,
                                   &g_orionLodShadowPipelineLayout),
            "orion lod shadow pipe layout failed");
    }

    if (g_orionLodShadowPipeline == VK_NULL_HANDLE) {
      const std::vector<uint8_t> spv =
          loadSpv("shaders/orion_lod_shadow.vert.spv");
      if (spv.empty()) {
        g_orionLodShadowPipelineFailed = true;
        return false;
      }
      VkShaderModule mod = createShaderModule(g_device, spv);

      VkPipelineShaderStageCreateInfo stage{
          VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
      stage.stage = VK_SHADER_STAGE_VERTEX_BIT;
      stage.module = mod;
      stage.pName = "main";

      VkPipelineVertexInputStateCreateInfo viState{
          VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      VkPipelineInputAssemblyStateCreateInfo iaState{
          VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
      iaState.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      VkPipelineViewportStateCreateInfo vpState{
          VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
      vpState.viewportCount = 1u;
      vpState.scissorCount = 1u;
      VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT,
                                     VK_DYNAMIC_STATE_SCISSOR};
      VkPipelineDynamicStateCreateInfo dynState{
          VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
      dynState.dynamicStateCount = 2u;
      dynState.pDynamicStates = dynStates;

      VkPipelineRasterizationStateCreateInfo rsState{
          VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
      rsState.polygonMode = VK_POLYGON_MODE_FILL;
      rsState.cullMode = VK_CULL_MODE_NONE;
      rsState.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
      rsState.depthBiasEnable = VK_TRUE;
      rsState.depthBiasConstantFactor = 1.5f;
      rsState.depthBiasSlopeFactor = 2.0f;
      rsState.lineWidth = 1.0f;

      VkPipelineMultisampleStateCreateInfo msState{
          VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
      msState.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

      VkPipelineDepthStencilStateCreateInfo dsState{
          VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
      dsState.depthTestEnable = VK_TRUE;
      dsState.depthWriteEnable = VK_TRUE;
      dsState.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

      VkGraphicsPipelineCreateInfo gpInfo{
          VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
      gpInfo.stageCount = 1u;
      gpInfo.pStages = &stage;
      gpInfo.pVertexInputState = &viState;
      gpInfo.pInputAssemblyState = &iaState;
      gpInfo.pViewportState = &vpState;
      gpInfo.pRasterizationState = &rsState;
      gpInfo.pMultisampleState = &msState;
      gpInfo.pDepthStencilState = &dsState;
      gpInfo.pDynamicState = &dynState;
      gpInfo.layout = g_orionLodShadowPipelineLayout;
      gpInfo.renderPass = g_orionLodShadowRenderPass;
      gpInfo.subpass = 0u;
      VkResult res = vkCreateGraphicsPipelines(
          g_device, getSharedPipelineCache(), 1u, &gpInfo, nullptr,
          &g_orionLodShadowPipeline);
      vkDestroyShaderModule(g_device, mod, nullptr);
      if (res != VK_SUCCESS) {
        g_orionLodShadowPipelineFailed = true;
        return false;
      }
      RTLog("[ORION-LOD] 2048x2048 Orthogonal Sun Shadow Map ready (+/-640m)");
    }
    return true;
  } catch (const std::exception &e) {
    RTLog(std::string("[ORION-LOD] shadow setup skipped: ") + e.what());
    g_orionLodShadowPipelineFailed = true;
    return false;
  }
}

static void createLodImage2D(uint32_t width, uint32_t height, VkFormat format,
                             VkImageUsageFlags usage, VkImageAspectFlags aspect,
                             VkImage &outImage, VkDeviceMemory &outMemory,
                             VkImageView &outView) {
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
  check(vkCreateImage(g_device, &ii, nullptr, &outImage),
        "orion lod create image failed");

  VkMemoryRequirements mr{};
  vkGetImageMemoryRequirements(g_device, outImage, &mr);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = mr.size;
  ai.memoryTypeIndex = findMemoryType(g_physicalDevice, mr.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(g_device, &ai, nullptr, &outMemory),
        "orion lod alloc image memory failed");
  check(vkBindImageMemory(g_device, outImage, outMemory, 0u),
        "orion lod bind image memory failed");

  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = outImage;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = format;
  vi.subresourceRange.aspectMask = aspect;
  vi.subresourceRange.levelCount = 1u;
  vi.subresourceRange.layerCount = 1u;
  check(vkCreateImageView(g_device, &vi, nullptr, &outView),
        "orion lod create image view failed");
}

static void destroyLodImage2D(VkImage &img, VkDeviceMemory &mem,
                              VkImageView &view) {
  if (view != VK_NULL_HANDLE) {
    vkDestroyImageView(g_device, view, nullptr);
    view = VK_NULL_HANDLE;
  }
  if (img != VK_NULL_HANDLE) {
    vkDestroyImage(g_device, img, nullptr);
    img = VK_NULL_HANDLE;
  }
  if (mem != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, mem, nullptr);
    mem = VK_NULL_HANDLE;
  }
}

static void initStaticFallbackAndMaskImages() {
  if (g_lodMaskInitialized && g_orionLodDummyRgba8Image != VK_NULL_HANDLE &&
      g_orionLodDummyR32fImage != VK_NULL_HANDLE &&
      g_orionLodFallbackAtlasImage != VK_NULL_HANDLE &&
      g_orionLodMaskImage != VK_NULL_HANDLE &&
      g_orionLodAtlasSampler != VK_NULL_HANDLE &&
      g_orionLodMaskSampler != VK_NULL_HANDLE) {
    return;
  }

  if (g_orionLodDummyRgba8Image == VK_NULL_HANDLE) {
    createLodImage2D(1u, 1u, VK_FORMAT_R8G8B8A8_UNORM,
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                         VK_IMAGE_USAGE_STORAGE_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT, g_orionLodDummyRgba8Image,
                     g_orionLodDummyRgba8Memory, g_orionLodDummyRgba8View);
  }
  if (g_orionLodDummyR32fImage == VK_NULL_HANDLE) {
    createLodImage2D(1u, 1u, VK_FORMAT_R32_SFLOAT,
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                         VK_IMAGE_USAGE_STORAGE_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT, g_orionLodDummyR32fImage,
                     g_orionLodDummyR32fMemory, g_orionLodDummyR32fView);
  }
  if (g_orionLodFallbackAtlasImage == VK_NULL_HANDLE) {
    createLodImage2D(
        1u, 1u, VK_FORMAT_R8G8B8A8_UNORM,
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_IMAGE_ASPECT_COLOR_BIT, g_orionLodFallbackAtlasImage,
        g_orionLodFallbackAtlasMemory, g_orionLodFallbackAtlasView);
  }
  if (g_orionLodMaskImage == VK_NULL_HANDLE) {
    createLodImage2D(ORION_LOD_MASK_DIM, ORION_LOD_MASK_DIM, VK_FORMAT_R8_UINT,
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                         VK_IMAGE_USAGE_SAMPLED_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT, g_orionLodMaskImage,
                     g_orionLodMaskMemory, g_orionLodMaskView);
  }
  for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
    if (g_orionLodMaskStagingBuffer[i] == VK_NULL_HANDLE) {
      createBuffer(g_device, g_physicalDevice, ORION_LOD_MASK_BYTES,
                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                   g_orionLodMaskStagingBuffer[i],
                   g_orionLodMaskStagingMemory[i], true);
      check(vkMapMemory(g_device, g_orionLodMaskStagingMemory[i], 0u,
                        ORION_LOD_MASK_BYTES, 0u,
                        &g_orionLodMaskStagingMapped[i]),
            "orion lod mask staging map failed");
    }
  }
  if (g_orionLodAtlasSampler == VK_NULL_HANDLE) {
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = VK_FILTER_LINEAR;
    si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 4.0f;
    check(vkCreateSampler(g_device, &si, nullptr, &g_orionLodAtlasSampler),
          "orion lod atlas sampler failed");
  }
  if (g_orionLodMaskSampler == VK_NULL_HANDLE) {
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = VK_FILTER_NEAREST;
    si.minFilter = VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    si.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    check(vkCreateSampler(g_device, &si, nullptr, &g_orionLodMaskSampler),
          "orion lod mask sampler failed");
  }

  VkCommandBufferAllocateInfo cai{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = g_rtCommandPool;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1u;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  check(vkAllocateCommandBuffers(g_device, &cai, &cmd),
        "orion lod init cmd alloc failed");

  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd, &bi), "orion lod init cmd begin failed");

  VkImageMemoryBarrier barriers[4]{};
  VkImage imgs[4] = {g_orionLodDummyRgba8Image, g_orionLodDummyR32fImage,
                     g_orionLodFallbackAtlasImage, g_orionLodMaskImage};
  for (int i = 0; i < 4; ++i) {
    barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[i].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[i].image = imgs[i];
    barriers[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    barriers[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  }
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                       nullptr, 4u, barriers);

  VkClearColorValue zero{};
  VkClearColorValue one{};
  one.float32[0] = one.float32[1] = one.float32[2] = one.float32[3] = 1.0f;
  VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
  vkCmdClearColorImage(cmd, g_orionLodDummyRgba8Image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1u, &range);
  vkCmdClearColorImage(cmd, g_orionLodDummyR32fImage,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1u, &range);
  vkCmdClearColorImage(cmd, g_orionLodFallbackAtlasImage,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &one, 1u, &range);
  vkCmdClearColorImage(cmd, g_orionLodMaskImage,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1u, &range);

  for (int i = 0; i < 4; ++i) {
    barriers[i].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[i].newLayout = (i < 2) ? VK_IMAGE_LAYOUT_GENERAL
                                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barriers[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  }
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                       0u, 0u, nullptr, 0u, nullptr, 4u, barriers);

  check(vkEndCommandBuffer(cmd), "orion lod init cmd end failed");
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1u;
  si.pCommandBuffers = &cmd;
  check(vkQueueSubmit(g_queue, 1u, &si, VK_NULL_HANDLE),
        "orion lod init submit failed");
  check(vkQueueWaitIdle(g_queue), "orion lod init wait failed");
  vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &cmd);
  g_lodMaskInitialized = true;
  g_tlasMaskCenterInit = false;
  g_lodMaskDirty = true;
}

static void destroyOrionLodRenderTargets() {
  destroyOrionLodHiZPyramid();
  if (g_orionLodFramebuffer != VK_NULL_HANDLE) {
    vkDestroyFramebuffer(g_device, g_orionLodFramebuffer, nullptr);
    g_orionLodFramebuffer = VK_NULL_HANDLE;
  }
  destroyLodImage2D(g_orionLodColorImage, g_orionLodColorMemory,
                    g_orionLodColorView);
  destroyLodImage2D(g_orionLodNormalMatImage, g_orionLodNormalMatMemory,
                    g_orionLodNormalMatView);
  destroyLodImage2D(g_orionLodDepthOutImage, g_orionLodDepthOutMemory,
                    g_orionLodDepthOutView);
  destroyLodImage2D(g_orionLodHwDepthImage, g_orionLodHwDepthMemory,
                    g_orionLodHwDepthView);
  g_orionLodWidth = 0u;
  g_orionLodHeight = 0u;
  g_orionLodBoundRtPool = VK_NULL_HANDLE;
  g_orionLodBoundColorView = VK_NULL_HANDLE;
  g_orionLodBoundDepthView = VK_NULL_HANDLE;
  g_orionLodBoundNormView = VK_NULL_HANDLE;
  g_orionLodBoundActive = false;
}

static void resetPoolAllocators() {
  uint32_t offset = 0u;
  for (uint32_t l = 0u; l < ORION_LOD_MAX_LEVELS; ++l) {
    g_levelAllocs[l].init(offset, ORION_LOD_LEVEL_QUADS[l]);
    offset += ORION_LOD_LEVEL_QUADS[l];
  }
  g_gpuColumns.clear();
  g_retiredQuadRanges.clear();
}

static void destroyOrionLodPoolAndStaging() {
  g_lodMultiDrawLimit = 0u;
  if (g_device != VK_NULL_HANDLE) {
    for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
      if (g_orionLodStagingMapped[i] != nullptr) {
        vkUnmapMemory(g_device, g_orionLodStagingMemory[i]);
        g_orionLodStagingMapped[i] = nullptr;
      }
      if (g_orionLodStagingBuffer[i] != VK_NULL_HANDLE) {
        vkDestroyBuffer(g_device, g_orionLodStagingBuffer[i], nullptr);
        g_orionLodStagingBuffer[i] = VK_NULL_HANDLE;
      }
      if (g_orionLodStagingMemory[i] != VK_NULL_HANDLE) {
        vkFreeMemory(g_device, g_orionLodStagingMemory[i], nullptr);
        g_orionLodStagingMemory[i] = VK_NULL_HANDLE;
      }
      if (g_orionLodSliceTableMapped[i] != nullptr) {
        vkUnmapMemory(g_device, g_orionLodSliceTableMemory[i]);
        g_orionLodSliceTableMapped[i] = nullptr;
      }
      if (g_orionLodSliceTableBuffer[i] != VK_NULL_HANDLE) {
        vkDestroyBuffer(g_device, g_orionLodSliceTableBuffer[i], nullptr);
        g_orionLodSliceTableBuffer[i] = VK_NULL_HANDLE;
      }
      if (g_orionLodSliceTableMemory[i] != VK_NULL_HANDLE) {
        vkFreeMemory(g_device, g_orionLodSliceTableMemory[i], nullptr);
        g_orionLodSliceTableMemory[i] = VK_NULL_HANDLE;
      }
    }
    if (g_orionLodIndexBuffer != VK_NULL_HANDLE) {
      vkDestroyBuffer(g_device, g_orionLodIndexBuffer, nullptr);
      g_orionLodIndexBuffer = VK_NULL_HANDLE;
    }
    if (g_orionLodIndexMemory != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, g_orionLodIndexMemory, nullptr);
      g_orionLodIndexMemory = VK_NULL_HANDLE;
    }
    if (g_orionLodQuadBuffer != VK_NULL_HANDLE) {
      vkDestroyBuffer(g_device, g_orionLodQuadBuffer, nullptr);
      g_orionLodQuadBuffer = VK_NULL_HANDLE;
    }
    if (g_orionLodQuadMemory != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, g_orionLodQuadMemory, nullptr);
      g_orionLodQuadMemory = VK_NULL_HANDLE;
    }
  }
  resetPoolAllocators();
}

static void refreshOrionLodPipelineDescriptorSet(VkImageView atlasView) {
  if (g_orionLodDescriptorSet[0] == VK_NULL_HANDLE ||
      g_orionLodQuadBuffer == VK_NULL_HANDLE ||
      g_orionLodSliceTableBuffer[0] == VK_NULL_HANDLE) {
    return;
  }
  VkImageView targetAtlas =
      (atlasView != VK_NULL_HANDLE) ? atlasView : g_orionLodFallbackAtlasView;
  if (targetAtlas == VK_NULL_HANDLE || g_orionLodMaskView == VK_NULL_HANDLE) {
    return;
  }

  VkDescriptorBufferInfo camInfo{g_cameraUboBuffer, 0u, sizeof(CameraUBO)};
  VkDescriptorBufferInfo quadInfo{g_orionLodQuadBuffer, 0u, VK_WHOLE_SIZE};
  VkDescriptorImageInfo atlasInfo{g_orionLodAtlasSampler, targetAtlas,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkDescriptorImageInfo maskInfo{g_orionLodMaskSampler, g_orionLodMaskView,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

  for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
    if (g_orionLodDescriptorSet[i] == VK_NULL_HANDLE ||
        g_orionLodSliceTableBuffer[i] == VK_NULL_HANDLE) {
      continue;
    }
    VkDescriptorBufferInfo sliceInfo{g_orionLodSliceTableBuffer[i], 0u,
                                     kLodMetaBytes};
    VkWriteDescriptorSet writes[5]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_orionLodDescriptorSet[i],
                 0u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                 nullptr,
                 &camInfo,
                 nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_orionLodDescriptorSet[i],
                 1u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                 nullptr,
                 &quadInfo,
                 nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_orionLodDescriptorSet[i],
                 2u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &atlasInfo,
                 nullptr,
                 nullptr};
    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_orionLodDescriptorSet[i],
                 3u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 &maskInfo,
                 nullptr,
                 nullptr};
    writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_orionLodDescriptorSet[i],
                 4u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                 nullptr,
                 &sliceInfo,
                 nullptr};
    vkUpdateDescriptorSets(g_device, 5u, writes, 0u, nullptr);
  }
  g_orionLodBoundAtlasView = atlasView;
  g_orionLodBoundAtlasGeneration = g_voxyAtlasGeneration;
}

static void ensureOrionLodRenderPassAndPipeline() {
  if (g_orionLodPipeline != VK_NULL_HANDLE) {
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
      {2u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}};
  VkAttachmentReference depthRef{
      3u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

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
  deps[0].srcAccessMask =
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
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
  bindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                 VK_SHADER_STAGE_VERTEX_BIT, nullptr};
  bindings[1] = {1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                 VK_SHADER_STAGE_VERTEX_BIT, nullptr};
  bindings[2] = {2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                 VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  bindings[3] = {3u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                 VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  bindings[4] = {4u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                 VK_SHADER_STAGE_VERTEX_BIT, nullptr};

  VkDescriptorSetLayoutCreateInfo dslInfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dslInfo.bindingCount = 5u;
  dslInfo.pBindings = bindings;
  check(vkCreateDescriptorSetLayout(g_device, &dslInfo, nullptr,
                                    &g_orionLodSetLayout),
        "orion lod set layout failed");

  VkDescriptorPoolSize poolSizes[3] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, ORION_LOD_STAGING_FRAMES},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, ORION_LOD_STAGING_FRAMES * 2u},
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
       ORION_LOD_STAGING_FRAMES * 2u}};
  VkDescriptorPoolCreateInfo dpInfo{
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpInfo.maxSets = ORION_LOD_STAGING_FRAMES;
  dpInfo.poolSizeCount = 3u;
  dpInfo.pPoolSizes = poolSizes;
  check(vkCreateDescriptorPool(g_device, &dpInfo, nullptr,
                               &g_orionLodDescriptorPool),
        "orion lod desc pool failed");

  VkDescriptorSetLayout setLayouts[ORION_LOD_STAGING_FRAMES]{};
  for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
    setLayouts[i] = g_orionLodSetLayout;
  }
  VkDescriptorSetAllocateInfo dsAlloc{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dsAlloc.descriptorPool = g_orionLodDescriptorPool;
  dsAlloc.descriptorSetCount = ORION_LOD_STAGING_FRAMES;
  dsAlloc.pSetLayouts = setLayouts;
  check(vkAllocateDescriptorSets(g_device, &dsAlloc, g_orionLodDescriptorSet),
        "orion lod desc set alloc failed");

  VkPushConstantRange pcRange{};
  pcRange.stageFlags =
      VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  pcRange.offset = 0u;
  pcRange.size = sizeof(OrionLodPushConstants);

  VkPipelineLayoutCreateInfo plInfo{
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plInfo.setLayoutCount = 1u;
  plInfo.pSetLayouts = &g_orionLodSetLayout;
  plInfo.pushConstantRangeCount = 1u;
  plInfo.pPushConstantRanges = &pcRange;
  check(vkCreatePipelineLayout(g_device, &plInfo, nullptr,
                               &g_orionLodPipelineLayout),
        "orion lod pipeline layout failed");

  const std::vector<uint8_t> vertSpv = loadSpv("shaders/orion_lod.vert.spv");
  const std::vector<uint8_t> fragSpv = loadSpv("shaders/orion_lod.frag.spv");
  VkShaderModule vertMod = createShaderModule(g_device, vertSpv);
  VkShaderModule fragMod = createShaderModule(g_device, fragSpv);
  VkShaderModule solidFragMod = VK_NULL_HANDLE;
  try {
    const std::vector<uint8_t> solidFragSpv =
        loadSpv("shaders/orion_lod_solid.frag.spv");
    if (!solidFragSpv.empty()) {
      solidFragMod = createShaderModule(g_device, solidFragSpv);
    }
  } catch (...) {
    solidFragMod = VK_NULL_HANDLE;
  }

  try {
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
    VkPipelineVertexInputStateCreateInfo viState{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};

    VkPipelineInputAssemblyStateCreateInfo iaState{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    iaState.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vpState{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vpState.viewportCount = 1u;
    vpState.scissorCount = 1u;

    VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT,
                                   VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynState{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynState.dynamicStateCount = 2u;
    dynState.pDynamicStates = dynStates;

    VkPipelineRasterizationStateCreateInfo rsState{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rsState.polygonMode = VK_POLYGON_MODE_FILL;
    rsState.cullMode = VK_CULL_MODE_BACK_BIT;
    rsState.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rsState.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo msState{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    msState.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo dsState{
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dsState.depthTestEnable = VK_TRUE;
    dsState.depthWriteEnable = VK_TRUE;
    dsState.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;

    VkPipelineColorBlendAttachmentState cbAtts[3]{};
    for (int i = 0; i < 3; ++i) {
      cbAtts[i].blendEnable = VK_FALSE;
      cbAtts[i].colorWriteMask =
          VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    }
    VkPipelineColorBlendStateCreateInfo cbState{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cbState.attachmentCount = 3u;
    cbState.pAttachments = cbAtts;

    VkGraphicsPipelineCreateInfo gpInfo{
        VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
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

    check(vkCreateGraphicsPipelines(g_device, getSharedPipelineCache(), 1u,
                                    &gpInfo, nullptr, &g_orionLodPipeline),
          "orion lod graphics pipeline failed");

    if (solidFragMod != VK_NULL_HANDLE) {
      stages[1].module = solidFragMod;
      if (vkCreateGraphicsPipelines(g_device, getSharedPipelineCache(), 1u,
                                    &gpInfo, nullptr,
                                    &g_orionLodSolidPipeline) != VK_SUCCESS) {
        g_orionLodSolidPipeline = VK_NULL_HANDLE;
      }
    }
  } catch (...) {
    vkDestroyShaderModule(g_device, vertMod, nullptr);
    vkDestroyShaderModule(g_device, fragMod, nullptr);
    if (solidFragMod != VK_NULL_HANDLE) {
      vkDestroyShaderModule(g_device, solidFragMod, nullptr);
    }
    throw;
  }

  vkDestroyShaderModule(g_device, vertMod, nullptr);
  vkDestroyShaderModule(g_device, fragMod, nullptr);
  if (solidFragMod != VK_NULL_HANDLE) {
    vkDestroyShaderModule(g_device, solidFragMod, nullptr);
  }
}

static void ensureOrionLodQuadPoolAndStaging() {
  if (g_orionLodQuadBuffer != VK_NULL_HANDLE) {
    return;
  }

  createBuffer(g_device, g_physicalDevice, ORION_LOD_POOL_BYTES,
               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                   VK_BUFFER_USAGE_TRANSFER_DST_BIT,
               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_orionLodQuadBuffer,
               g_orionLodQuadMemory);
  createLodQuadIndices();
  if (g_lodMultiDrawRequested.load()) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(g_physicalDevice, &props);
    if (props.limits.maxDrawIndirectCount > 1u)
      g_lodMultiDrawLimit = props.limits.maxDrawIndirectCount;
  }
  RTLog("[ORION-LOD] multiDraw limit=" + std::to_string(g_lodMultiDrawLimit));

  for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
    createBuffer(g_device, g_physicalDevice, ORION_LOD_FRAME_UPLOAD_CAP,
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                 g_orionLodStagingBuffer[i], g_orionLodStagingMemory[i], true);
    check(vkMapMemory(g_device, g_orionLodStagingMemory[i], 0u,
                      ORION_LOD_FRAME_UPLOAD_CAP, 0u,
                      &g_orionLodStagingMapped[i]),
          "orion lod staging map failed");

    const VkDeviceSize sliceTableBytes =
        kLodMetaBytes + (g_lodMultiDrawLimit ? kLodCommandBytes : 0u);
    VkBufferUsageFlags sliceUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (g_lodMultiDrawLimit)
      sliceUsage |= VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    createBuffer(g_device, g_physicalDevice, sliceTableBytes,
                 sliceUsage,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                 g_orionLodSliceTableBuffer[i], g_orionLodSliceTableMemory[i],
                 true);
    check(vkMapMemory(g_device, g_orionLodSliceTableMemory[i], 0u,
                      sliceTableBytes, 0u, &g_orionLodSliceTableMapped[i]),
          "orion lod slice table map failed");
  }

  resetPoolAllocators();
  refreshOrionLodPipelineDescriptorSet(g_voxyAtlasView);
}

static void updateOrionLodRtDescriptorsIfNeeded(bool useActiveImages) {
  if (g_rayTracingDescriptorSet == VK_NULL_HANDLE) {
    return;
  }
  if (g_dhRasterLodEnabled || dhTexturesAvailable()) {
    return;
  }

  VkImageView colorView =
      useActiveImages && g_orionLodColorView != VK_NULL_HANDLE
          ? g_orionLodColorView
          : g_orionLodDummyRgba8View;
  VkImageView depthView =
      useActiveImages && g_orionLodDepthOutView != VK_NULL_HANDLE
          ? g_orionLodDepthOutView
          : g_orionLodDummyR32fView;
  VkImageView normView =
      useActiveImages && g_orionLodNormalMatView != VK_NULL_HANDLE
          ? g_orionLodNormalMatView
          : g_orionLodDummyRgba8View;

  if (colorView == VK_NULL_HANDLE || depthView == VK_NULL_HANDLE ||
      normView == VK_NULL_HANDLE) {
    return;
  }

  if (g_orionLodBoundRtPool == g_rayTracingDescriptorPool &&
      g_orionLodBoundColorView == colorView &&
      g_orionLodBoundDepthView == depthView &&
      g_orionLodBoundNormView == normView &&
      g_orionLodBoundActive == useActiveImages) {
    return;
  }

  if (g_orionLodBoundRtPool == g_rayTracingDescriptorPool &&
      g_orionLodBoundColorView != VK_NULL_HANDLE) {
    FGDeviceWaitIdle(g_device);
  }

  VkDescriptorImageInfo infos[3]{};
  infos[0].imageView = colorView;
  infos[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  infos[1].imageView = depthView;
  infos[1].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  infos[2].imageView = normView;
  infos[2].imageLayout = VK_IMAGE_LAYOUT_GENERAL;

  const uint32_t ringCount =
      g_rtDescriptorRingReady ? RT_DESCRIPTOR_RING_SIZE : 1u;
  for (uint32_t r = 0u; r < ringCount; ++r) {
    VkDescriptorSet dstSet = g_rtDescriptorRingReady
                                 ? g_rtDescriptorRingSets[r]
                                 : g_rayTracingDescriptorSet;
    if (dstSet == VK_NULL_HANDLE) {
      continue;
    }
    VkWriteDescriptorSet writes[3]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 dstSet,
                 96u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 &infos[0],
                 nullptr,
                 nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 dstSet,
                 97u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 &infos[1],
                 nullptr,
                 nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 dstSet,
                 101u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 &infos[2],
                 nullptr,
                 nullptr};
    vkUpdateDescriptorSets(g_device, 3u, writes, 0u, nullptr);
  }

  g_orionLodBoundRtPool = g_rayTracingDescriptorPool;
  g_orionLodBoundColorView = colorView;
  g_orionLodBoundDepthView = depthView;
  g_orionLodBoundNormView = normView;
  g_orionLodBoundActive = useActiveImages;
}

struct FrustumPlane {
  float a, b, c, d;
};

static void extractFrustumPlanes(const float m[16], FrustumPlane planes[6]) {
  auto row = [&](int r, int col) { return m[col * 4 + r]; };
  planes[0] = {row(3, 0) + row(0, 0), row(3, 1) + row(0, 1),
               row(3, 2) + row(0, 2), row(3, 3) + row(0, 3)};
  planes[1] = {row(3, 0) - row(0, 0), row(3, 1) - row(0, 1),
               row(3, 2) - row(0, 2), row(3, 3) - row(0, 3)};
  planes[2] = {row(3, 0) + row(1, 0), row(3, 1) + row(1, 1),
               row(3, 2) + row(1, 2), row(3, 3) + row(1, 3)};
  planes[3] = {row(3, 0) - row(1, 0), row(3, 1) - row(1, 1),
               row(3, 2) - row(1, 2), row(3, 3) - row(1, 3)};
  planes[4] = {row(3, 0) + row(2, 0), row(3, 1) + row(2, 1),
               row(3, 2) + row(2, 2), row(3, 3) + row(2, 3)};
  planes[5] = {row(3, 0) - row(2, 0), row(3, 1) - row(2, 1),
               row(3, 2) - row(2, 2), row(3, 3) - row(2, 3)};
}

static bool aabbInsideFrustum(const FrustumPlane planes[6], float minX,
                              float minY, float minZ, float maxX, float maxY,
                              float maxZ) {
  // Skip planes[5] (Minecraft's finite vanilla far plane) so Infinite-Reverse-Z
  // LODs never pop on rotation.
  for (int i = 0; i < 5; ++i) {
    const FrustumPlane &p = planes[i];
    const float px = (p.a >= 0.0f) ? maxX : minX;
    const float py = (p.b >= 0.0f) ? maxY : minY;
    const float pz = (p.c >= 0.0f) ? maxZ : minZ;
    if (p.a * px + p.b * py + p.c * pz + p.d < -12.0f) {
      return false;
    }
  }
  return true;
}

static void retireColumnSlices(const GpuColumnResident &col,
                               uint64_t curFrame) {
  for (const auto &s : col.slices) {
    if (s.totalQuads > 0u) {
      g_retiredQuadRanges.push_back({curFrame + ORION_LOD_RETIRE_FRAMES,
                                     col.key.lod, s.quadOffset, s.totalQuads});
    }
  }
}

static uint32_t evictFurthestColumnsForLevel(int32_t lod, uint32_t neededQuads,
                                             uint64_t curFrame, double camX,
                                             double camZ, double ringMaxBlocks,
                                             std::vector<int64_t> &evictedOut) {
  if (lod < 0 || lod >= static_cast<int32_t>(ORION_LOD_MAX_LEVELS)) {
    return 0u;
  }
  const double colBlocks =
      static_cast<double>(ORION_LOD_SLICE_DIM * kXzStep[lod]);
  const double outOfRingCutoff = ringMaxBlocks + colBlocks;
  std::vector<std::pair<double, ColumnKey>> ranked;
  for (const auto &kv : g_gpuColumns) {
    if (kv.first.lod != lod) {
      continue;
    }
    const double cx = (static_cast<double>(kv.first.cx) + 0.5) * colBlocks;
    const double cz = (static_cast<double>(kv.first.cz) + 0.5) * colBlocks;
    const double distSq = (cx - camX) * (cx - camX) + (cz - camZ) * (cz - camZ);
    const double outBonus =
        (std::sqrt(distSq) > outOfRingCutoff) ? 1.0e12 : 0.0;
    const double ageBonus =
        static_cast<double>(curFrame - kv.second.lastUsedFrame) * 65536.0;
    ranked.push_back({outBonus + distSq + ageBonus, kv.first});
  }
  if (ranked.empty()) {
    return 0u;
  }
  std::sort(ranked.begin(), ranked.end(),
            [](const auto &a, const auto &b) { return a.first > b.first; });

  uint32_t reclaimed = 0u;
  const uint32_t target = neededQuads * 2u;
  for (size_t i = 0u; i < ranked.size() && reclaimed < target; ++i) {
    auto it = g_gpuColumns.find(ranked[i].second);
    if (it == g_gpuColumns.end()) {
      continue;
    }
    for (const auto &s : it->second.slices) {
      reclaimed += s.totalQuads;
    }
    evictedOut.push_back(
        packOrionLodColKey(it->first.lod, it->first.cx, it->first.cz));
    retireColumnSlices(it->second, curFrame);
    g_gpuColumns.erase(it);
  }
  return reclaimed;
}
} // namespace

// ---------------------------------------------------------------------------
// 公共后端接口（由 Frame.cpp / Cleanup.cpp / Streamline.cpp 调用）
// ---------------------------------------------------------------------------
bool orionBuiltinLodActive() {
  if constexpr (kORION_LOD_PURE_BRICK_RT) {
    return g_lodEnabled.load() && !g_dhRasterLodEnabled &&
           !dhTexturesAvailable() && g_orionLodColorView != VK_NULL_HANDLE;
  }
  return g_lodEnabled.load() && !g_dhRasterLodEnabled &&
         !dhTexturesAvailable() && g_orionLodPipeline != VK_NULL_HANDLE;
}

float orionLodVanillaDistanceBlocks() {
  if (!orionBuiltinLodActive()) {
    return 0.0f;
  }
  return static_cast<float>(std::max(g_lodVanillaRd.load(), 4)) * 16.0f;
}

void createOrionLodResources(uint32_t renderWidth, uint32_t renderHeight) {
  if (g_device == VK_NULL_HANDLE || g_physicalDevice == VK_NULL_HANDLE) {
    return;
  }

  initStaticFallbackAndMaskImages();

  const bool wantFullTargets =
      g_lodEnabled.load() && !g_dhRasterLodEnabled && !dhTexturesAvailable();
  if (!wantFullTargets) {
    updateOrionLodRtDescriptorsIfNeeded(false);
    if (g_orionLodFramebuffer != VK_NULL_HANDLE ||
        g_orionLodQuadBuffer != VK_NULL_HANDLE ||
        g_orionLodColorImage != VK_NULL_HANDLE) {
      FGDeviceWaitIdle(g_device);
      destroyOrionLodRenderTargets();
      destroyOrionLodPoolAndStaging();
    }
    return;
  }

  const uint32_t w = std::max(renderWidth, 1u);
  const uint32_t h = std::max(renderHeight, 1u);

  if constexpr (kORION_LOD_PURE_BRICK_RT) {
    // Phase 2.5 纯 Brick RT 模式：不再创建旧光栅管线、D32 深度、Framebuffer 与 224 MB Quad SSBO 池
    if (g_orionLodWidth != w || g_orionLodHeight != h ||
        g_orionLodColorImage == VK_NULL_HANDLE) {
      if (g_orionLodColorImage != VK_NULL_HANDLE) {
        FGDeviceWaitIdle(g_device);
        destroyOrionLodRenderTargets();
      }
      createLodImage2D(w, h, VK_FORMAT_R8G8B8A8_UNORM,
                       VK_IMAGE_USAGE_STORAGE_BIT |
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT, g_orionLodColorImage,
                       g_orionLodColorMemory, g_orionLodColorView);
      createLodImage2D(w, h, VK_FORMAT_R8G8B8A8_UNORM,
                       VK_IMAGE_USAGE_STORAGE_BIT |
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT, g_orionLodNormalMatImage,
                       g_orionLodNormalMatMemory, g_orionLodNormalMatView);
      createLodImage2D(w, h, VK_FORMAT_R32_SFLOAT,
                       VK_IMAGE_USAGE_STORAGE_BIT |
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT, g_orionLodDepthOutImage,
                       g_orionLodDepthOutMemory, g_orionLodDepthOutView);

      g_orionLodWidth = w;
      g_orionLodHeight = h;

      RTLog("[ORION-LOD] Phase2.5 Pure Brick RT G-buffer 就绪 " +
            std::to_string(w) + "x" + std::to_string(h) +
            " (已省去 224MB 旧光栅 Quad 池)");
    }
    updateOrionLodRtDescriptorsIfNeeded(true);
    return;
  }

  ensureOrionLodRenderPassAndPipeline();
  ensureOrionLodQuadPoolAndStaging();

  if (g_orionLodWidth != w || g_orionLodHeight != h ||
      g_orionLodFramebuffer == VK_NULL_HANDLE) {
    if (g_orionLodFramebuffer != VK_NULL_HANDLE) {
      FGDeviceWaitIdle(g_device);
      destroyOrionLodRenderTargets();
    }
    createLodImage2D(w, h, VK_FORMAT_R8G8B8A8_UNORM,
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                         VK_IMAGE_USAGE_STORAGE_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT, g_orionLodColorImage,
                     g_orionLodColorMemory, g_orionLodColorView);
    createLodImage2D(w, h, VK_FORMAT_R8G8B8A8_UNORM,
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                         VK_IMAGE_USAGE_STORAGE_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT, g_orionLodNormalMatImage,
                     g_orionLodNormalMatMemory, g_orionLodNormalMatView);
    createLodImage2D(w, h, VK_FORMAT_R32_SFLOAT,
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                         VK_IMAGE_USAGE_STORAGE_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT, g_orionLodDepthOutImage,
                     g_orionLodDepthOutMemory, g_orionLodDepthOutView);
    createLodImage2D(w, h, VK_FORMAT_D32_SFLOAT,
                     VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                     VK_IMAGE_ASPECT_DEPTH_BIT, g_orionLodHwDepthImage,
                     g_orionLodHwDepthMemory, g_orionLodHwDepthView);

    VkImageView fbViews[4] = {g_orionLodColorView, g_orionLodNormalMatView,
                              g_orionLodDepthOutView, g_orionLodHwDepthView};
    VkFramebufferCreateInfo fbInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fbInfo.renderPass = g_orionLodRenderPass;
    fbInfo.attachmentCount = 4u;
    fbInfo.pAttachments = fbViews;
    fbInfo.width = w;
    fbInfo.height = h;
    fbInfo.layers = 1u;
    check(
        vkCreateFramebuffer(g_device, &fbInfo, nullptr, &g_orionLodFramebuffer),
        "orion lod framebuffer failed");

    g_orionLodWidth = w;
    g_orionLodHeight = h;

    RTLog("[ORION-LOD] Phase1 统一光栅就绪 " + std::to_string(w) + "x" +
          std::to_string(h) + " (SSBO 5分区池=" +
          std::to_string(ORION_LOD_POOL_BYTES / (1024ull * 1024ull)) +
          "MB / 8B Quad)");
  }

  updateOrionLodRtDescriptorsIfNeeded(true);
}

static uint32_t g_lodLastRenderedSlices = 0u;

void recordOrionLodPass(VkCommandBuffer cmd) {
  resetFarVoxelRtFrameFlag();
  if constexpr (kORION_LOD_PURE_BRICK_RT) {
    if (cmd == VK_NULL_HANDLE || !orionBuiltinLodActive() ||
        g_orionLodColorImage == VK_NULL_HANDLE ||
        g_orionLodNormalMatImage == VK_NULL_HANDLE ||
        g_orionLodDepthOutImage == VK_NULL_HANDLE || g_orionLodWidth == 0u ||
        g_orionLodHeight == 0u) {
      g_lodLastRenderedSlices = 0u;
      return;
    }
    updateOrionLodRtDescriptorsIfNeeded(true);
  } else {
    if (cmd == VK_NULL_HANDLE || !orionBuiltinLodActive() ||
        g_orionLodFramebuffer == VK_NULL_HANDLE ||
        g_orionLodQuadBuffer == VK_NULL_HANDLE || g_orionLodWidth == 0u ||
        g_orionLodHeight == 0u) {
      g_lodLastRenderedSlices = 0u;
      return;
    }
    updateOrionLodRtDescriptorsIfNeeded(true);
    if (g_orionLodBoundAtlasView != g_voxyAtlasView ||
        g_orionLodBoundAtlasGeneration != g_voxyAtlasGeneration) {
      FGDeviceWaitIdle(g_device);
      refreshOrionLodPipelineDescriptorSet(g_voxyAtlasView);
    }
  }

  ++g_lodRenderFrame;
  static uint64_t s_lodCpuTopoVer = 1u;
  const uint64_t curEpoch = g_lodEpoch.load();
  if constexpr (!kORION_LOD_PURE_BRICK_RT) {
    if (g_renderedEpoch != curEpoch) {
      for (const auto &kv : g_gpuColumns) {
        retireColumnSlices(kv.second, g_lodRenderFrame);
      }
      g_gpuColumns.clear();
      g_renderedEpoch = curEpoch;
      g_orionLodShadowMeshDirty = true;
      ++s_lodCpuTopoVer;
    }

    while (!g_retiredQuadRanges.empty() &&
           g_retiredQuadRanges.front().retireAfterFrame <= g_lodRenderFrame) {
      const RetiredQuadRange r = g_retiredQuadRanges.front();
      g_retiredQuadRanges.pop_front();
      if (r.lod >= 0 && r.lod < static_cast<int32_t>(ORION_LOD_MAX_LEVELS)) {
        g_levelAllocs[r.lod].freeRange(r.offset, r.count);
      }
    }
  } else {
    g_renderedEpoch = curEpoch;
  }

  const double camX = g_lodCamX.load();
  const double camY = g_lodCamY.load();
  const double camZ = g_lodCamZ.load();
  const int32_t maxDistChunks = g_lodMaxDistanceChunks.load();
  const int32_t vanillaRd = g_lodVanillaRd.load();
  const float outerRadiusBlocks =
      static_cast<float>(std::max(32, maxDistChunks) * 16);
  const float vanillaBlocks = static_cast<float>(std::max(4, vanillaRd) * 16);
  constexpr double kDhUnitBlocks[5] = {64.0, 128.0, 192.0, 256.0, 320.0};
  constexpr double kDhQuadBase[5] = {2.0, 2.0, 2.0, 2.2, 2.2};
  const int32_t qIdx = std::clamp(g_lodQuality.load(), 0, 4);
  const double dhUnit =
      std::max(kDhUnitBlocks[qIdx], static_cast<double>(vanillaBlocks) + 32.0);
  const uint32_t ringIdx =
      static_cast<uint32_t>(g_lodRenderFrame % ORION_LOD_STAGING_FRAMES);

  // 2026-12-23 (§127): 纯 Brick RT 模式在下方直接返回、从不绘制旧 Quad 缓冲，
  // 跳过已废弃的旧 Quad 列排序/拷贝/阻塞锁路径（0 视觉变化）。
  if constexpr (!kORION_LOD_PURE_BRICK_RT) {
  auto ringMaxForLevel = [&](int32_t lod) -> double {
    if (lod >= 4) {
      return static_cast<double>(outerRadiusBlocks);
    }
    return std::min<double>(static_cast<double>(outerRadiusBlocks),
                            dhUnit * std::pow(kDhQuadBase[qIdx], lod + 1) +
                                64.0 * static_cast<double>(kXzStep[lod]));
  };

  // 2. 分帧上传就绪的 8B Quad 列（粗到细 + 由近到远，零卡顿）
  uint8_t *stagingPtr =
      static_cast<uint8_t *>(g_orionLodStagingMapped[ringIdx]);
  VkBuffer stagingBuf = g_orionLodStagingBuffer[ringIdx];
  static std::vector<PendingColumnUpload> toUpload;
  static std::vector<RankedColumn> ranked;
  toUpload.clear();

  if (stagingPtr != nullptr) {
    std::unique_lock<std::mutex> ql(g_lodQueueMutex, std::try_to_lock);
    if (ql.owns_lock() && !g_pendingQuadColumns.empty()) {
      ranked.clear();
      ranked.reserve(g_pendingQuadColumns.size());
      bool hasOversizedColumn = false;
      for (const auto &kv : g_pendingQuadColumns) {
        if (kv.second.epoch != curEpoch) {
          continue;
        }
        hasOversizedColumn |= kv.second.quadBytes.size() > ORION_LOD_FRAME_UPLOAD_CAP;
        const int32_t lod = std::clamp(
            kv.first.lod, 0, static_cast<int32_t>(ORION_LOD_MAX_LEVELS - 1u));
        const double colBlocks =
            static_cast<double>(ORION_LOD_SLICE_DIM * kXzStep[lod]);
        const double cx = (static_cast<double>(kv.first.cx) + 0.5) * colBlocks;
        const double cz = (static_cast<double>(kv.first.cz) + 0.5) * colBlocks;
        const double dSq =
            (cx - camX) * (cx - camX) + (cz - camZ) * (cz - camZ);
        ranked.push_back({dSq, kv.first});
      }
      rankUploadColumns(ranked, hasOversizedColumn);

      VkDeviceSize usedBytes = 0u;
      for (size_t i = 0u; i < ranked.size() &&
                          toUpload.size() < ORION_LOD_MAX_COLUMNS_PER_FRAME;
           ++i) {
        auto it = g_pendingQuadColumns.find(ranked[i].second);
        if (it == g_pendingQuadColumns.end()) {
          continue;
        }
        const VkDeviceSize bytes =
            static_cast<VkDeviceSize>(it->second.quadBytes.size());
        if (bytes > ORION_LOD_FRAME_UPLOAD_CAP) {
          g_pendingQuadColumns.erase(it);
          continue;
        }
        if (usedBytes + bytes > ORION_LOD_FRAME_UPLOAD_CAP &&
            !toUpload.empty()) {
          break;
        }
        toUpload.push_back(std::move(it->second));
        g_pendingQuadColumns.erase(it);
        usedBytes += bytes;
      }
      g_pendingQuadCount.store(
          static_cast<int32_t>(g_pendingQuadColumns.size()),
          std::memory_order_relaxed);
    }
  }

  uint32_t retiringQuads[ORION_LOD_MAX_LEVELS]{};
  for (const auto &r : g_retiredQuadRanges) {
    if (r.lod >= 0 && r.lod < static_cast<int32_t>(ORION_LOD_MAX_LEVELS)) {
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
  bool uploadedInShadowRange = false;
  // 2026-12-13 R9-3a: 收紧阴影脏标记触发半径至 ±320m（320..640m 由 240 帧周期刷新覆盖），
  // 避免远端列上载反复触发 4.45ms 同级阴影重建。回退：置 kOrionLodShadowThrottleR9Opt = false。
  constexpr bool kOrionLodShadowThrottleR9Opt = true;
  const double shadowDirtyRadius =
      kOrionLodShadowThrottleR9Opt
          ? 320.0
          : (static_cast<double>(ORION_LOD_SHADOW_HALF_EXTENT) + 128.0);
  auto colOverlapsShadow = [&](const ColumnKey &k) -> bool {
    if (k.lod < 0 || k.lod >= static_cast<int32_t>(ORION_LOD_MAX_LEVELS)) {
      return false;
    }
    const double colBlocks =
        static_cast<double>(ORION_LOD_SLICE_DIM * kXzStep[k.lod]);
    const double cMinX = static_cast<double>(k.cx) * colBlocks;
    const double cMaxX = cMinX + colBlocks;
    const double cMinZ = static_cast<double>(k.cz) * colBlocks;
    const double cMaxZ = cMinZ + colBlocks;
    return cMaxX >= camX - shadowDirtyRadius &&
           cMinX <= camX + shadowDirtyRadius &&
           cMaxZ >= camZ - shadowDirtyRadius &&
           cMinZ <= camZ + shadowDirtyRadius;
  };

  for (auto &col : toUpload) {
    if (col.epoch != curEpoch || col.key.lod < 0 ||
        col.key.lod >= static_cast<int32_t>(ORION_LOD_MAX_LEVELS)) {
      continue;
    }
    uint32_t totalColQuads = 0u;
    for (const auto &s : col.slices) {
      totalColQuads += s.opaqueQuads + s.waterQuads;
    }

    // 先淘汰旧版本（延迟 6 帧回收），再分配新范围
    auto oldIt = g_gpuColumns.find(col.key);
    if (oldIt != g_gpuColumns.end()) {
      if (colOverlapsShadow(col.key)) {
        uploadedInShadowRange = true;
      }
      retireColumnSlices(oldIt->second, g_lodRenderFrame);
      g_gpuColumns.erase(oldIt);
    }

    if (totalColQuads == 0u || col.quadBytes.empty()) {
      GpuColumnResident emptyCol{};
      emptyCol.key = col.key;
      emptyCol.lastUsedFrame = g_lodRenderFrame;
      g_gpuColumns[col.key] = std::move(emptyCol);
      continue;
    }

    LevelAllocator &alloc = g_levelAllocs[col.key.lod];
    uint32_t baseQuadOff = 0u;
    if (!alloc.allocate(totalColQuads, baseQuadOff)) {
      if (retiringQuads[col.key.lod] < totalColQuads * 2u) {
        retiringQuads[col.key.lod] += evictFurthestColumnsForLevel(
            col.key.lod, totalColQuads, g_lodRenderFrame, camX, camZ,
            ringMaxForLevel(col.key.lod), evictedThisFrame);
      }
      if (!alloc.allocate(totalColQuads, baseQuadOff)) {
        retryUploads.push_back(std::move(col));
        continue;
      }
    }

    const VkDeviceSize byteSize =
        static_cast<VkDeviceSize>(totalColQuads) * ORION_LOD_QUAD_BYTES;
    if (byteSize > col.quadBytes.size()) {
      alloc.freeRange(baseQuadOff, totalColQuads);
      continue;
    }
    if (stagingOffset + byteSize > ORION_LOD_FRAME_UPLOAD_CAP) {
      alloc.freeRange(baseQuadOff, totalColQuads);
      retryUploads.push_back(std::move(col));
      continue;
    }

    std::memcpy(stagingPtr + stagingOffset, col.quadBytes.data(),
                static_cast<size_t>(byteSize));
    VkBufferCopy cp{};
    cp.srcOffset = stagingOffset;
    cp.dstOffset =
        static_cast<VkDeviceSize>(baseQuadOff) * ORION_LOD_QUAD_BYTES;
    cp.size = byteSize;
    copies.push_back(cp);
    stagingOffset += byteSize;

    GpuColumnResident res{};
    res.key = col.key;
    res.lastUsedFrame = g_lodRenderFrame;
    uint32_t runningOff = baseQuadOff;
    for (const auto &s : col.slices) {
      const uint32_t sc = s.opaqueQuads + s.waterQuads;
      if (sc == 0u) {
        continue;
      }
      res.slices.push_back({s.ty, runningOff, sc, s.opaqueQuads, s.waterQuads,
                            s.opaqueBuckets, s.waterBuckets});
      runningOff += sc;
    }
    g_gpuColumns[col.key] = std::move(res);
    if (colOverlapsShadow(col.key)) {
      uploadedInShadowRange = true;
    }
  }

  if (!retryUploads.empty() || !evictedThisFrame.empty()) {
    std::lock_guard<std::mutex> ql(g_lodQueueMutex);
    if (g_lodEpoch.load() == curEpoch) {
      for (auto &r : retryUploads) {
        if (g_pendingQuadColumns.find(r.key) == g_pendingQuadColumns.end()) {
          g_pendingQuadColumns[r.key] = std::move(r);
        }
      }
    }
    for (int64_t ek : evictedThisFrame) {
      if (g_evictedColKeys.size() < 32768u) {
        g_evictedColKeys.push_back(ek);
      }
    }
    g_pendingQuadCount.store(static_cast<int32_t>(g_pendingQuadColumns.size()),
                             std::memory_order_relaxed);
  }

  if (!toUpload.empty() || !evictedThisFrame.empty()) {
    ++s_lodCpuTopoVer;
  }

  if (!copies.empty()) {
    if (uploadedInShadowRange) {
      g_orionLodShadowMeshDirty = true;
    }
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
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0u, 0u, nullptr,
                         1u, &bb, 0u, nullptr);
  }
  } // !kORION_LOD_PURE_BRICK_RT

  // 2.5. 单一事实源：直接从真正进入主射线 g_tlas 的地形区块（而非含剔除段的 g_sectionBLAS）
  //      生成 128x128 占用掩码，并对纯 Brick RT 做 1 区块内缩（保留最外 1 圈原版边界后的 L0 兜底），
  //      彻底消除近场与 LOD 之间的 1 区块空缺环。
  const int32_t maskCenterCx = static_cast<int32_t>(std::floor(camX / 16.0));
  const int32_t maskCenterCz = static_cast<int32_t>(std::floor(camZ / 16.0));
  {
    std::lock_guard<std::mutex> ml(g_lodMaskMutex);
    static uint64_t s_lastTlasTopologyVersion = 0u;
    static uint64_t s_lastPrimaryChunksVer = 0u;
    const uint64_t curTopoVer =
        g_sectionBlasTopologyVersion.load(std::memory_order_relaxed);
    const uint64_t curPrimaryVer =
        g_tlasPrimaryChunksVersion.load(std::memory_order_acquire);
    const size_t tlasCount = g_sectionBLAS.size();
    const bool needMaskScan =
        !g_tlasMaskCenterInit || maskCenterCx != g_lodMaskCenterCx ||
        maskCenterCz != g_lodMaskCenterCz ||
        tlasCount != g_lastTlasSectionCount || g_tlasAnyTransitioning ||
        curTopoVer != s_lastTlasTopologyVersion ||
        curPrimaryVer != s_lastPrimaryChunksVer ||
        (g_lodRenderFrame & 63u) == 0u;
    if (needMaskScan) {
      if (!g_tlasMaskCenterInit ||
          std::abs(maskCenterCx - g_lodMaskCenterCx) > 32 ||
          std::abs(maskCenterCz - g_lodMaskCenterCz) > 32) {
        g_tlasChunkAge.fill(0u);
      }
      g_tlasPresentScratch.fill(0u);
      float maxOccChunkDist = 0.0f;
      if (curPrimaryVer > 0u) {
        std::lock_guard<std::mutex> pLock(g_tlasPrimaryChunksMutex);
        for (uint64_t packed : g_tlasPrimaryTerrainChunkKeys) {
          const int32_t scx = static_cast<int32_t>(packed >> 32u);
          const int32_t scz = static_cast<int32_t>(packed & 0xFFFFFFFFull);
          if (std::abs(scx - maskCenterCx) <= 63 &&
              std::abs(scz - maskCenterCz) <= 63) {
            g_tlasPresentScratch[((scz & 127) << 7) | (scx & 127)] = 1u;
            const float cdx = static_cast<float>(scx - maskCenterCx);
            const float cdz = static_cast<float>(scz - maskCenterCz);
            maxOccChunkDist =
                std::max(maxOccChunkDist, std::sqrt(cdx * cdx + cdz * cdz));
          }
        }
      } else {
        for (const auto &kv : g_sectionBLAS) {
          const RTSectionAS &sec = kv.second;
          const uint64_t classBits = sec.sectionKey & ~SPATIAL_SECTION_KEY_MASK;
          const bool isStaticTerrainClass =
              classBits == 0ull || classBits == SECTION_AS_CLASS_OPAQUE ||
              classBits == SECTION_AS_CLASS_OMM ||
              classBits == SECTION_AS_CLASS_ALPHA ||
              classBits == SECTION_AS_CLASS_WATER ||
              classBits == SECTION_AS_CLASS_OMM_LEAVES;
          if (sec.blas == VK_NULL_HANDLE ||
              (sec.activeTriangleCount == 0u && sec.triangleCount == 0u) ||
              !isStaticTerrainClass || isDynamicSpatialKey(sec.sectionKey) ||
              (sec.sectionKey & VOXY_LOD_RESERVED_Y) == VOXY_LOD_RESERVED_Y ||
              sectionRoleOf(sec) != SECTION_ROLE_TERRAIN) {
            continue;
          }
          const uint64_t spatialKey = sec.sectionKey & SPATIAL_SECTION_KEY_MASK;
          const int32_t scx = sectionKeyColumnX(spatialKey);
          const int32_t scz = sectionKeyColumnZ(spatialKey);
          if (std::abs(scx - maskCenterCx) <= 63 &&
              std::abs(scz - maskCenterCz) <= 63) {
            g_tlasPresentScratch[((scz & 127) << 7) | (scx & 127)] = 1u;
            const float cdx = static_cast<float>(scx - maskCenterCx);
            const float cdz = static_cast<float>(scz - maskCenterCz);
            maxOccChunkDist =
                std::max(maxOccChunkDist, std::sqrt(cdx * cdx + cdz * cdz));
          }
        }
      }
      g_lodMaskMaxDistBlocks = maxOccChunkDist * 16.0f + 48.0f;

      // 纯 Brick RT 1 区块内缩：仅当 4 邻域均在主射线 g_tlas 内才剔除 L0，
      // 最外 1 圈保留 L0 兜底（前景原版 RT 永远 100% 优先覆盖，杜绝边界空缺区块）。
      if constexpr (kORION_LOD_PURE_BRICK_RT) {
        static std::array<uint8_t, ORION_LOD_MASK_BYTES> s_erodedScratch{};
        s_erodedScratch.fill(0u);
        for (int32_t dz = -62; dz <= 62; ++dz) {
          const int32_t cz = maskCenterCz + dz;
          const uint32_t rowC = static_cast<uint32_t>(cz & 127) << 7u;
          const uint32_t rowN = static_cast<uint32_t>((cz - 1) & 127) << 7u;
          const uint32_t rowS = static_cast<uint32_t>((cz + 1) & 127) << 7u;
          for (int32_t dx = -62; dx <= 62; ++dx) {
            const int32_t cx = maskCenterCx + dx;
            const uint32_t cIdx = rowC | static_cast<uint32_t>(cx & 127);
            if (g_tlasPresentScratch[cIdx] == 0u) {
              continue;
            }
            const uint32_t xW = static_cast<uint32_t>((cx - 1) & 127);
            const uint32_t xE = static_cast<uint32_t>((cx + 1) & 127);
            const uint32_t xC = static_cast<uint32_t>(cx & 127);
            if (g_tlasPresentScratch[rowC | xW] != 0u &&
                g_tlasPresentScratch[rowC | xE] != 0u &&
                g_tlasPresentScratch[rowN | xC] != 0u &&
                g_tlasPresentScratch[rowS | xC] != 0u) {
              s_erodedScratch[cIdx] = 1u;
            }
          }
        }
        g_tlasPresentScratch = s_erodedScratch;
      }

      bool maskChanged = !g_lodMaskInitialized || !g_tlasMaskCenterInit ||
                         maskCenterCx != g_lodMaskCenterCx ||
                         maskCenterCz != g_lodMaskCenterCz;
      bool anyTransitioning = false;
      uint32_t maskedChunks = 0u;
      for (size_t i = 0u; i < ORION_LOD_MASK_BYTES; ++i) {
        if (g_tlasPresentScratch[i] != 0u) {
          if (g_tlasChunkAge[i] < 2u) {
            ++g_tlasChunkAge[i];
            anyTransitioning = true;
          }
        } else {
          g_tlasChunkAge[i] = 0u;
        }
        const uint8_t nextVal = (g_tlasChunkAge[i] >= 2u) ? 1u : 0u;
        maskedChunks += nextVal;
        if (g_lodMaskShadow[i] != nextVal) {
          g_lodMaskShadow[i] = nextVal;
          maskChanged = true;
        }
      }
      static bool s_loggedNonZeroMask = false;
      if (!s_loggedNonZeroMask && maskedChunks > 0u) {
        s_loggedNonZeroMask = true;
        RTLog("[ORION-LOD] TLAS occupancy mask active: maskedChunks=" +
              std::to_string(maskedChunks));
      }
      g_lodMaskCenterCx = maskCenterCx;
      g_lodMaskCenterCz = maskCenterCz;
      g_tlasMaskCenterInit = true;
      g_lodMaskInitialized = true;
      g_lastTlasSectionCount = tlasCount;
      s_lastTlasTopologyVersion = curTopoVer;
      s_lastPrimaryChunksVer = curPrimaryVer;
      g_tlasAnyTransitioning = anyTransitioning;
      if (maskChanged) {
        g_lodMaskDirty = true;
        ++s_lodCpuTopoVer;
      }
    }

    void *maskMapped = g_orionLodMaskStagingMapped[ringIdx];
    VkBuffer maskStagingBuf = g_orionLodMaskStagingBuffer[ringIdx];
    if (g_lodMaskDirty && maskMapped != nullptr &&
        maskStagingBuf != VK_NULL_HANDLE) {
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
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                           nullptr, 1u, &toDst);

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
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0u, 0u,
                           nullptr, 0u, nullptr, 1u, &toRead);
    }
  }

  // 2.5 Far-Field Voxel RT (Phase 1.5 + Phase 2): 硬件 Brick AABB TLAS + 64-bit Bitmask DDA
  // 直接输出带 16x16 真纹理与近场+远场精确太阳阴影的 G-buffer，并同步供主 RT (binding 112..117) 消费；
  // 启动首帧若尚未有任何 BLAS 就绪则自动降级走下方既有光栅管线，零黑帧。
  if constexpr (kORION_LOD_BRICK_RT_PHASE1) {
    if (recordFarVoxelRtPass(
            cmd, g_orionLodWidth, g_orionLodHeight, camX, camY, camZ,
            outerRadiusBlocks, vanillaBlocks, qIdx, g_lodMaskShadow.data(),
            g_lodMaskCenterCx, g_lodMaskCenterCz, g_lodMaskInitialized,
            g_orionLodColorImage, g_orionLodColorView,
            g_orionLodNormalMatImage, g_orionLodNormalMatView,
            g_orionLodDepthOutImage, g_orionLodDepthOutView, g_voxyAtlasView,
            g_orionLodFallbackAtlasView, g_orionLodAtlasSampler)) {
      g_lodLastRenderedSlices = 1u;
      return;
    }
    if constexpr (kORION_LOD_PURE_BRICK_RT) {
      // 首帧尚无任何 BLAS 就绪：清零 3 张 G-buffer 并切回 GENERAL，零旧光栅回落依赖
      VkImage imgs[3] = {g_orionLodColorImage, g_orionLodNormalMatImage,
                         g_orionLodDepthOutImage};
      VkImageMemoryBarrier toClear[3]{};
      for (uint32_t i = 0u; i < 3u; ++i) {
        toClear[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toClear[i].srcAccessMask =
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        toClear[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toClear[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toClear[i].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toClear[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toClear[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toClear[i].image = imgs[i];
        toClear[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                       1u};
      }
      vkCmdPipelineBarrier(cmd,
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                           nullptr, 3u, toClear);

      VkClearColorValue zeroClear{};
      VkImageSubresourceRange subRange{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                       1u};
      for (uint32_t i = 0u; i < 3u; ++i) {
        vkCmdClearColorImage(cmd, imgs[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             &zeroClear, 1u, &subRange);
      }

      VkImageMemoryBarrier toGen[3]{};
      for (uint32_t i = 0u; i < 3u; ++i) {
        toGen[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toGen[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toGen[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        toGen[i].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toGen[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toGen[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toGen[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toGen[i].image = imgs[i];
        toGen[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      }
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0u, 0u, nullptr, 0u, nullptr, 3u, toGen);
      g_lodLastRenderedSlices = 0u;
      return;
    }
  }

  // 3. 严格不相交 DH 四叉树遍历（自顶向下 L4->L0，绝对零重叠/零闪烁）
  // 2026-12-13 R8-4: CPU MDI/Slice/CullMeta 稳态缓存（相机位姿+拓扑+掩码未变时跳过
  // 5000+ 切片四叉树遍历、视锥/面桶裁剪与 4 路 std::sort，直接 memcpy 进本帧 ring 槽，
  // GPU Hi-Z 遮挡剔除仍逐帧执行）。回退：置 kOrionLodCpuDrawCacheOpt = false。
  constexpr bool kOrionLodCpuDrawCacheOpt = true;
  const bool hasSolidPipeline = (g_orionLodSolidPipeline != VK_NULL_HANDLE);
  const bool hizPipesReady = kOrionLodHiZCullOpt &&
                             g_lodMultiDrawLimit > 0u &&
                             ensureOrionLodHiZPipelines();

  struct IndirectRange {
    uint32_t first = 0u;
    uint32_t count = 0u;
  };
  struct LodCpuDrawCache {
    bool valid = false;
    uint64_t epoch = 0u;
    uint64_t topoVer = 0u;
    uint64_t buildFrame = 0u;
    int32_t vanillaRd = 0;
    int32_t qIdx = 0;
    float outerRadius = 0.0f;
    bool hasSolid = false;
    bool hizReady = false;
    float viewInverse[16]{};
    float projDiagX = 0.0f;
    float projDiagY = 0.0f;
    IndirectRange drawRanges[4]{};
    uint32_t sliceIdx = 0u;
    uint32_t commandIdx = 0u;
    uint64_t totalQuads = 0u;
    uint64_t drawnQuads = 0u;
    std::vector<OrionLodSliceMeta> sliceMeta;
    std::vector<OrionLodSliceCullMeta> cullMeta;
    std::vector<VkDrawIndexedIndirectCommand> commands;
  };
  static LodCpuDrawCache s_lodCpuCache;

  OrionLodSliceMeta *sliceOut =
      static_cast<OrionLodSliceMeta *>(g_orionLodSliceTableMapped[ringIdx]);
  auto *commands = (sliceOut != nullptr && g_lodMultiDrawLimit > 0u)
      ? reinterpret_cast<VkDrawIndexedIndirectCommand *>(
            reinterpret_cast<uint8_t *>(sliceOut) + kLodMetaBytes)
      : nullptr;
  auto *cullMeta = hizPipesReady
      ? static_cast<OrionLodSliceCullMeta *>(g_orionLodHiZMetaMapped[ringIdx])
      : nullptr;

  bool cpuCacheHit = false;
  if constexpr (kOrionLodCpuDrawCacheOpt) {
    if (s_lodCpuCache.valid && sliceOut != nullptr && commands != nullptr &&
        g_cameraUboMapped != nullptr &&
        s_lodCpuCache.epoch == curEpoch &&
        s_lodCpuCache.topoVer == s_lodCpuTopoVer &&
        s_lodCpuCache.vanillaRd == vanillaRd &&
        s_lodCpuCache.qIdx == qIdx &&
        s_lodCpuCache.outerRadius == outerRadiusBlocks &&
        s_lodCpuCache.hasSolid == hasSolidPipeline &&
        s_lodCpuCache.hizReady == hizPipesReady &&
        (g_lodRenderFrame - s_lodCpuCache.buildFrame) < 64u) {
      const CameraUBO *ubo = static_cast<const CameraUBO *>(g_cameraUboMapped);
      bool poseMatch =
          std::abs(ubo->projInverse[0] - s_lodCpuCache.projDiagX) < 1.0e-4f &&
          std::abs(ubo->projInverse[5] - s_lodCpuCache.projDiagY) < 1.0e-4f;
      if (poseMatch) {
        for (int m = 0; m < 16; ++m) {
          if (std::abs(ubo->viewInverse[m] - s_lodCpuCache.viewInverse[m]) >
              1.0e-4f) {
            poseMatch = false;
            break;
          }
        }
      }
      if (poseMatch) {
        cpuCacheHit = true;
      }
    }
  }

  struct SliceDraw {
    double distSq;
    int32_t lod;
    float originX;
    float originY;
    float originZ;
    uint32_t firstQuad;
    uint32_t quadCount;
    float bMinX = 0.0f;
    float bMinY = 0.0f;
    float bMinZ = 0.0f;
    float bMaxX = 0.0f;
    float bMaxY = 0.0f;
    float bMaxZ = 0.0f;
    bool hizEligible = false;
    uint32_t runOffset[3]{};
    uint32_t runCount[3]{};
    uint8_t numRuns = 0u;
  };
  static std::vector<SliceDraw> opaqueCutoutDraws;
  static std::vector<SliceDraw> opaqueSolidDraws;
  static std::vector<SliceDraw> waterCutoutDraws;
  static std::vector<SliceDraw> waterSolidDraws;

  IndirectRange drawRanges[4]{};
  uint32_t sliceIdx = 0u;
  uint32_t commandIdx = 0u;
  uint64_t totalQuads = 0u;
  uint64_t drawnQuads = 0u;
  bool usedDirectFallback = false;
  bool hasAnyDraws = false;

  const float innerFullSkipRadius = std::max(0.0f, vanillaBlocks - 64.0f);
  const float minWorldY = static_cast<float>(g_lodMinY.load());
  const float maxWorldY = static_cast<float>(g_lodMaxY.load());
  const float lodSnapCamX =
      std::floor(static_cast<float>(camX) / 16.0f) * 16.0f + 8.0f;
  const float lodSnapCamZ =
      std::floor(static_cast<float>(camZ) / 16.0f) * 16.0f + 8.0f;

  const double dhLogBase = std::log(kDhQuadBase[qIdx]);
  auto dhExpectedLod = [&](double distBlocks) -> int32_t {
    if (distBlocks < dhUnit)
      return 0;
    const int32_t raw = static_cast<int32_t>(
        std::floor(std::log(distBlocks / dhUnit) / dhLogBase));
    return std::clamp(raw, 0, static_cast<int32_t>(ORION_LOD_MAX_LEVELS - 1u));
  };

  struct ReadyEntry {
    ColumnKey key;
    uint32_t gen;
    uint8_t val;
  };
  static std::vector<ReadyEntry> readyTable;
  static uint32_t readyGen = 0u;
  const size_t neededReady = std::max<size_t>(32768u, g_gpuColumns.size() * 4u);
  size_t readyCap = 32768u;
  while (readyCap < neededReady)
    readyCap <<= 1u;
  if (readyTable.size() != readyCap) {
    readyTable.assign(readyCap, ReadyEntry{});
    readyGen = 1u;
  } else {
    ++readyGen;
    if (readyGen == 0u) {
      std::fill(readyTable.begin(), readyTable.end(), ReadyEntry{});
      readyGen = 1u;
    }
  }
  const size_t readyMask = readyCap - 1u;
  const uint32_t curReadyGen = readyGen;
  auto readyFind = [&](const ColumnKey &k, uint8_t &outVal) -> bool {
    size_t idx = ColumnKeyHash{}(k)&readyMask;
    while (readyTable[idx].gen == curReadyGen) {
      if (readyTable[idx].key == k) {
        outVal = readyTable[idx].val;
        return true;
      }
      idx = (idx + 1u) & readyMask;
    }
    return false;
  };
  auto readyInsert = [&](const ColumnKey &k, uint8_t v) {
    size_t idx = ColumnKeyHash{}(k)&readyMask;
    while (readyTable[idx].gen == curReadyGen) {
      if (readyTable[idx].key == k) {
        readyTable[idx].val = v;
        return;
      }
      idx = (idx + 1u) & readyMask;
    }
    readyTable[idx] = ReadyEntry{k, curReadyGen, v};
  };

  auto hasRenderableTree = [&](auto &selfRef, int32_t lod, int32_t cx,
                               int32_t cz) -> bool {
    const ColumnKey key{lod, cx, cz};
    uint8_t cachedVal = 0u;
    if (readyFind(key, cachedVal)) {
      return cachedVal != 0u;
    }
    if (lod == 0 && innerFullSkipRadius > 0.0f) {
      const float cBlocks = static_cast<float>(ORION_LOD_SLICE_DIM);
      const float cMinX = static_cast<float>(cx) * cBlocks;
      const float cMinZ = static_cast<float>(cz) * cBlocks;
      const float cMaxX = cMinX + cBlocks;
      const float cMaxZ = cMinZ + cBlocks;
      const float cFarDx = std::max(std::abs(cMinX - static_cast<float>(camX)),
                                    std::abs(cMaxX - static_cast<float>(camX)));
      const float cFarDz = std::max(std::abs(cMinZ - static_cast<float>(camZ)),
                                    std::abs(cMaxZ - static_cast<float>(camZ)));
      if (cFarDx * cFarDx + cFarDz * cFarDz <
          innerFullSkipRadius * innerFullSkipRadius) {
        readyInsert(key, 1u);
        return true;
      }
    }
    if (g_gpuColumns.find(key) != g_gpuColumns.end()) {
      readyInsert(key, 1u);
      return true;
    }
    bool ok = false;
    if (lod > 0) {
      ok = selfRef(selfRef, lod - 1, cx * 2, cz * 2) &&
           selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2) &&
           selfRef(selfRef, lod - 1, cx * 2, cz * 2 + 1) &&
           selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2 + 1);
    }
    readyInsert(key, ok ? 1u : 0u);
    return ok;
  };

  const double rootColBlocks =
      static_cast<double>(ORION_LOD_SLICE_DIM * kXzStep[4]); // 512.0
  const int32_t camRootX =
      static_cast<int32_t>(std::floor(camX / rootColBlocks));
  const int32_t camRootZ =
      static_cast<int32_t>(std::floor(camZ / rootColBlocks));
  const int32_t rootR =
      std::max(1, static_cast<int32_t>(std::ceil(
                      (static_cast<double>(outerRadiusBlocks) + rootColBlocks) /
                      rootColBlocks)));

  if (cpuCacheHit) {
    sliceIdx = s_lodCpuCache.sliceIdx;
    commandIdx = s_lodCpuCache.commandIdx;
    totalQuads = s_lodCpuCache.totalQuads;
    drawnQuads = s_lodCpuCache.drawnQuads;
    for (int i = 0; i < 4; ++i) {
      drawRanges[i] = s_lodCpuCache.drawRanges[i];
    }
    hasAnyDraws = (sliceIdx > 0u && commandIdx > 0u);
    if (hasAnyDraws) {
      std::memcpy(sliceOut, s_lodCpuCache.sliceMeta.data(),
                  sliceIdx * sizeof(OrionLodSliceMeta));
      if (cullMeta != nullptr && s_lodCpuCache.cullMeta.size() >= sliceIdx) {
        std::memcpy(cullMeta, s_lodCpuCache.cullMeta.data(),
                    sliceIdx * sizeof(OrionLodSliceCullMeta));
      }
      std::memcpy(commands, s_lodCpuCache.commands.data(),
                  commandIdx * sizeof(VkDrawIndexedIndirectCommand));
    }
  } else {
  FrustumPlane frustum[6]{};
  bool hasFrustum = false;
  if (g_cameraUboMapped != nullptr) {
    const CameraUBO *ubo = static_cast<const CameraUBO *>(g_cameraUboMapped);
    extractFrustumPlanes(ubo->viewProj, frustum);
    hasFrustum = true;
  }

  float cullCamX = static_cast<float>(camX);
  float cullCamY = static_cast<float>(camY);
  float cullCamZ = static_cast<float>(camZ);
  if (g_cameraUboMapped != nullptr) {
    const CameraUBO *ubo = static_cast<const CameraUBO *>(g_cameraUboMapped);
    cullCamX = ubo->viewInverse[12];
    cullCamY = ubo->viewInverse[13];
    cullCamZ = ubo->viewInverse[14];
  }

  auto buildVisibleRuns = [&](const SliceFaceBuckets &b, uint32_t totalQuadCount,
                              float ox, float oy, float oz, float xzStep,
                              float yStep, SliceDraw &sd) -> bool {
    if (totalQuadCount == 0u) {
      return false;
    }
    const float tMinX = ox + static_cast<float>(b.minBound[0]) * xzStep;
    const float tMinY = oy + static_cast<float>(b.minBound[1]) * yStep - 0.1f;
    const float tMinZ = oz + static_cast<float>(b.minBound[2]) * xzStep;
    const float tMaxX = ox + static_cast<float>(b.maxBound[0]) * xzStep;
    const float tMaxY = oy + static_cast<float>(b.maxBound[1]) * yStep;
    const float tMaxZ = oz + static_cast<float>(b.maxBound[2]) * xzStep;
    if (tMinX <= tMaxX && tMinY <= tMaxY && tMinZ <= tMaxZ) {
      sd.bMinX = tMinX;
      sd.bMinY = tMinY;
      sd.bMinZ = tMinZ;
      sd.bMaxX = tMaxX;
      sd.bMaxY = tMaxY;
      sd.bMaxZ = tMaxZ;
    } else {
      sd.bMinX = ox;
      sd.bMinY = oy;
      sd.bMinZ = oz;
      sd.bMaxX = ox + static_cast<float>(ORION_LOD_SLICE_DIM) * xzStep;
      sd.bMaxY = oy + static_cast<float>(ORION_LOD_SLICE_DIM) * yStep;
      sd.bMaxZ = oz + static_cast<float>(ORION_LOD_SLICE_DIM) * xzStep;
    }
    if (!kOrionLodFaceBucketCullOpt) {
      sd.numRuns = 1u;
      sd.runOffset[0] = 0u;
      sd.runCount[0] = totalQuadCount;
      return true;
    }
    if (hasFrustum &&
        !aabbInsideFrustum(frustum, tMinX, tMinY, tMinZ, tMaxX, tMaxY, tMaxZ)) {
      return false;
    }
    const bool visFace[6] = {
        cullCamX > ox + static_cast<float>(b.dirPlane[0]) * xzStep - 0.15f,
        cullCamX < ox + static_cast<float>(b.dirPlane[1]) * xzStep + 0.15f,
        cullCamY > oy + static_cast<float>(b.dirPlane[2]) * yStep - 0.25f,
        cullCamY < oy + static_cast<float>(b.dirPlane[3]) * yStep + 0.15f,
        cullCamZ > oz + static_cast<float>(b.dirPlane[4]) * xzStep - 0.15f,
        cullCamZ < oz + static_cast<float>(b.dirPlane[5]) * xzStep + 0.15f,
    };
    sd.numRuns = 0u;
    uint32_t quadCursor = 0u;
    for (uint32_t bi = 0u; bi < 6u; ++bi) {
      const uint32_t cnt = b.count[bi];
      if (cnt > 0u && visFace[kLodBucketToFace[bi]]) {
        if (sd.numRuns > 0u &&
            sd.runOffset[sd.numRuns - 1u] + sd.runCount[sd.numRuns - 1u] ==
                quadCursor) {
          sd.runCount[sd.numRuns - 1u] += cnt;
        } else if (sd.numRuns < 3u) {
          sd.runOffset[sd.numRuns] = quadCursor;
          sd.runCount[sd.numRuns] = cnt;
          ++sd.numRuns;
        }
      }
      quadCursor += cnt;
    }
    return sd.numRuns > 0u;
  };
  opaqueCutoutDraws.clear();
  opaqueSolidDraws.clear();
  waterCutoutDraws.clear();
  waterSolidDraws.clear();
  opaqueCutoutDraws.reserve(g_gpuColumns.size());
  opaqueSolidDraws.reserve(g_gpuColumns.size() * 2u);

  const float opaqueCutoutRadius =
      std::max(std::max(g_lodMaskMaxDistBlocks, vanillaBlocks + 64.0f), 240.0f);
  const float opaqueCutoutRadiusSq = opaqueCutoutRadius * opaqueCutoutRadius;
  const float waterCutoutRadius =
      std::max(g_lodMaskMaxDistBlocks, vanillaBlocks + 64.0f);
  const float waterCutoutRadiusSq = waterCutoutRadius * waterCutoutRadius;

  auto visitNode = [&](auto &selfRef, int32_t lod, int32_t cx,
                       int32_t cz) -> void {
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
    if (nearDistSq >
        (outerRadiusBlocks + colBlocks) * (outerRadiusBlocks + colBlocks)) {
      return;
    }

    const float farDx = std::max(std::abs(minX - static_cast<float>(camX)),
                                 std::abs(maxX - static_cast<float>(camX)));
    const float farDz = std::max(std::abs(minZ - static_cast<float>(camZ)),
                                 std::abs(maxZ - static_cast<float>(camZ)));
    const float farDistSq = farDx * farDx + farDz * farDz;
    if (farDistSq < innerFullSkipRadius * innerFullSkipRadius) {
      return;
    }

    if (hasFrustum && !aabbInsideFrustum(frustum, minX, minWorldY, minZ, maxX,
                                         maxWorldY, maxZ)) {
      return;
    }

    const float snapDx = std::clamp(lodSnapCamX, minX, maxX) - lodSnapCamX;
    const float snapDz = std::clamp(lodSnapCamZ, minZ, maxZ) - lodSnapCamZ;
    const int32_t expectedLod = dhExpectedLod(
        std::sqrt(static_cast<double>(snapDx * snapDx + snapDz * snapDz)));
    auto selfIt = g_gpuColumns.find(ColumnKey{lod, cx, cz});
    const bool selfResident = (selfIt != g_gpuColumns.end());

    if (lod > 0 && lod > expectedLod) {
      bool canSubdivide = !selfResident;
      if (selfResident) {
        canSubdivide =
            hasRenderableTree(hasRenderableTree, lod - 1, cx * 2, cz * 2) &&
            hasRenderableTree(hasRenderableTree, lod - 1, cx * 2 + 1, cz * 2) &&
            hasRenderableTree(hasRenderableTree, lod - 1, cx * 2, cz * 2 + 1) &&
            hasRenderableTree(hasRenderableTree, lod - 1, cx * 2 + 1,
                              cz * 2 + 1);
      }
      if (canSubdivide) {
        if (selfResident) {
          selfIt->second.lastUsedFrame = g_lodRenderFrame;
        }
        selfRef(selfRef, lod - 1, cx * 2, cz * 2);
        selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2);
        selfRef(selfRef, lod - 1, cx * 2, cz * 2 + 1);
        selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2 + 1);
        return;
      }
    }

    if (selfResident) {
      GpuColumnResident &col = selfIt->second;
      col.lastUsedFrame = g_lodRenderFrame;
      if (col.slices.empty()) {
        return;
      }
      // 2026-12-13 R3-3: 位精确掩码列剔除 + Early-Z 晋升（仅对近处 LOD0/LOD1）。
      constexpr bool kOrionLodMaskColumnCullOpt = true;
      bool columnHasZeroRtOverlap = false;
      if (kOrionLodMaskColumnCullOpt && g_lodMaskInitialized && lod <= 1) {
        const int32_t colChunks = 2 << lod;
        const int32_t chunkX0 = cx * colChunks;
        const int32_t chunkZ0 = cz * colChunks;
        bool allMasked = true;
        bool anyMasked = false;
        for (int32_t tcz = chunkZ0 - 1; tcz <= chunkZ0 + colChunks; ++tcz) {
          for (int32_t tcx = chunkX0 - 1; tcx <= chunkX0 + colChunks; ++tcx) {
            const bool inMask = (std::abs(tcx - maskCenterCx) <= 63 &&
                                 std::abs(tcz - maskCenterCz) <= 63);
            const uint8_t occ =
                inMask
                    ? g_lodMaskShadow[((tcz & 127) << 7) | (tcx & 127)]
                    : 0u;
            if (occ == 0u) {
              allMasked = false;
            } else {
              anyMasked = true;
            }
          }
        }
        if (allMasked) {
          return;
        }
        columnHasZeroRtOverlap = !anyMasked;
      }
      const double centerX = 0.5 * (minX + maxX) - camX;
      const double centerZ = 0.5 * (minZ + maxZ) - camZ;
      for (const auto &s : col.slices) {
        const float minY = static_cast<float>(s.ty) * sliceHeight;
        const float maxY = minY + sliceHeight;
        if (hasFrustum &&
            !aabbInsideFrustum(frustum, minX, minY, minZ, maxX, maxY, maxZ)) {
          continue;
        }
        const double centerY = 0.5 * (minY + maxY) - camY;
        const double distSq =
            centerX * centerX + centerY * centerY + centerZ * centerZ;
        if (s.opaqueQuads > 0u) {
          SliceDraw sd{distSq, lod,          minX,         minY,
                       minZ,   s.quadOffset, s.opaqueQuads};
          if (buildVisibleRuns(s.opaqueBuckets, s.opaqueQuads, minX, minY, minZ,
                               xzStep, yStep, sd)) {
            const bool opaqueNeedsCutout =
                !hasSolidPipeline || (nearDistSq <= 220.0f * 220.0f) ||
                (!columnHasZeroRtOverlap && nearDistSq <= opaqueCutoutRadiusSq);
            sd.hizEligible = (nearDistSq >= 80.0f * 80.0f);
            if (opaqueNeedsCutout) {
              opaqueCutoutDraws.push_back(sd);
            } else {
              opaqueSolidDraws.push_back(sd);
            }
          }
        }
        if (s.waterQuads > 0u) {
          SliceDraw sd{distSq,      lod,  minX,
                       minY,        minZ, s.quadOffset + s.opaqueQuads,
                       s.waterQuads};
          if (buildVisibleRuns(s.waterBuckets, s.waterQuads, minX, minY, minZ,
                               xzStep, yStep, sd)) {
            const bool waterNeedsCutout =
                !hasSolidPipeline ||
                (!columnHasZeroRtOverlap && nearDistSq <= waterCutoutRadiusSq);
            sd.hizEligible = (nearDistSq >= 80.0f * 80.0f);
            if (waterNeedsCutout) {
              waterCutoutDraws.push_back(sd);
            } else {
              waterSolidDraws.push_back(sd);
            }
          }
        }
      }
      return;
    }

    if (lod > 0) {
      selfRef(selfRef, lod - 1, cx * 2, cz * 2);
      selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2);
      selfRef(selfRef, lod - 1, cx * 2, cz * 2 + 1);
      selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2 + 1);
    }
  };

  for (int32_t dz = -rootR; dz <= rootR; ++dz) {
    for (int32_t dx = -rootR; dx <= rootR; ++dx) {
      visitNode(visitNode, 4, camRootX + dx, camRootZ + dz);
    }
  }

  auto frontToBack = [](const SliceDraw &a, const SliceDraw &b) {
    return a.distSq < b.distSq;
  };
  std::sort(opaqueCutoutDraws.begin(), opaqueCutoutDraws.end(), frontToBack);
  std::sort(opaqueSolidDraws.begin(), opaqueSolidDraws.end(), frontToBack);
  std::sort(waterCutoutDraws.begin(), waterCutoutDraws.end(), frontToBack);
  std::sort(waterSolidDraws.begin(), waterSolidDraws.end(), frontToBack);

  // 4. 先填 slice/indirect 表并执行 GPU Hi-Z 遮挡剔除，再进硬件光栅 RenderPass
  hasAnyDraws =
      sliceOut != nullptr &&
      (!opaqueCutoutDraws.empty() || !opaqueSolidDraws.empty() ||
       !waterCutoutDraws.empty() || !waterSolidDraws.empty());

  if (hasAnyDraws) {
    if (commands == nullptr) {
      usedDirectFallback = true;
    }

    auto fillList = [&](const std::vector<SliceDraw> &list,
                        IndirectRange &outRange) {
      outRange.first = commandIdx;
      for (const auto &d : list) {
        if (sliceIdx >= ORION_LOD_MAX_DRAW_SLICES) {
          break;
        }
        OrionLodSliceMeta &sm = sliceOut[sliceIdx];
        sm.tileOriginX = d.originX;
        sm.tileOriginY = d.originY;
        sm.tileOriginZ = d.originZ;
        sm.xzStep = static_cast<float>(kXzStep[d.lod]);
        sm.yStep = static_cast<float>(kYStep[d.lod]);
        sm.lodLevel = static_cast<float>(d.lod);
        sm.firstQuad = d.firstQuad;
        sm.pad0 = 0u;
        if (cullMeta != nullptr) {
          OrionLodSliceCullMeta &cm = cullMeta[sliceIdx];
          cm.minX = d.bMinX;
          cm.minY = d.bMinY;
          cm.minZ = d.bMinZ;
          cm.xzStep = sm.xzStep;
          cm.maxX = d.bMaxX;
          cm.maxY = d.bMaxY;
          cm.maxZ = d.bMaxZ;
          cm.canCull = d.hizEligible ? 1.0f : 0.0f;
        }
        totalQuads += d.quadCount;

        for (uint8_t r = 0u; r < d.numRuns; ++r) {
          const uint32_t rOff = d.runOffset[r];
          const uint32_t rCnt = d.runCount[r];
          drawnQuads += rCnt;
          for (uint32_t q = 0u; q < rCnt; q += kLodIndexQuads) {
            const uint32_t batch = std::min(rCnt - q, kLodIndexQuads);
            const int32_t base = static_cast<int32_t>((rOff + q) * 4u);
            if (commands != nullptr && commandIdx < kLodCommandCapacity) {
              commands[commandIdx++] = {batch * 6u, 1u, 0u, base, sliceIdx};
            } else {
              usedDirectFallback = true;
            }
          }
        }
        ++sliceIdx;
      }
      outRange.count = commandIdx - outRange.first;
    };

    fillList(opaqueCutoutDraws, drawRanges[0]);
    fillList(opaqueSolidDraws, drawRanges[1]);
    fillList(waterCutoutDraws, drawRanges[2]);
    fillList(waterSolidDraws, drawRanges[3]);
  }

  if constexpr (kOrionLodCpuDrawCacheOpt) {
    if (!usedDirectFallback && g_cameraUboMapped != nullptr &&
        sliceOut != nullptr && commands != nullptr) {
      const CameraUBO *ubo = static_cast<const CameraUBO *>(g_cameraUboMapped);
      s_lodCpuCache.valid = true;
      s_lodCpuCache.epoch = curEpoch;
      s_lodCpuCache.topoVer = s_lodCpuTopoVer;
      s_lodCpuCache.buildFrame = g_lodRenderFrame;
      s_lodCpuCache.vanillaRd = vanillaRd;
      s_lodCpuCache.qIdx = qIdx;
      s_lodCpuCache.outerRadius = outerRadiusBlocks;
      s_lodCpuCache.hasSolid = hasSolidPipeline;
      s_lodCpuCache.hizReady = hizPipesReady;
      std::memcpy(s_lodCpuCache.viewInverse, ubo->viewInverse,
                  sizeof(s_lodCpuCache.viewInverse));
      s_lodCpuCache.projDiagX = ubo->projInverse[0];
      s_lodCpuCache.projDiagY = ubo->projInverse[5];
      s_lodCpuCache.sliceIdx = sliceIdx;
      s_lodCpuCache.commandIdx = commandIdx;
      s_lodCpuCache.totalQuads = totalQuads;
      s_lodCpuCache.drawnQuads = drawnQuads;
      for (int i = 0; i < 4; ++i) {
        s_lodCpuCache.drawRanges[i] = drawRanges[i];
      }
      s_lodCpuCache.sliceMeta.resize(sliceIdx);
      if (sliceIdx > 0u) {
        std::memcpy(s_lodCpuCache.sliceMeta.data(), sliceOut,
                    sliceIdx * sizeof(OrionLodSliceMeta));
      }
      if (cullMeta != nullptr) {
        s_lodCpuCache.cullMeta.resize(sliceIdx);
        if (sliceIdx > 0u) {
          std::memcpy(s_lodCpuCache.cullMeta.data(), cullMeta,
                      sliceIdx * sizeof(OrionLodSliceCullMeta));
        }
      } else {
        s_lodCpuCache.cullMeta.clear();
      }
      s_lodCpuCache.commands.resize(commandIdx);
      if (commandIdx > 0u) {
        std::memcpy(s_lodCpuCache.commands.data(), commands,
                    commandIdx * sizeof(VkDrawIndexedIndirectCommand));
      }
    } else {
      s_lodCpuCache.valid = false;
    }
  }
  } // end else (!cpuCacheHit)

  bool hizDispatched = false;

  if (hasAnyDraws) {

    if (g_orionLodHiZStatsMapped[ringIdx] != nullptr) {
      const auto *prevStats = static_cast<const OrionLodHiZStats *>(
          g_orionLodHiZStatsMapped[ringIdx]);
      g_orionLodHiZLastCulledCmds = prevStats->culledCmds;
      g_orionLodHiZLastCulledQuads = prevStats->culledQuads;
    }

    if (hizPipesReady && !usedDirectFallback && commandIdx > 0u &&
        cullMeta != nullptr &&
        g_dlssDepthImage != VK_NULL_HANDLE &&
        g_dlssDepthView != VK_NULL_HANDLE &&
        g_dlssDepthLayout == VK_IMAGE_LAYOUT_GENERAL &&
        g_dlssDepthWidth == g_orionLodWidth &&
        g_dlssDepthHeight == g_orionLodHeight &&
        g_cameraUboMapped != nullptr && g_cameraUboBuffer != VK_NULL_HANDLE &&
        g_hasPrevCameraInverse && g_lodRenderFrame > 2u &&
        ensureOrionLodHiZPyramid(g_dlssDepthWidth, g_dlssDepthHeight)) {
      const CameraUBO *ubo = static_cast<const CameraUBO *>(g_cameraUboMapped);
      const float mdx = ubo->viewInverse[12] - ubo->prevViewInverse[12];
      const float mdy = ubo->viewInverse[13] - ubo->prevViewInverse[13];
      const float mdz = ubo->viewInverse[14] - ubo->prevViewInverse[14];
      const float camMoveDist = std::sqrt(mdx * mdx + mdy * mdy + mdz * mdz);

      if (camMoveDist <= 1.5f) {
        if (g_orionLodHiZBoundDepthView != g_dlssDepthView ||
            g_orionLodHiZBoundPyramidView != g_orionLodHiZFullView ||
            g_orionLodHiZBoundCamBuffer != g_cameraUboBuffer ||
            g_orionLodHiZBoundSliceBuf != g_orionLodSliceTableBuffer[0]) {
          VkDescriptorImageInfo buildSrcInfo[ORION_LOD_HIZ_MAX_MIPS]{};
          VkDescriptorImageInfo buildDstInfo[ORION_LOD_HIZ_MAX_MIPS]{};
          VkWriteDescriptorSet buildWrites[ORION_LOD_HIZ_MAX_MIPS * 2u]{};
          uint32_t bw = 0u;
          for (uint32_t m = 0u; m < g_orionLodHiZMipLevels; ++m) {
            buildSrcInfo[m] = {
                VK_NULL_HANDLE,
                (m == 0u) ? g_dlssDepthView : g_orionLodHiZMipViews[m - 1u],
                VK_IMAGE_LAYOUT_GENERAL};
            buildDstInfo[m] = {VK_NULL_HANDLE, g_orionLodHiZMipViews[m],
                               VK_IMAGE_LAYOUT_GENERAL};
            buildWrites[bw++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                 nullptr,
                                 g_orionLodHiZBuildSets[m],
                                 0u,
                                 0u,
                                 1u,
                                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                 &buildSrcInfo[m],
                                 nullptr,
                                 nullptr};
            buildWrites[bw++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                 nullptr,
                                 g_orionLodHiZBuildSets[m],
                                 1u,
                                 0u,
                                 1u,
                                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                 &buildDstInfo[m],
                                 nullptr,
                                 nullptr};
          }
          vkUpdateDescriptorSets(g_device, bw, buildWrites, 0u, nullptr);

          VkDescriptorBufferInfo camInfo{g_cameraUboBuffer, 0u,
                                         sizeof(CameraUBO)};
          VkDescriptorImageInfo pyrInfo{
              g_orionLodHiZSampler, g_orionLodHiZFullView,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
          pyrInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
          VkDescriptorBufferInfo metaInfo[ORION_LOD_STAGING_FRAMES]{};
          VkDescriptorBufferInfo cmdInfo[ORION_LOD_STAGING_FRAMES]{};
          VkDescriptorBufferInfo statsInfo[ORION_LOD_STAGING_FRAMES]{};
          VkWriteDescriptorSet cullWrites[ORION_LOD_STAGING_FRAMES * 5u]{};
          uint32_t cw = 0u;
          for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
            metaInfo[i] = {g_orionLodHiZMetaBuffer[i], 0u, VK_WHOLE_SIZE};
            cmdInfo[i] = {g_orionLodSliceTableBuffer[i], kLodMetaBytes,
                          kLodCommandBytes};
            statsInfo[i] = {g_orionLodHiZStatsBuffer[i], 0u,
                            sizeof(OrionLodHiZStats)};
            cullWrites[cw++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                nullptr,
                                g_orionLodHiZCullSets[i],
                                0u,
                                0u,
                                1u,
                                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                nullptr,
                                &camInfo,
                                nullptr};
            cullWrites[cw++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                nullptr,
                                g_orionLodHiZCullSets[i],
                                1u,
                                0u,
                                1u,
                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                nullptr,
                                &metaInfo[i],
                                nullptr};
            cullWrites[cw++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                nullptr,
                                g_orionLodHiZCullSets[i],
                                2u,
                                0u,
                                1u,
                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                nullptr,
                                &cmdInfo[i],
                                nullptr};
            cullWrites[cw++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                nullptr,
                                g_orionLodHiZCullSets[i],
                                3u,
                                0u,
                                1u,
                                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                &pyrInfo,
                                nullptr,
                                nullptr};
            cullWrites[cw++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                nullptr,
                                g_orionLodHiZCullSets[i],
                                4u,
                                0u,
                                1u,
                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                nullptr,
                                &statsInfo[i],
                                nullptr};
          }
          vkUpdateDescriptorSets(g_device, cw, cullWrites, 0u, nullptr);

          g_orionLodHiZBoundDepthView = g_dlssDepthView;
          g_orionLodHiZBoundPyramidView = g_orionLodHiZFullView;
          g_orionLodHiZBoundCamBuffer = g_cameraUboBuffer;
          g_orionLodHiZBoundSliceBuf = g_orionLodSliceTableBuffer[0];
        }

        VkImageMemoryBarrier preBuild[2]{};
        preBuild[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        preBuild[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        preBuild[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        preBuild[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preBuild[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preBuild[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        preBuild[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        preBuild[0].image = g_dlssDepthImage;
        preBuild[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                        1u};

        preBuild[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        preBuild[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        preBuild[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        preBuild[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preBuild[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preBuild[1].srcAccessMask = 0u;
        preBuild[1].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        preBuild[1].image = g_orionLodHiZImage;
        preBuild[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u,
                                        g_orionLodHiZMipLevels, 0u, 1u};

        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                             nullptr, 0u, nullptr, 2u, preBuild);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_orionLodHiZBuildPipeline);
        uint32_t srcW = g_dlssDepthWidth;
        uint32_t srcH = g_dlssDepthHeight;
        uint32_t dstW = g_orionLodHiZWidth;
        uint32_t dstH = g_orionLodHiZHeight;
        for (uint32_t m = 0u; m < g_orionLodHiZMipLevels; ++m) {
          vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                  g_orionLodHiZBuildPipeLayout, 0u, 1u,
                                  &g_orionLodHiZBuildSets[m], 0u, nullptr);
          const uint32_t dims[4] = {srcW, srcH, dstW, dstH};
          vkCmdPushConstants(cmd, g_orionLodHiZBuildPipeLayout,
                             VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(dims),
                             dims);
          vkCmdDispatch(cmd, (dstW + 7u) / 8u, (dstH + 7u) / 8u, 1u);

          VkImageMemoryBarrier mipBar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
          mipBar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
          mipBar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
          mipBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          mipBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          mipBar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
          mipBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
          mipBar.image = g_orionLodHiZImage;
          mipBar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, m, 1u, 0u, 1u};
          vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                               nullptr, 0u, nullptr, 1u, &mipBar);

          srcW = dstW;
          srcH = dstH;
          dstW = std::max(1u, dstW >> 1u);
          dstH = std::max(1u, dstH >> 1u);
        }

        if (g_orionLodHiZStatsMapped[ringIdx] != nullptr) {
          std::memset(g_orionLodHiZStatsMapped[ringIdx], 0,
                      sizeof(OrionLodHiZStats));
        }

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_orionLodHiZCullPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                g_orionLodHiZCullPipeLayout, 0u, 1u,
                                &g_orionLodHiZCullSets[ringIdx], 0u, nullptr);
        struct HiZCullPush {
          uint32_t commandCount;
          uint32_t depthW;
          uint32_t depthH;
          uint32_t mipCount;
          float camMoveDist;
          uint32_t pad0;
          uint32_t pad1;
          uint32_t pad2;
        } cullPush{commandIdx,          g_dlssDepthWidth, g_dlssDepthHeight,
                   g_orionLodHiZMipLevels, camMoveDist,  0u,
                   0u,                  0u};
        vkCmdPushConstants(cmd, g_orionLodHiZCullPipeLayout,
                           VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(cullPush),
                           &cullPush);
        vkCmdDispatch(cmd, (commandIdx + 63u) / 64u, 1u, 1u);
        hizDispatched = true;

        VkBufferMemoryBarrier indirectReady{
            VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        indirectReady.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        indirectReady.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
        indirectReady.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        indirectReady.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        indirectReady.buffer = g_orionLodSliceTableBuffer[ringIdx];
        indirectReady.offset = kLodMetaBytes;
        indirectReady.size = kLodCommandBytes;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0u, 0u,
                             nullptr, 1u, &indirectReady, 0u, nullptr);
      }
    }
  }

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

  if (hasAnyDraws) {
    VkViewport viewport{0.0f,
                        0.0f,
                        static_cast<float>(g_orionLodWidth),
                        static_cast<float>(g_orionLodHeight),
                        0.0f,
                        1.0f};
    vkCmdSetViewport(cmd, 0u, 1u, &viewport);

    VkRect2D scissor{{0, 0}, {g_orionLodWidth, g_orionLodHeight}};
    vkCmdSetScissor(cmd, 0u, 1u, &scissor);

    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            g_orionLodPipelineLayout, 0u, 1u,
                            &g_orionLodDescriptorSet[ringIdx], 0u, nullptr);

    float jitterNdcX = 0.0f;
    float jitterNdcY = 0.0f;
    if (g_cameraUboMapped != nullptr && g_orionLodWidth > 0u &&
        g_orionLodHeight > 0u) {
      const CameraUBO *ubo = static_cast<const CameraUBO *>(g_cameraUboMapped);
      const float jx = ubo->cloudLightParams[0];
      const float jy = ubo->cloudLightParams[1];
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
                       VK_SHADER_STAGE_VERTEX_BIT |
                           VK_SHADER_STAGE_FRAGMENT_BIT,
                       0u, sizeof(pc), &pc);

    vkCmdBindIndexBuffer(cmd, g_orionLodIndexBuffer, 0u, VK_INDEX_TYPE_UINT16);
    uint32_t indirectCalls = 0u;

    if (!usedDirectFallback) {
      auto emitRange = [&](const IndirectRange &r) {
        if (r.count == 0u) {
          return;
        }
        uint32_t cur = r.first;
        const uint32_t end = r.first + r.count;
        constexpr uint32_t stride = sizeof(VkDrawIndexedIndirectCommand);
        while (cur < end) {
          const uint32_t count = std::min(end - cur, g_lodMultiDrawLimit);
          vkCmdDrawIndexedIndirect(cmd, g_orionLodSliceTableBuffer[ringIdx],
                                   kLodMetaBytes + VkDeviceSize(cur) * stride,
                                   count, stride);
          cur += count;
          ++indirectCalls;
        }
      };

      if (drawRanges[0].count > 0u) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          g_orionLodPipeline);
        emitRange(drawRanges[0]);
      }
      if (drawRanges[1].count > 0u) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          g_orionLodSolidPipeline);
        emitRange(drawRanges[1]);
      }
      if (drawRanges[2].count > 0u) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          g_orionLodPipeline);
        emitRange(drawRanges[2]);
      }
      if (drawRanges[3].count > 0u) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          g_orionLodSolidPipeline);
        emitRange(drawRanges[3]);
      }
    } else {
      uint32_t fbSliceIdx = 0u;
      auto emitDirect = [&](const std::vector<SliceDraw> &list) {
        for (const auto &d : list) {
          if (fbSliceIdx >= ORION_LOD_MAX_DRAW_SLICES) {
            break;
          }
          for (uint8_t r = 0u; r < d.numRuns; ++r) {
            const uint32_t rOff = d.runOffset[r];
            const uint32_t rCnt = d.runCount[r];
            for (uint32_t q = 0u; q < rCnt; q += kLodIndexQuads) {
              const uint32_t batch = std::min(rCnt - q, kLodIndexQuads);
              const int32_t base = static_cast<int32_t>((rOff + q) * 4u);
              vkCmdDrawIndexed(cmd, batch * 6u, 1u, 0u, base, fbSliceIdx);
              ++indirectCalls;
            }
          }
          ++fbSliceIdx;
        }
      };
      if (!opaqueCutoutDraws.empty()) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          g_orionLodPipeline);
        emitDirect(opaqueCutoutDraws);
      }
      if (!opaqueSolidDraws.empty()) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          g_orionLodSolidPipeline);
        emitDirect(opaqueSolidDraws);
      }
      if (!waterCutoutDraws.empty()) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          g_orionLodPipeline);
        emitDirect(waterCutoutDraws);
      }
      if (!waterSolidDraws.empty()) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          g_orionLodSolidPipeline);
        emitDirect(waterSolidDraws);
      }
    }

    if (indirectCalls && (g_lodRenderFrame == 60u || g_lodRenderFrame % 600u == 0u))
      RTLog("[ORION-LOD] MDI slices=" + std::to_string(sliceIdx) +
            " (cut=" + std::to_string(opaqueCutoutDraws.size() + waterCutoutDraws.size()) +
            " solid=" + std::to_string(opaqueSolidDraws.size() + waterSolidDraws.size()) +
            ") quads=" + std::to_string(drawnQuads) + "/" +
            std::to_string(totalQuads) +
            " commands=" + std::to_string(commandIdx) +
            " calls=" + std::to_string(indirectCalls) +
            " hiz=" + (hizDispatched ? "ON" : "OFF") +
            " hizCulled=" + std::to_string(g_orionLodHiZLastCulledCmds) + "/" +
            std::to_string(commandIdx) +
            "(q=" + std::to_string(g_orionLodHiZLastCulledQuads) + ")");
    g_lodLastRenderedSlices = sliceIdx;
  } else {
    g_lodLastRenderedSlices = 0u;
  }

  vkCmdEndRenderPass(cmd);

  // 5. 节流刷新 2048x2048 LOD 正交太阳阴影贴图（仅主世界白天，零相机视锥裁剪，每 8 帧/移动 32m/上传新块触发）
  if (g_cameraUboMapped != nullptr) {
    const CameraUBO *ubo = static_cast<const CameraUBO *>(g_cameraUboMapped);
    const bool isOverworld = std::abs(ubo->weatherParams[2] - 1.0f) < 0.25f;
    const float phase = ubo->historyParamsPadding1;
    const float angle = (phase - std::floor(phase)) * 6.28318530718f;
    float sdx = std::cos(angle);
    float sdy = solarLatitudeCos() * std::sin(angle);
    float sdz = solarLatitudeSin() * std::sin(angle);
    const float sdLen = std::sqrt(sdx * sdx + sdy * sdy + sdz * sdz);
    if (sdLen > 1.0e-5f) {
      sdx /= sdLen;
      sdy /= sdLen;
      sdz /= sdLen;
    }

    // Keep the LOD map eligible until the direct light switches to the moon.
    if (isOverworld && sdy >= 0.0f && ensureOrionLodShadowResources()) {
      const float dxCam = static_cast<float>(camX) - g_orionLodShadowLastCamX;
      const float dzCam = static_cast<float>(camZ) - g_orionLodShadowLastCamZ;
      const float sunDot = sdx * g_orionLodShadowLastSunDir[0] +
                           sdy * g_orionLodShadowLastSunDir[1] +
                           sdz * g_orionLodShadowLastSunDir[2];
      const uint64_t shadowFrameDelta =
          g_lodRenderFrame - g_orionLodShadowLastFrame;
      // 2026-12-13 R9-3a + R11-4: 脏阴影最小重建间隔 120 帧；R11-4 将太阳角阈值从 0.99985(~1°)
      // 放宽至 0.9994(~2°)、位移门槛从 48m(2304) 放宽至 96m(9216)、周期从 240->360 帧，
      // 将 6 分钟 60 次同级阴影重绘砍半，压降 CPU rt 与 GPU sharcup 4.7ms 峰值。
      // 回退：置 kOrionLodShadowAngleR11Opt = false。
      constexpr bool kOrionLodShadowThrottleR9Opt = true;
      constexpr bool kOrionLodShadowAngleR11Opt = true;
      const uint64_t dirtyShadowMinInterval =
          kOrionLodShadowThrottleR9Opt ? 120u : 30u;
      const uint64_t periodicShadowInterval =
          kOrionLodShadowAngleR11Opt ? 360u : 240u;
      const float moveDistSqThreshold =
          kOrionLodShadowAngleR11Opt ? 9216.0f : 2304.0f;
      const float sunDotThreshold =
          kOrionLodShadowAngleR11Opt ? 0.9994f : 0.99985f;
      const bool needShadowRebuild =
          !g_orionLodShadowValid ||
          (g_orionLodShadowMeshDirty &&
           shadowFrameDelta >= dirtyShadowMinInterval) ||
          (shadowFrameDelta >= periodicShadowInterval) ||
          (dxCam * dxCam + dzCam * dzCam > moveDistSqThreshold) ||
          (sunDot < sunDotThreshold);

      if (needShadowRebuild) {
        const float upRefX = (std::abs(sdy) < 0.99f) ? 0.0f : 1.0f;
        const float upRefY = (std::abs(sdy) < 0.99f) ? 1.0f : 0.0f;
        const float upRefZ = 0.0f;
        float rx = upRefY * sdz - upRefZ * sdy;
        float ry = upRefZ * sdx - upRefX * sdz;
        float rz = upRefX * sdy - upRefY * sdx;
        const float rLen = std::sqrt(rx * rx + ry * ry + rz * rz);
        if (rLen > 1.0e-6f) {
          rx /= rLen;
          ry /= rLen;
          rz /= rLen;
        }
        const float ux = sdy * rz - sdz * ry;
        const float uy = sdz * rx - sdx * rz;
        const float uz = sdx * ry - sdy * rx;

        const float R = ORION_LOD_SHADOW_HALF_EXTENT;
        const float Z = ORION_LOD_SHADOW_Z_HALF;
        const float texel = (2.0f * R) / static_cast<float>(ORION_LOD_SHADOW_RES);

        const float camXf = static_cast<float>(camX);
        const float camYf = static_cast<float>(camY);
        const float camZf = static_cast<float>(camZ);
        const float snapR =
            std::floor((camXf * rx + camYf * ry + camZf * rz) / texel) * texel;
        const float snapU =
            std::floor((camXf * ux + camYf * uy + camZf * uz) / texel) * texel;
        const float dotS = camXf * sdx + camYf * sdy + camZf * sdz;

        const float ox = rx * snapR + ux * snapU + sdx * dotS;
        const float oy = ry * snapR + uy * snapU + sdy * dotS;
        const float oz = rz * snapR + uz * snapU + sdz * dotS;

        const float invR = 1.0f / R;
        const float inv2Z = 1.0f / (2.0f * Z);
        const float oDotR = ox * rx + oy * ry + oz * rz;
        const float oDotU = ox * ux + oy * uy + oz * uz;
        const float oDotS = ox * sdx + oy * sdy + oz * sdz;

        // Column-major 4x4 ortho matrix (Vulkan NDC: y down, z in [0, 1])
        float m[16]{};
        m[0] = rx * invR;
        m[4] = ry * invR;
        m[8] = rz * invR;
        m[12] = -oDotR * invR;

        m[1] = -ux * invR;
        m[5] = -uy * invR;
        m[9] = -uz * invR;
        m[13] = oDotU * invR;

        m[2] = -sdx * inv2Z;
        m[6] = -sdy * inv2Z;
        m[10] = -sdz * inv2Z;
        m[14] = (oDotS + Z) * inv2Z;

        m[3] = 0.0f;
        m[7] = 0.0f;
        m[11] = 0.0f;
        m[15] = 1.0f;

        static std::vector<SliceDraw> shadowDraws;
        shadowDraws.clear();
        shadowDraws.reserve(4096u);
        const float shadowCullR = R + 96.0f;
        auto visitShadow = [&](auto &selfRef, int32_t lod, int32_t cx,
                               int32_t cz) -> void {
          const float xzStep = static_cast<float>(kXzStep[lod]);
          const float yStep = static_cast<float>(kYStep[lod]);
          const float colBlocks =
              static_cast<float>(ORION_LOD_SLICE_DIM) * xzStep;
          const float sliceHeight =
              static_cast<float>(ORION_LOD_SLICE_DIM) * yStep;

          const float minX = static_cast<float>(cx) * colBlocks;
          const float minZ = static_cast<float>(cz) * colBlocks;
          const float maxX = minX + colBlocks;
          const float maxZ = minZ + colBlocks;

          if (maxX < camXf - shadowCullR || minX > camXf + shadowCullR ||
              maxZ < camZf - shadowCullR || minZ > camZf + shadowCullR) {
            return;
          }

          const float snapDx =
              std::clamp(lodSnapCamX, minX, maxX) - lodSnapCamX;
          const float snapDz =
              std::clamp(lodSnapCamZ, minZ, maxZ) - lodSnapCamZ;
          // 2026-12-13: 阴影贴图改用同级 LOD（撤除 +1 粗一级偏移），根治 2~8m 粗体素膨胀导致的
          // 阳面屋顶与立面大面积自遮挡发黑。回退：置 kOrionLodShadowSameLevelOpt = false。
          constexpr bool kOrionLodShadowSameLevelOpt = true;
          const int32_t lodShadowBias = kOrionLodShadowSameLevelOpt ? 0 : 1;
          const int32_t expectedLod = std::min(
              dhExpectedLod(std::sqrt(
                  static_cast<double>(snapDx * snapDx + snapDz * snapDz))) +
                  lodShadowBias,
              static_cast<int32_t>(ORION_LOD_MAX_LEVELS - 1u));
          auto selfIt = g_gpuColumns.find(ColumnKey{lod, cx, cz});
          const bool selfResident = (selfIt != g_gpuColumns.end());

          if (lod > 0 && lod > expectedLod) {
            bool canSubdivide = !selfResident;
            if (selfResident) {
              canSubdivide =
                  hasRenderableTree(hasRenderableTree, lod - 1, cx * 2, cz * 2) &&
                  hasRenderableTree(hasRenderableTree, lod - 1, cx * 2 + 1,
                                    cz * 2) &&
                  hasRenderableTree(hasRenderableTree, lod - 1, cx * 2,
                                    cz * 2 + 1) &&
                  hasRenderableTree(hasRenderableTree, lod - 1, cx * 2 + 1,
                                    cz * 2 + 1);
            }
            if (canSubdivide) {
              selfRef(selfRef, lod - 1, cx * 2, cz * 2);
              selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2);
              selfRef(selfRef, lod - 1, cx * 2, cz * 2 + 1);
              selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2 + 1);
              return;
            }
          }

          if (selfResident) {
            const GpuColumnResident &col = selfIt->second;
            for (const auto &s : col.slices) {
              if (s.opaqueQuads > 0u) {
                const float minY = static_cast<float>(s.ty) * sliceHeight;
                shadowDraws.push_back(SliceDraw{0.0, lod, minX, minY, minZ,
                                                s.quadOffset, s.opaqueQuads});
              }
            }
            return;
          }

          if (lod > 0) {
            selfRef(selfRef, lod - 1, cx * 2, cz * 2);
            selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2);
            selfRef(selfRef, lod - 1, cx * 2, cz * 2 + 1);
            selfRef(selfRef, lod - 1, cx * 2 + 1, cz * 2 + 1);
          }
        };

        for (int32_t dz = -rootR; dz <= rootR; ++dz) {
          for (int32_t dx = -rootR; dx <= rootR; ++dx) {
            visitShadow(visitShadow, 4, camRootX + dx, camRootZ + dz);
          }
        }

        VkClearValue sClear{};
        sClear.depthStencil.depth = 1.0f;
        VkRenderPassBeginInfo srp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        srp.renderPass = g_orionLodShadowRenderPass;
        srp.framebuffer = g_orionLodShadowFramebuffer;
        srp.renderArea = {{0, 0},
                          {ORION_LOD_SHADOW_RES, ORION_LOD_SHADOW_RES}};
        srp.clearValueCount = 1u;
        srp.pClearValues = &sClear;
        vkCmdBeginRenderPass(cmd, &srp, VK_SUBPASS_CONTENTS_INLINE);

        OrionLodSliceMeta *sSliceOut =
            static_cast<OrionLodSliceMeta *>(g_orionLodShadowSliceMapped[ringIdx]);
        if (sSliceOut != nullptr && !shadowDraws.empty()) {
          VkViewport svp{0.0f,
                         0.0f,
                         static_cast<float>(ORION_LOD_SHADOW_RES),
                         static_cast<float>(ORION_LOD_SHADOW_RES),
                         0.0f,
                         1.0f};
          vkCmdSetViewport(cmd, 0u, 1u, &svp);
          VkRect2D ssc{{0, 0}, {ORION_LOD_SHADOW_RES, ORION_LOD_SHADOW_RES}};
          vkCmdSetScissor(cmd, 0u, 1u, &ssc);

          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            g_orionLodShadowPipeline);
          vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                  g_orionLodShadowPipelineLayout, 0u, 1u,
                                  &g_orionLodShadowDescSet[ringIdx], 0u,
                                  nullptr);
          vkCmdPushConstants(cmd, g_orionLodShadowPipelineLayout,
                             VK_SHADER_STAGE_VERTEX_BIT, 0u, sizeof(m), m);

          auto *sCommands = (g_orionLodShadowHasIndirect && g_lodMultiDrawLimit > 0u)
              ? reinterpret_cast<VkDrawIndirectCommand *>(
                    reinterpret_cast<uint8_t *>(sSliceOut) + kLodMetaBytes)
              : nullptr;
          uint32_t sIdx = 0u;
          for (const auto &d : shadowDraws) {
            if (sIdx >= ORION_LOD_MAX_DRAW_SLICES) {
              break;
            }
            OrionLodSliceMeta &sm = sSliceOut[sIdx];
            sm.tileOriginX = d.originX;
            sm.tileOriginY = d.originY;
            sm.tileOriginZ = d.originZ;
            sm.xzStep = static_cast<float>(kXzStep[d.lod]);
            sm.yStep = static_cast<float>(kYStep[d.lod]);
            sm.lodLevel = static_cast<float>(d.lod);
            sm.firstQuad = d.firstQuad;
            sm.pad0 = 0u;
            if (sCommands != nullptr) {
              sCommands[sIdx] = {d.quadCount * 6u, 1u, 0u, sIdx};
            } else {
              vkCmdDraw(cmd, d.quadCount * 6u, 1u, 0u, sIdx);
            }
            ++sIdx;
          }
          uint32_t shadowCalls = sIdx;
          if (sCommands != nullptr && sIdx > 0u) {
            shadowCalls = 0u;
            uint32_t first = 0u;
            while (first < sIdx) {
              const uint32_t count = std::min(sIdx - first, g_lodMultiDrawLimit);
              constexpr VkDeviceSize stride = sizeof(VkDrawIndirectCommand);
              vkCmdDrawIndirect(cmd, g_orionLodShadowSliceBuffer[ringIdx],
                                kLodMetaBytes + VkDeviceSize(first) * stride,
                                count, static_cast<uint32_t>(stride));
              first += count;
              ++shadowCalls;
            }
          }
          static uint64_t s_shadowMdiRebuilds = 0u;
          ++s_shadowMdiRebuilds;
          if (s_shadowMdiRebuilds == 1u || (s_shadowMdiRebuilds % 60u) == 0u) {
            RTLog("[ORION-LOD] shadow MDI=" +
                  std::to_string(sCommands != nullptr ? 1 : 0) +
                  " slices=" + std::to_string(sIdx) +
                  " calls=" + std::to_string(shadowCalls) +
                  " rebuilds=" + std::to_string(s_shadowMdiRebuilds));
          }
        }
        vkCmdEndRenderPass(cmd);

        std::memcpy(g_orionLodShadowViewProj, m, sizeof(m));
        g_orionLodShadowValid = true;
        g_orionLodShadowMeshDirty = false;
        g_orionLodShadowLastFrame = g_lodRenderFrame;
        g_orionLodShadowLastCamX = camXf;
        g_orionLodShadowLastCamZ = camZf;
        g_orionLodShadowLastSunDir[0] = sdx;
        g_orionLodShadowLastSunDir[1] = sdy;
        g_orionLodShadowLastSunDir[2] = sdz;
      }
    }
  }
}

namespace {
constexpr uint32_t LOD_NN_MLP_PARAMS = 1312u;
constexpr uint32_t LOD_NN_TOTAL_PARAMS = 17696u;
constexpr VkDeviceSize LOD_NN_WEIGHTS_BYTES =
    static_cast<VkDeviceSize>(LOD_NN_TOTAL_PARAMS) * sizeof(float);
constexpr VkDeviceSize LOD_NN_ADAM_BYTES =
    static_cast<VkDeviceSize>(LOD_NN_TOTAL_PARAMS) * 2ull * sizeof(float);
constexpr VkDeviceSize LOD_NN_GRADS_BYTES =
    static_cast<VkDeviceSize>(LOD_NN_TOTAL_PARAMS) * sizeof(int32_t);
// Original 32-byte training header and 96-byte seam probe stay ABI-stable.
// Appended audit counters and paired baseline/win sums (std430 uint).
// Original 432 bytes remain unchanged. Training fills the histograms, the
// 300-frame validation probe appends 2048 pairs to the existing async copy.
struct NnClip {
  uint32_t giDark, giBright, giMixed, giLumaLo, giLumaHi;
  uint32_t giChromaLo, giChromaHi, giChromaBoth;
  uint32_t giOutLo, giOutHi, giOutBoth;
  uint32_t envLo, envHi, envBoth, giCap12, envCap6;
};
struct NnPair {
  float giRef[4], giBase[4], envRef[4], envBase[4];
  float rawGi[4], rawEnv[4], emaGi[4], emaEnv[4];
};
static_assert(sizeof(NnClip) == 64 && sizeof(NnPair) == 128);
// Existing readback plus 256 bytes of counters. The snapshot stays GPU-only.
struct DirectCounts {
  uint32_t total;
  uint32_t inactive;
  uint32_t depth;
  uint32_t landing;
  uint32_t normal;
  uint32_t rough;
  uint32_t albedo;
  uint32_t surface;
  uint32_t noSun;
  uint32_t angle;
  uint32_t dim;
  uint32_t bad;
  uint32_t eligible;
  uint32_t low;
  uint32_t high;
  uint32_t pass;
  uint32_t giInvalid;
  uint32_t giLimit;
  uint32_t kept;
  uint32_t splitMissing;
  uint32_t splitBad;
  uint32_t splitN;
  uint32_t diffZero;
  uint32_t specPositive;
  uint32_t otherPositive;
  uint32_t diffPass;
  uint32_t sumPass;
  uint32_t diffOnly;
  uint32_t mixedOnly;
  uint32_t brightSpec;
  uint32_t brightOther;
  uint32_t sumDiffQ;
  uint32_t sumSpecQ;
  uint32_t sumOtherQ;
  uint32_t sumFullQ;
  uint32_t shadowLit;
  uint32_t shadowDark;
  uint32_t shadowEdge;
  uint32_t shadowUnknown;
  uint32_t litLow;
  uint32_t darkLow;
  uint32_t litPass;
  uint32_t darkPass;
  uint32_t surfaceMask;
  uint32_t eligibleMask;
  uint32_t passMask;
  uint32_t keptMask;
  uint32_t litMask;
  uint32_t zero;
  uint32_t mixedZero;
  uint32_t sumRatioQ;
  uint32_t sumDiffRatioQ;
  uint32_t diffLow;
  uint32_t diffHigh;
  uint32_t preChanged;
  uint32_t rayClear;
  uint32_t rayBlocked;
  uint32_t rayUnresolved;
  uint32_t clearZero;
  uint32_t blockedZero;
  uint32_t clearLow;
  uint32_t blockedLow;
  uint32_t clearPass;
  uint32_t blockedPass;
  uint32_t causes[6][20];
};
static_assert(sizeof(DirectCounts) == 736);
constexpr VkDeviceSize LOD_NN_META_BYTES = 12800u + 2048u * sizeof(NnPair) + sizeof(DirectCounts) + (12u+64u+20u) * sizeof(uint32_t);
// Do not extend seam[24]: the optimizer counters start at byte 128.
constexpr VkDeviceSize kStrataGpu = LOD_NN_META_BYTES + 8192u * (16u + 4u + 64u);
constexpr VkDeviceSize kStrataBytes = 24u * sizeof(uint32_t);
static_assert(kStrataGpu == 964192u);
constexpr VkDeviceSize kDirectBufferBytes = kStrataGpu + kStrataBytes;
static_assert(LOD_NN_META_BYTES == 276064u);
struct NnAudit {
  uint32_t sparse;
  uint32_t depth;
  uint32_t nearCut;
  uint32_t farCut;
  uint32_t landing;
  uint32_t overlap;
  uint32_t normal;
  uint32_t rough;
  uint32_t albedo;
  uint32_t negTag;
  uint32_t emptyTag;
  uint32_t badGi;
  uint32_t badRt;
  uint32_t shadow;
  uint32_t fbBright;
  uint32_t implausible;
  uint32_t k2Seen;
  uint32_t tagPlain;
  uint32_t tagHistory;
  uint32_t tagBad;
  uint32_t tagDebug;
  uint32_t negRgbFinite;
  uint32_t negRgbLit;
  uint32_t negGuided;
  uint32_t negBorrowed;
  uint32_t negAperture;
  uint32_t k2Used;
  uint32_t fbUsed;
  uint32_t downWeight;
  uint32_t giClip;
  uint32_t envClip;
  uint32_t envUsed;
  uint32_t envNonFinite;
  uint32_t envBright;
  uint32_t aoDefault;
  uint32_t dirNoSun;
  uint32_t dirAngle;
  uint32_t dirDim;
  uint32_t dirLow;
  uint32_t dirHigh;
  uint32_t dirBad;
  uint32_t dirUsed;
  uint32_t dirBeforeGi;
  uint32_t dirClip;
};
static_assert(sizeof(NnAudit) == 44u * sizeof(uint32_t));

struct LodNnPushConstants {
  uint32_t width;
  uint32_t height;
  uint32_t frameSeed;
  uint32_t flags;
  float jitterX;
  float jitterY;
  float strength;
  float maxLodDist;
  float lodSunViewProj[16];
  float lodSunShadowParams[4];
};
static_assert(sizeof(LodNnPushConstants) == 112u,
              "LodNnPushConstants must be 112 bytes");

struct LodNnMetaReadback {
  uint32_t trainStep;
  uint32_t validSamples;
  int32_t lossSumFix;
  uint32_t lastValidSamples;
  float lastMeanLoss;
  uint32_t pad0;
  uint32_t pad1;
  uint32_t pad2;
  uint32_t seam[24];
  uint32_t attempts, accepted, candidatesValid, lastAttemptValid;
  uint32_t metrics[2][8]; // Q16 MAE, separate denominators for each head
  NnAudit audit;
  uint32_t comparison[2][6];
  NnClip clip;
  uint32_t ratioBins[3][1025];
  uint32_t alignPair;
  NnPair pairs[2048];
  DirectCounts direct;
  uint32_t refill[12];
  uint32_t factors[2][32];
  uint32_t timing[20];
};
static_assert(offsetof(LodNnMetaReadback, timing)==275984u);
static_assert(offsetof(LodNnMetaReadback, refill) == 275680u);
static_assert(offsetof(LodNnMetaReadback, direct) == 274944u);
static_assert(offsetof(LodNnMetaReadback, audit) == 208u);
static_assert(offsetof(LodNnMetaReadback, comparison) == 384u);
static_assert(offsetof(LodNnMetaReadback, clip) == 432u);
static_assert(offsetof(LodNnMetaReadback, ratioBins) == 496u);
static_assert(offsetof(LodNnMetaReadback, pairs) == 12800u);
static_assert(sizeof(LodNnMetaReadback) == LOD_NN_META_BYTES);

std::atomic<int32_t> g_lodNeuralMode{2};
std::atomic<bool> g_lodNeuralResetRequested{true};
int32_t g_lodNeuralLastDimKind = -1;

VkDescriptorSetLayout g_lodNnSetLayout = VK_NULL_HANDLE;
VkDescriptorPool g_lodNnDescPool = VK_NULL_HANDLE;
VkDescriptorSet g_lodNnDescSet = VK_NULL_HANDLE;
VkPipelineLayout g_lodNnPipeLayout = VK_NULL_HANDLE;
VkPipeline g_lodNnTrainPipeline = VK_NULL_HANDLE;
VkPipeline g_lodNnRefillPipeline = VK_NULL_HANDLE;
VkPipeline g_lodNnAdamPipeline = VK_NULL_HANDLE;
VkPipeline g_nnValidation[2]{};
VkPipeline g_directAudit{};
VkDeviceAddress g_directSnapshot{};
bool g_directCaptured = false;
uint32_t g_directFrame{}, g_directWidth{}, g_directHeight{};
VkQueryPool g_nnTimer{};
double g_nnTickMs{};
uint64_t g_nnTickMask{};
constexpr uint32_t kNnPairs = 20; // Every 16th training dispatch in 300 frames.
struct NnWindow {
  uint32_t frames{}, night{}, scheduled{}, samples{}, bank{}, frame{};
  uint32_t fastFrames{}, extraAttempts{};
  uint32_t probes{}, captured{}, unavailable{}, noGi{}, sparseProbes{};
  bool nightNow{}, k2{};
  float strength{};
};
NnWindow g_nnWindow{}, g_nnPending{};

// CPU-only cadence override. Keep the optimizer, EMA and delayed step readback
// untouched. Count dispatch opportunities: a sparse batch may still be rejected.
struct LodLightCadence {
  static constexpr uint32_t kBurst = 96;
  static constexpr uint32_t kHistory = 32;
  static constexpr float kSunJump = 7.5f / 360.0f;
  static constexpr float kWeatherJump = 0.20f;
  struct Light { float phase, rain, thunder; };
  std::array<Light, kHistory> history{};
  uint32_t cursor = 0, count = 0, remaining = 0;
  bool nightPending = false, changing = false;

  bool update(const CameraUBO *cam, bool enabled, bool night) {
    if (!enabled || !cam || std::abs(cam->weatherParams[2] - 1.0f) >= 0.25f) {
      if (count || nightPending || remaining) *this = {};
      return false;
    }
    if (night) {
      if (remaining)
        RTLog("[LOD-NN-RATE] event=cancel reason=night_rt frame=" +
              std::to_string(cam->frameCount));
      remaining = count = cursor = 0;
      nightPending = true;
      changing = false;
      return false;
    }

    const Light now{cam->historyParamsPadding1, cam->weatherParams[0], cam->weatherParams[1]};
    // A missing night TLAS or entering water can also disable night RT.
    // Only treat the transition as daylight once the sun is above the horizon.
    const bool daylight = now.phase > 0.0f && now.phase < 0.5f;
    const bool resume = nightPending && daylight;
    if (resume) nightPending = false;
    const Light &old = history[count == kHistory ? cursor : 0u];
    const float phaseDelta = count ? std::abs(now.phase - old.phase) : 0.0f;
    const float sunDelta = std::min(phaseDelta, 1.0f - phaseDelta);
    const float weatherDelta = count ? std::max(std::abs(now.rain - old.rain),
                                                std::abs(now.thunder - old.thunder)) : 0.0f;
    history[cursor] = now;
    cursor = (cursor + 1u) % kHistory;
    count = std::min(count + 1u, kHistory);

    // Edge trigger with hysteresis: a sustained ramp cannot extend the burst
    // every frame. A new distinct jump can restart it after stabilization.
    const bool jump = sunDelta >= kSunJump || weatherDelta >= kWeatherJump;
    if (resume || (daylight && jump && !changing)) {
      remaining = kBurst;
      char line[224];
      std::snprintf(line, sizeof(line),
          "[LOD-NN-RATE] event=start frame=%u reason=%s budget=%u sunDeltaDeg=%.3f weatherDelta=%.3f",
          cam->frameCount, resume ? "day_resume" : sunDelta >= kSunJump ? "sun_jump" : "weather_jump",
          kBurst, double(sunDelta)*360.0, double(weatherDelta));
      RTLog(std::string(line));
    }
    if (jump) changing = true;
    else if (sunDelta < kSunJump * 0.5f && weatherDelta < kWeatherJump * 0.5f)
      changing = false;

    if (!remaining) return false;
    if (--remaining == 0)
      RTLog("[LOD-NN-RATE] event=end frame=" + std::to_string(cam->frameCount));
    return true;
  }
};
LodLightCadence g_lodLightCadence{};

// Sample the optimizer header after refill, before finalize clears it.
// Only one capture may be outstanding. Never stall the render thread.
constexpr VkDeviceSize kStrataHost = LOD_NN_META_BYTES + 32u; // skip direct label header
constexpr VkDeviceSize kBandHost = kStrataHost + kStrataBytes;
constexpr VkDeviceSize kNnReadbackBytes = kBandHost + 64u;
VkEvent g_directReady = VK_NULL_HANDLE;
bool g_directPending = false, g_directDiscard = false;
struct DirectRecovery {
  uint32_t low{}, high{}, remaining{}, firstLow{}, firstHigh{};
  bool armed{};

  uint32_t tick(uint32_t frame, bool enabled, const uint32_t *header) {
    if (!enabled) {
      if (remaining) RTLog("[LOD-NN-RECOVERY] event=cancel frame=" + std::to_string(frame));
      *this = {};
      return 0;
    }
    if (!remaining && header && header[1] >= 32u) {
      const uint32_t base = header[5];
      const uint32_t used = base + std::min(header[6], 256u - std::min(base, 256u));
      if (used < 16u) {
        if (!low) firstLow = frame;
        if (++low == 4u && !armed) {
          armed = true;
          RTLog("[LOD-NN-RECOVERY] event=armed frame=" + std::to_string(frame));
        }
      } else if (!armed) low = 0;
      if (armed && used >= 128u && header[7]) {
        if (!high) firstHigh = frame;
        if (++high == 2u) {
          char line[224];
          std::snprintf(line,sizeof(line),
              "[LOD-NN-RECOVERY] event=start frame=%u reason=direct_resume used=%u lowSamples=%u spanFrames=%u confirmFrames=%u budget=%u",
              frame,used,low,frame-firstLow,frame-firstHigh,LodLightCadence::kBurst);
          RTLog(std::string(line));
          *this = {};
          remaining = LodLightCadence::kBurst;
        }
      } else high = 0;
    }
    if (!remaining) return 0;
    // Bits 12..15, below the refill timer slot. Fade over 12 eight-frame steps.
    const uint32_t level = (remaining + 7u) / 8u;
    if (!--remaining)
      RTLog("[LOD-NN-RECOVERY] event=end frame=" + std::to_string(frame));
    return level;
  }
};
DirectRecovery g_directRecovery{};

void initNnTimer() {
  uint32_t count = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(g_physicalDevice, &count, nullptr);
  std::vector<VkQueueFamilyProperties> families(count);
  vkGetPhysicalDeviceQueueFamilyProperties(g_physicalDevice, &count, families.data());
  if (g_queueFamily >= count) return;
  const uint32_t bits = families[g_queueFamily].timestampValidBits;
  if (!bits) return;
  g_nnTickMask = UINT64_MAX >> (64u - bits);
  VkPhysicalDeviceProperties props{};
  vkGetPhysicalDeviceProperties(g_physicalDevice, &props);
  g_nnTickMs = double(props.limits.timestampPeriod) * 1e-6;
  VkQueryPoolCreateInfo ci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
  ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
  ci.queryCount = 10u * kNnPairs; // two banks, five timestamps per batch
  if (vkCreateQueryPool(g_device, &ci, nullptr, &g_nnTimer) != VK_SUCCESS)
    g_nnTimer = VK_NULL_HANDLE;
}

// All training attempts (including batches below Adam's 32-label minimum).
// Categories in REJECT are exclusive. TAG and LABEL describe overlapping subsets.
void logNnAudit(const LodNnMetaReadback &m, const NnWindow &w) {
  const auto &a = m.audit;
  const uint32_t total = m.attempts * 2048u;
  const uint32_t drops = a.sparse + a.depth + a.nearCut + a.farCut + a.landing +
      a.overlap + a.normal + a.rough + a.albedo + a.negTag + a.emptyTag + a.badGi +
      a.badRt + a.shadow + a.fbBright + a.implausible;
  const bool balanced = m.attempts == w.scheduled && drops + m.candidatesValid == total &&
      a.k2Used + a.fbUsed == m.candidatesValid &&
      a.dirUsed + a.dirNoSun + a.dirAngle + a.dirDim + a.dirLow + a.dirHigh + a.dirBad == a.k2Used &&
      a.envUsed + a.envNonFinite + a.envBright == m.candidatesValid;
  char buf[640];
  std::snprintf(buf, sizeof(buf),
      "[LOD-NN-REJECT] frame=%u total=%u valid=%u rejected=%u balanced=%u "
      "sparse=%u depth=%u near=%u far=%u landing=%u overlap=%u normal=%u rough=%u "
      "albedo=%u negTag=%u emptyTag=%u badGi=%u badRt=%u shadow=%u fbBright=%u implausible=%u",
      w.frame,total,m.candidatesValid,drops,balanced ? 1u : 0u,a.sparse,a.depth,a.nearCut,
      a.farCut,a.landing,a.overlap,a.normal,a.rough,a.albedo,a.negTag,a.emptyTag,
      a.badGi,a.badRt,a.shadow,a.fbBright,a.implausible);
  RTLog(std::string(buf));
  std::snprintf(buf, sizeof(buf),
      "[LOD-NN-TAG] frame=%u k2Seen=%u mode2=%u plain=%u history=%u nonFinite=%u "
      "negative=%u negRgbFinite=%u negRgbLit=%u negGuided=%u negBorrowed=%u negAperture=%u",
      w.frame,a.k2Seen,a.tagDebug,a.tagPlain,a.tagHistory,a.tagBad,a.negTag,a.negRgbFinite,
      a.negRgbLit,a.negGuided,a.negBorrowed,a.negAperture);
  RTLog(std::string(buf));
  std::snprintf(buf, sizeof(buf),
      "[LOD-NN-LABEL] frame=%u k2=%u fallback=%u downWeight=%u giClip=%u aoDefault=%u "
      "envUsed=%u envClip=%u envNonFinite=%u envBright=%u dirBeforeGiLimit=%u "
      "dirUsed=%u dirClip=%u dirNoSun=%u dirAngle=%u dirDim=%u dirLow=%u dirHigh=%u dirBad=%u",
      w.frame,a.k2Used,a.fbUsed,a.downWeight,a.giClip,a.aoDefault,a.envUsed,a.envClip,
      a.envNonFinite,a.envBright,a.dirBeforeGi,a.dirUsed,a.dirClip,a.dirNoSun,a.dirAngle,
      a.dirDim,a.dirLow,a.dirHigh,a.dirBad);
  RTLog(std::string(buf));
  const auto &r = m.refill;
  const uint32_t runs = r[0]+r[1], budget = r[0]*4096u+r[1]*8192u;
  const uint32_t used = r[3]+r[5];
  const bool refillOk = r[3]+r[11]==a.dirUsed && r[2]<=budget && r[4]<=r[2] &&
      r[5]<=r[4] && r[5]<=256u*runs && r[6]+runs<=m.accepted &&
      r[6]<=r[7] && r[7]<=r[6]+runs && r[9]<=r[8] && r[8]<=m.accepted &&
      r[10]>=used && r[10]<=10u*used;
  std::snprintf(buf,sizeof(buf),
      "[LOD-NN-REFILL] frame=%u updates=%u target=256 scan4k=%u scan8k=%u budget=%u "
      "tested=%u eligible=%u base=%u added=%u used=%u weight=%.1f "
      "targetBefore=%u targetAfter=%u emptyBefore=%u emptyAfter=%u rejectedBase=%u balanced=%u",
      w.frame,m.accepted,r[0],r[1],budget,r[2],r[4],r[3],r[5],used,0.1*r[10],
      r[6],r[7],r[8],r[9],r[11],refillOk?1u:0u);
  RTLog(std::string(buf));
}

// Unclipped linear comparison in head space: irradiance, direct Y and the
// existing surface-radiance proxy. No final material, AO or water compositing.
void logNnLinear(const LodNnMetaReadback &m, const NnWindow &w) {
  const auto &c = m.clip;
  const auto &a = m.audit;
  char buf[768];
  if (m.attempts) {
    std::snprintf(buf, sizeof(buf),
        "[LOD-NN-CLIP] frame=%u giN=%u giClip=%u darkOnly=%u brightOnly=%u mixed=%u "
        "luma=%u lumaLo=%u lumaHi=%u chroma=%u chromaLo=%u chromaHi=%u chromaBoth=%u "
        "out=%u outLo=%u outHi=%u outBoth=%u giCap12=%u envN=%u envClip=%u "
        "envLoOnly=%u envHiOnly=%u envBoth=%u envCap6=%u balanced=%u",
        w.frame,m.candidatesValid,a.giClip,c.giDark,c.giBright,c.giMixed,
        c.giLumaLo+c.giLumaHi,c.giLumaLo,c.giLumaHi,
        c.giChromaLo+c.giChromaHi-c.giChromaBoth,c.giChromaLo,c.giChromaHi,c.giChromaBoth,
        c.giOutLo+c.giOutHi-c.giOutBoth,c.giOutLo,c.giOutHi,c.giOutBoth,
        c.giCap12,a.envUsed,a.envClip,c.envLo-c.envBoth,c.envHi-c.envBoth,c.envBoth,c.envCap6,
        (c.giDark+c.giBright+c.giMixed == a.giClip &&
         c.envLo+c.envHi-c.envBoth == a.envClip) ? 1u : 0u);
    RTLog(std::string(buf));
  }
  constexpr const char *names[] = {"gi","directY","envProxy"};
  for (unsigned head = 0; head < 3; ++head) {
    const auto &bins = m.ratioBins[head];
    uint32_t trainN = 0;
    for (auto count : bins) trainN += count;
    const uint32_t eligible = head == 0 ? m.candidatesValid :
                              head == 1 ? a.dirUsed : a.envUsed;
    auto percentile = [&](unsigned pct) {
      if (!trainN) return -1.0;
      const uint32_t rank = (trainN * pct + 99u) / 100u;
      uint32_t sum = 0;
      for (unsigned j = 0; j <= 1024; ++j) {
        sum += bins[j];
        if (sum >= rank) return std::exp2((double(j)-512.0)/32.0);
      }
      return -1.0;
    };
    // Fit a single multiplier per head using the training window only.
    const double gain = percentile(50);
    if (m.attempts) {
      std::snprintf(buf, sizeof(buf),
          "[LOD-NN-RATIO] frame=%u head=%s trainN=%u omitted=%u "
          "p05=%.7g p25=%.7g p50=%.7g p75=%.7g p95=%.7g edgeLo=%u edgeHi=%u",
          w.frame,names[head],trainN,eligible-trainN,percentile(5),percentile(25),
          gain,percentile(75),percentile(95),bins[0],bins[1024]);
      RTLog(std::string(buf));
    }
    if (w.nightNow || !m.trainStep) continue;
    uint32_t n = 0, bad = 0, mismatch = 0, rawWins = 0, emaWins = 0;
    double base = 0, fixed = 0, raw = 0, ema = 0;
    for (const auto &p : m.pairs) {
      if (p.rawEnv[3] != p.emaEnv[3]) { ++mismatch; continue; }
      if (!p.rawEnv[3] || (head == 1 && !(p.giBase[3] > 0)) ||
          (head == 2 && !p.envRef[3])) continue;
      const bool env = head == 2;
      const float *ref = env ? p.envRef : p.giRef;
      const float *src = env ? p.envBase : p.giBase;
      const float *r = env ? p.rawEnv : p.rawGi;
      const float *e = env ? p.emaEnv : p.emaGi;
      const unsigned first = head == 1 ? 3u : 0u;
      const unsigned channels = head == 1 ? 1u : 3u;
      double b = 0, f = 0, x = 0, y = 0;
      for (unsigned k = first; k < first + channels; ++k) {
        const double target = ref[k], value = src[k];
        b += std::abs(target-value);
        if (trainN) f += std::abs(target-value*gain);
        x += std::abs(target-value*r[k]);
        y += std::abs(target-value*e[k]);
      }
      if (!std::isfinite(b+f+x+y)) { ++bad; continue; }
      base += b/channels;
      fixed += f/channels;
      raw += x/channels;
      ema += y/channels;
      if (trainN && x < f) ++rawWins;
      if (trainN && y < f) ++emaWins;
      ++n;
    }
    auto mean = [n](double v) { return n ? v/n : -1.0; };
    auto improvement = [](double model, double baseline) -> std::string {
      if (baseline <= 0) return "NA";
      return std::to_string(100.0*(1.0-model/baseline));
    };
    std::snprintf(buf, sizeof(buf),
        "[LOD-NN-LINEAR] frame=%u step=%u head=%s n=%u nonFinite=%u pairMismatch=%u "
        "baseMAE=%.8g constGain=%.7g constMAE=%.8g rawMAE=%.8g emaMAE=%.8g "
        "constVsBasePct=%s rawVsBasePct=%s emaVsBasePct=%s rawVsConstPct=%s emaVsConstPct=%s "
        "constPairs=%u rawBeatsConst=%u emaBeatsConst=%u",
        w.frame,m.trainStep,names[head],n,bad,mismatch,mean(base),gain,
        trainN ? mean(fixed) : -1.0,mean(raw),mean(ema),
        trainN ? improvement(fixed,base).c_str() : "NA",improvement(raw,base).c_str(),
        improvement(ema,base).c_str(),improvement(raw,fixed).c_str(),
        improvement(ema,fixed).c_str(),trainN ? n : 0u,rawWins,emaWins);
    RTLog(std::string(buf));
  }
}

void logLodDirectAudit(const DirectCounts &d, const NnWindow &w) {
  if (!w.probes && !w.unavailable) return;
  const bool balanced = d.total == w.probes*8192u &&
      d.total == d.inactive+d.depth+d.landing+d.normal+d.rough+d.albedo+d.surface &&
      d.surface == d.noSun+d.angle+d.dim+d.bad+d.eligible &&
      d.eligible == d.low+d.high+d.pass &&
      d.pass == d.giInvalid+d.giLimit+d.kept &&
      d.eligible == d.splitMissing+d.splitBad+d.splitN &&
      d.splitN == d.diffLow+d.diffHigh+d.diffPass &&
      d.eligible == d.shadowLit+d.shadowDark+d.shadowEdge+d.shadowUnknown;
  auto tiles = [](uint32_t bits) {
    unsigned n = 0;
    while (bits) { bits &= bits-1u; ++n; }
    return n;
  };
  auto pct = [](uint32_t n,uint32_t den) { return den ? 100.0*n/den : -1.0; };
  char line[768];
  std::snprintf(line,sizeof(line),
      "[LOD-DIRECT-COVER] frame=%u probes=%u unavailable=%u sparseProbes=%u noGi=%u "
      "total=%u inactive=%u depth=%u landing=%u normal=%u rough=%u albedo=%u surface=%u "
      "noSun=%u angle=%u dim=%u bad=%u eligible=%u low=%u high=%u mixedZero=%u "
      "pass=%u giInvalid=%u giLimit=%u kept=%u passPctSurface=%.4f passPctScreen=%.4f "
      "surfaceTiles=%u eligibleTiles=%u passTiles=%u keptTiles=%u balanced=%u",
      w.frame,w.probes,w.unavailable,w.sparseProbes,w.noGi,d.total,d.inactive,d.depth,
      d.landing,d.normal,d.rough,d.albedo,d.surface,d.noSun,d.angle,d.dim,d.bad,d.eligible,
      d.low,d.high,d.mixedZero,d.pass,d.giInvalid,d.giLimit,d.kept,pct(d.pass,d.surface),
      pct(d.pass,d.total),tiles(d.surfaceMask),tiles(d.eligibleMask),tiles(d.passMask),
      tiles(d.keptMask),balanced ? 1u : 0u);
  RTLog(std::string(line));
  auto mean = [&](uint32_t v) { return d.splitN ? double(v)/(128.0*d.splitN) : -1.0; };
  std::snprintf(line,sizeof(line),
      "[LOD-DIRECT-SOURCE] frame=%u captured=%u missing=%u invalid=%u n=%u "
      "diffZero=%u bothZero=%u specPositive=%u residualPositive=%u specGt10pct=%u residualGt10pct=%u "
      "diffLow=%u diffHigh=%u diffPass=%u solarSumPass=%u mixedPass=%u diffOnly=%u mixedOnly=%u "
      "preChanged=%u diffY=%.6f specY=%.6f residualY=%.6f mixedY=%.6f diffRatio=%.6f mixedRatio=%.6f",
      w.frame,w.captured,d.splitMissing,d.splitBad,d.splitN,d.diffZero,d.zero,d.specPositive,
      d.otherPositive,d.brightSpec,d.brightOther,d.diffLow,d.diffHigh,d.diffPass,d.sumPass,
      d.diffPass-d.diffOnly+d.mixedOnly,d.diffOnly,d.mixedOnly,d.preChanged,
      mean(d.sumDiffQ),mean(d.sumSpecQ),mean(d.sumOtherQ),mean(d.sumFullQ),
      mean(d.sumDiffRatioQ),mean(d.sumRatioQ));
  RTLog(std::string(line));
  std::snprintf(line,sizeof(line),
      "[LOD-DIRECT-SHADOW] frame=%u proxy=farMap lit=%u dark=%u edge=%u unknown=%u "
      "litLow=%u darkLow=%u litPass=%u darkPass=%u litTiles=%u litPassPct=%.3f darkPassPct=%.3f",
      w.frame,d.shadowLit,d.shadowDark,d.shadowEdge,d.shadowUnknown,d.litLow,d.darkLow,
      d.litPass,d.darkPass,tiles(d.litMask),pct(d.litPass,d.shadowLit),pct(d.darkPass,d.shadowDark));
  RTLog(std::string(line));
  // Low includes zero. Recover the unresolved bins from the same census.
  const auto other = [](uint32_t total, uint32_t a, uint32_t b) {
    return total >= a+b ? total-a-b : 0u;
  };
  const auto uz = other(d.mixedZero,d.clearZero,d.blockedZero);
  const auto ul = other(d.low,d.clearLow,d.blockedLow);
  const auto up = other(d.pass,d.clearPass,d.blockedPass);
  const bool rayBalanced = d.rayClear+d.rayBlocked+d.rayUnresolved == d.eligible &&
      d.clearZero+d.blockedZero+uz == d.mixedZero && d.clearLow+d.blockedLow+ul == d.low &&
      d.clearPass+d.blockedPass+up == d.pass &&
      uz <= ul && ul+up <= d.rayUnresolved &&
      d.clearZero <= d.clearLow && d.clearLow+d.clearPass <= d.rayClear &&
      d.blockedZero <= d.blockedLow && d.blockedLow+d.blockedPass <= d.rayBlocked;
  std::snprintf(line,sizeof(line),
      "[LOD-DIRECT-VIS] frame=%u proxy=nearTLAS eligible=%u clear=%u blocked=%u unresolved=%u "
      "clearZero=%u blockedZero=%u unresolvedZero=%u clearLow=%u blockedLow=%u unresolvedLow=%u "
      "clearPass=%u blockedPass=%u unresolvedPass=%u resolvedPct=%.2f blockedOfLowPct=%.2f "
      "blockedOfZeroPct=%.2f clearPassPct=%.2f blockedPassPct=%.2f balanced=%u",
      w.frame,d.eligible,d.rayClear,d.rayBlocked,d.rayUnresolved,
      d.clearZero,d.blockedZero,uz,d.clearLow,d.blockedLow,ul,d.clearPass,d.blockedPass,up,
      pct(d.rayClear+d.rayBlocked,d.eligible),pct(d.blockedLow,d.low),pct(d.blockedZero,d.mixedZero),
      pct(d.clearPass,d.rayClear),pct(d.blockedPass,d.rayBlocked),rayBalanced ? 1u : 0u);
  RTLog(std::string(line));
  // The first 17 bins partition each group. Partial taps and mixed subsets
  // are supplemental. "visible" is a residual, not proof of a lighting bug.
  const char *groups[] = {"eligible","low","clearLow","unresolvedLow","zero","clearZero"};
  const uint32_t expected[] = {d.eligible,d.low,d.clearLow,ul,d.mixedZero,d.clearZero};
  for (unsigned i=0; i<6; ++i) {
    const auto &b = d.causes[i];
    uint32_t n = 0;
    for (unsigned j=0; j<17; ++j) n += b[j];
    const bool ok = rayBalanced && n==expected[i] && b[18]<=b[6] && b[19]<=b[6] &&
        b[17]<=b[7]+b[8]+b[9]+b[10]+b[11]+b[12];
    std::snprintf(line,sizeof(line),
        "[LOD-DIRECT-CAUSE] frame=%u group=%s n=%u missing=%u nearBlocked=%u alphaBlocked=%u "
        "voxelBlocked=%u farBlocked=%u glassStop=%u mixedBlocked=%u visible=%u "
        "transmittanceZero=%u pomZero=%u angleRejected=%u radianceZero=%u brdfZero=%u "
        "nearMap=%u sunSkipped=%u compactCull=%u umbraCull=%u "
        "partial=%u mixedWithVoxel=%u mixedWithFar=%u taggedPct=%.2f balanced=%u",
        w.frame,groups[i],n,b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],
        b[10],b[11],b[12],b[13],b[14],b[15],b[16],b[17],b[18],b[19],pct(n-b[0],n),ok?1u:0u);
    RTLog(std::string(line));
  }
}

void logNnWindow(const LodNnMetaReadback &m, const NnWindow &w) {
  double total = 0, peak = 0;
  uint32_t timed = 0;
  if (g_nnTimer && w.samples) {
    uint64_t ticks[5 * kNnPairs][2]{};
    VkResult result = vkGetQueryPoolResults(g_device, g_nnTimer,
        w.bank * 5u * kNnPairs, 5u * w.samples, sizeof(ticks), ticks,
        sizeof(ticks[0]), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    if (result == VK_SUCCESS || result == VK_NOT_READY) {
      struct Stage { double base{}, refill{}, adam{}, finish{}, peak{}; uint32_t n{}, added{}; };
      Stage stats[4]{}; // no scan, 4K, 8K, all
      for (uint32_t sample=0;sample<w.samples;++sample) {
        const auto *t=ticks+5u*sample;
        if(!t[0][1]||!t[1][1]||!t[2][1]||!t[3][1]||!t[4][1]) continue;
        auto elapsed=[&](unsigned i){return double((t[i+1][0]-t[i][0])&g_nnTickMask)*g_nnTickMs;};
        const double base=elapsed(0), refill=elapsed(1), adam=elapsed(2), finish=elapsed(3);
        const double ms=base+refill+adam+finish;
        const uint32_t bucket=m.timing[sample]>>16u, added=m.timing[sample]&65535u;
        if(bucket>2u || added>256u) continue;
        for(unsigned k : {bucket,3u}) {
          auto &s=stats[k];
          s.base+=base; s.refill+=refill; s.adam+=adam; s.finish+=finish;
          s.peak=std::max(s.peak,refill); s.added+=added; ++s.n;
        }
        total+=ms; peak=std::max(peak,ms); ++timed;
      }
      const char *names[]={"noScan","4k","8k","all"};
      for(unsigned k=0;k<4;++k) {
        const auto &s=stats[k];
        if(!s.n) continue;
        char msg[448];
        std::snprintf(msg,sizeof(msg),
            "[LOD-NN-GPU] frame=%u budget=%s timed=%u baseTrainMs=%.6f refillMs=%.6f "
            "adamMs=%.6f finalizeMs=%.6f refillPeakMs=%.6f sampledAdded=%u refillMsPer1k=%.6f",
            w.frame,names[k],s.n,s.base/s.n,s.refill/s.n,s.adam/s.n,s.finish/s.n,
            s.peak,s.added,s.added?1000.0*s.refill/s.added:-1.0);
        RTLog(std::string(msg));
      }
    }
  }
  const char *state = w.nightNow ? "night_rt" :
      !m.attempts ? "cadence" : m.lastAttemptValid < 32 ? "low_valid" : "active";
  char buf[512];
  std::snprintf(buf, sizeof(buf),
      "[LOD-NN-DIAG] frame=%u step=%u state=%s frames=%u nightPaused=%u cadenceSkip=%u "
      "attempts=%u updates=%u lowValid=%u lastAttemptValid=%u avgValid=%.1f "
      "trainGpuMs=%.4f peakMs=%.4f timed=%u/%u fastFrames=%u extraAttempts=%u",
      w.frame, m.trainStep, state, w.frames, w.night, w.frames-w.night-w.scheduled,
      m.attempts, m.accepted, m.attempts-m.accepted, m.lastAttemptValid,
      m.attempts ? double(m.candidatesValid)/m.attempts : -1.0,
      timed ? total/timed : -1.0, timed ? peak : -1.0, timed, w.samples,
      w.fastFrames, w.extraAttempts);
  RTLog(std::string(buf));
  if (m.attempts || w.scheduled) logNnAudit(m, w);
  logLodDirectAudit(m.direct, w);
  if(w.probes) for(unsigned i=0;i<2;++i) {
    const auto &f=m.factors[i];
    const uint32_t visible=m.direct.causes[0][7], low=m.direct.causes[1][7];
    const uint32_t expected=i?low:visible-low;
    auto mean=[&](unsigned j){return f[0]?double(f[j])/(1024.0*f[0]):-1.0;};
    const bool ok=f[0]+f[1]+f[2]==expected &&
        (!i || f[25]+f[26]+f[27]+f[28]+f[29]+f[30]==f[0]);
    std::snprintf(buf,sizeof(buf),
        "[LOD-DIRECT-FACTOR] frame=%u group=%s expected=%u n=%u missing=%u invalid=%u "
        "ratio=%.5f cloudTrans=%.5f shadowTrans=%.5f pomFactor=%.5f waterTrans=%.5f "
        "brdfFactor=%.5f normalRatio=%.5f sunScaleRatio=%.5f balanced=%u",
        w.frame,i?"visibleLow":"visibleNonLow",expected,f[0],f[1],f[2],mean(24),
        mean(3),mean(4),mean(5),mean(6),mean(7),mean(8),mean(9),ok?1u:0u);
    RTLog(std::string(buf));
    if(i) {
      std::snprintf(buf,sizeof(buf),
          "[LOD-DIRECT-RECOVER] frame=%u n=%u lowCloud=%u lowShadow=%u lowPom=%u lowWater=%u "
          "lowMaterial=%u lowNormal=%u lowSun=%u recoverCloud=%u recoverShadow=%u recoverPom=%u "
          "recoverWater=%u recoverMaterial=%u recoverNormal=%u recoverSun=%u "
          "bins05_10_15_25_35_45=%u,%u,%u,%u,%u,%u",
          w.frame,f[0],f[10],f[11],f[12],f[13],f[14],f[15],f[16],f[17],f[18],f[19],
          f[20],f[21],f[22],f[23],f[25],f[26],f[27],f[28],f[29],f[30]);
      RTLog(std::string(buf));
    }
  }
  logNnLinear(m, w);
  if (w.nightNow || !m.trainStep) return;
  for (unsigned i = 0; i < 2; ++i) {
    const auto &v = m.metrics[i];
    auto mae = [&](unsigned h) { return v[h] ? double(v[h+1])/(65536.0*v[h]) : -1.0; };
    std::snprintf(buf, sizeof(buf),
        "[LOD-NN-VAL] frame=%u step=%u weights=%s giMAE=%.5f giN=%u "
        "directMAE=%.5f directN=%u envMAE=%.5f envN=%u nonFinite=%u",
        w.frame, m.trainStep, i ? "ema" : "raw", mae(0), v[0], mae(2), v[2],
        mae(4), v[4], v[6]);
    RTLog(std::string(buf));
    // Same finite validation pairs and target units as VAL. Negative gains are valid.
    const auto &b = m.comparison[i];
    constexpr const char *heads[] = {"gi", "direct", "env"};
    for (unsigned h = 0; h < 6; h += 2) {
      char gain[48] = "NA";
      char win[32] = "NA";
      if (v[h] && b[h])
        std::snprintf(gain, sizeof(gain), "%.3f", 100.0 * (1.0 - double(v[h+1])/b[h]));
      if (v[h])
        std::snprintf(win, sizeof(win), "%.3f", 100.0 * b[h+1]/v[h]);
      std::snprintf(buf, sizeof(buf),
          "[LOD-NN-BASE] frame=%u step=%u weights=%s head=%s n=%u "
          "baseMAE=%.6f modelMAE=%.6f improvementPct=%s wins=%u winPct=%s",
          w.frame, m.trainStep, i ? "ema" : "raw", heads[h/2], v[h],
          v[h] ? double(b[h])/(65536.0*v[h]) : -1.0, mae(h), gain, b[h+1], win);
      RTLog(std::string(buf));
    }
  }
}
VkPipeline g_lodNnFinalizePipeline = VK_NULL_HANDLE;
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
void *g_lodNnReadbackMapped = nullptr;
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
VkImageView g_lodNnBoundLodShadow = VK_NULL_HANDLE;
VkImageView g_lodNnBoundCloudDome = VK_NULL_HANDLE;
VkAccelerationStructureKHR g_lodNnBoundAuditTlas = VK_NULL_HANDLE;

void destroyLodNnBuffer(VkBuffer &buf, VkDeviceMemory &mem) {
  if (buf != VK_NULL_HANDLE) {
    vkDestroyBuffer(g_device, buf, nullptr);
    buf = VK_NULL_HANDLE;
  }
  if (mem != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, mem, nullptr);
    mem = VK_NULL_HANDLE;
  }
}

void destroyOrionLodNeuralResources() {
  if (g_device != VK_NULL_HANDLE) {
    if (g_directReady) vkDestroyEvent(g_device, g_directReady, nullptr);
    if (g_lodNnReadbackMapped != nullptr) {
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
    destroyLodImage2D(g_lodNnDummyR8uiImage, g_lodNnDummyR8uiMemory,
                      g_lodNnDummyR8uiView);

    if (g_directAudit) vkDestroyPipeline(g_device, g_directAudit, nullptr);
    g_directAudit = VK_NULL_HANDLE;
    g_directSnapshot = 0;
    g_directCaptured = false;
    for (auto &p : g_nnValidation) {
      if (p) vkDestroyPipeline(g_device, p, nullptr);
      p = VK_NULL_HANDLE;
    }
    if (g_nnTimer) vkDestroyQueryPool(g_device, g_nnTimer, nullptr);
    g_nnTimer = VK_NULL_HANDLE;
    g_nnWindow = g_nnPending = {};
    if (g_lodNnRefillPipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(g_device, g_lodNnRefillPipeline, nullptr);
      g_lodNnRefillPipeline = VK_NULL_HANDLE;
    }
    if (g_lodNnTrainPipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(g_device, g_lodNnTrainPipeline, nullptr);
      g_lodNnTrainPipeline = VK_NULL_HANDLE;
    }
    if (g_lodNnAdamPipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(g_device, g_lodNnAdamPipeline, nullptr);
      g_lodNnAdamPipeline = VK_NULL_HANDLE;
    }
    if (g_lodNnFinalizePipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(g_device, g_lodNnFinalizePipeline, nullptr);
      g_lodNnFinalizePipeline = VK_NULL_HANDLE;
    }
    if (g_lodNnInferPipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(g_device, g_lodNnInferPipeline, nullptr);
      g_lodNnInferPipeline = VK_NULL_HANDLE;
    }
    if (g_lodNnPipeLayout != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(g_device, g_lodNnPipeLayout, nullptr);
      g_lodNnPipeLayout = VK_NULL_HANDLE;
    }
    if (g_lodNnDescPool != VK_NULL_HANDLE) {
      vkDestroyDescriptorPool(g_device, g_lodNnDescPool, nullptr);
      g_lodNnDescPool = VK_NULL_HANDLE;
      g_lodNnDescSet = VK_NULL_HANDLE;
    }
    if (g_lodNnSetLayout != VK_NULL_HANDLE) {
      vkDestroyDescriptorSetLayout(g_device, g_lodNnSetLayout, nullptr);
      g_lodNnSetLayout = VK_NULL_HANDLE;
    }
  }
  g_lodNnPipelinesFailed = false;
  g_lodNnHasReadback = false;
  g_lodNnLogCounter = 0u;
  g_lodLightCadence = {};
  g_directReady = VK_NULL_HANDLE;
  g_directPending = g_directDiscard = false;
  g_directRecovery = {};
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
  g_lodNnBoundLodShadow = VK_NULL_HANDLE;
  g_lodNnBoundCloudDome = VK_NULL_HANDLE;
  g_lodNnBoundAuditTlas = VK_NULL_HANDLE;
  g_lodNeuralResetRequested.store(true);
}

// One packed correction + frame/depth/face per pixel, ping-ponged.
// 6 face directions x 4 colour families, then 16 diagnostic words.
static constexpr VkDeviceSize kBandBytes = (24u*16u + 16u)*sizeof(uint32_t);
static uint32_t g_seamEpoch = UINT32_MAX;
static uint32_t g_seamWidth = 0, g_seamHeight = 0;
static_assert(kDirectBufferBytes == 964288u);
bool ensureOrionLodNeuralResources(uint32_t width, uint32_t height) {
  if (g_lodNnPipelinesFailed) {
    return false;
  }
  if (g_lodNnTrainPipeline != VK_NULL_HANDLE &&
      g_lodNnRefillPipeline != VK_NULL_HANDLE &&
      g_lodNnAdamPipeline != VK_NULL_HANDLE &&
      g_lodNnFinalizePipeline != VK_NULL_HANDLE &&
      g_nnValidation[0] && g_nnValidation[1] &&
      g_lodNnInferPipeline != VK_NULL_HANDLE &&
      g_lodNnWeightsBuffer != VK_NULL_HANDLE &&
      g_lodNnInferWeightsBuffer != VK_NULL_HANDLE &&
      g_lodNnDummyR8uiView != VK_NULL_HANDLE) {
    return true;
  }

  if (g_lodNnSetLayout == VK_NULL_HANDLE) {
    std::array<VkDescriptorSetLayoutBinding, 25> bindings{};
    bindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    for (uint32_t i = 1u; i <= 7u; ++i) {
      bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    }
    for (uint32_t i = 8u; i <= 11u; ++i) {
      bindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    }
    for (uint32_t i = 12u; i <= 16u; ++i) {
      bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    }
    bindings[17] = {17u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                    VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[18] = {18u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                    VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[19] = {19u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                    VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[20] = {20u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                    VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[21] = {21u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                    VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[22] = {22u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                    VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[23] = {23u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                    VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[24] = {24u, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u,
                    VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo li{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = static_cast<uint32_t>(bindings.size());
    li.pBindings = bindings.data();
    check(
        vkCreateDescriptorSetLayout(g_device, &li, nullptr, &g_lodNnSetLayout),
        "lod neural descriptor set layout failed");
  }

  if (g_lodNnDescPool == VK_NULL_HANDLE) {
    VkDescriptorPoolSize poolSizes[5]{
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 11u},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 6u},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6u},
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u}};
    VkDescriptorPoolCreateInfo pi{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = 1u;
    pi.poolSizeCount = 5u;
    pi.pPoolSizes = poolSizes;
    check(vkCreateDescriptorPool(g_device, &pi, nullptr, &g_lodNnDescPool),
          "lod neural descriptor pool failed");

    VkDescriptorSetAllocateInfo ai{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g_lodNnDescPool;
    ai.descriptorSetCount = 1u;
    ai.pSetLayouts = &g_lodNnSetLayout;
    check(vkAllocateDescriptorSets(g_device, &ai, &g_lodNnDescSet),
          "lod neural descriptor set alloc failed");
  }

  if (g_lodNnPipeLayout == VK_NULL_HANDLE) {
    VkPushConstantRange pcRange{VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                                sizeof(LodNnPushConstants)};
    VkPipelineLayoutCreateInfo pli{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1u;
    pli.pSetLayouts = &g_lodNnSetLayout;
    pli.pushConstantRangeCount = 1u;
    pli.pPushConstantRanges = &pcRange;
    check(vkCreatePipelineLayout(g_device, &pli, nullptr, &g_lodNnPipeLayout),
          "lod neural pipeline layout failed");
  }

  auto makeCompPipe = [](const char *path, VkPipeline &outPipe) -> bool {
    if (outPipe != VK_NULL_HANDLE)
      return true;
    const std::vector<uint8_t> spv = loadSpv(path);
    if (spv.empty()) {
      RTLog(std::string("[ORION-LOD-NN] missing spv: ") + path);
      return false;
    }
    VkShaderModule mod = createShaderModule(g_device, spv);
    VkComputePipelineCreateInfo ci{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = mod;
    ci.stage.pName = "main";
    ci.layout = g_lodNnPipeLayout;
    VkResult res = vkCreateComputePipelines(g_device, VK_NULL_HANDLE, 1u, &ci,
                                            nullptr, &outPipe);
    vkDestroyShaderModule(g_device, mod, nullptr);
    if (res != VK_SUCCESS) {
      RTLog(std::string("[ORION-LOD-NN] pipeline create failed: ") + path);
      return false;
    }
    return true;
  };

  if (!makeCompPipe("shaders/lod_neural_train.comp.spv",
                    g_lodNnTrainPipeline) ||
      !makeCompPipe("shaders/lod_neural_refill.comp.spv", g_lodNnRefillPipeline) ||
      !makeCompPipe("shaders/lod_neural_validate.comp.spv", g_nnValidation[0]) ||
      !makeCompPipe("shaders/lod_neural_validate_ema.comp.spv", g_nnValidation[1]) ||
      !makeCompPipe("shaders/lod_neural_adam.comp.spv", g_lodNnAdamPipeline) ||
      !makeCompPipe("shaders/lod_neural_finalize.comp.spv",
                    g_lodNnFinalizePipeline) ||
      !makeCompPipe("shaders/lod_neural_infer.comp.spv",
                    g_lodNnInferPipeline)) {
    g_lodNnPipelinesFailed = true;
    return false;
  }

  // Optional probe failure must not disable the production path.
  makeCompPipe("shaders/lod_direct_audit.comp.spv", g_directAudit);
  if (!g_nnTimer) initNnTimer();
  if (g_lodNnDummyR8uiImage == VK_NULL_HANDLE) {
    createLodImage2D(1u, 1u, VK_FORMAT_R8_UINT,
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                         VK_IMAGE_USAGE_STORAGE_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT, g_lodNnDummyR8uiImage,
                     g_lodNnDummyR8uiMemory, g_lodNnDummyR8uiView);

    VkCommandBufferAllocateInfo cai{
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = g_rtCommandPool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1u;
    VkCommandBuffer initCmd = VK_NULL_HANDLE;
    check(vkAllocateCommandBuffers(g_device, &cai, &initCmd),
          "lod nn dummy r8ui cmd alloc failed");

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(initCmd, &bi),
          "lod nn dummy r8ui cmd begin failed");

    VkImageMemoryBarrier toDst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toDst.image = g_lodNnDummyR8uiImage;
    toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(initCmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                         nullptr, 1u, &toDst);

    VkClearColorValue zero{};
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    vkCmdClearColorImage(initCmd, g_lodNnDummyR8uiImage,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1u,
                         &range);

    VkImageMemoryBarrier toGen = toDst;
    toGen.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toGen.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    toGen.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toGen.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(initCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 1u, &toGen);

    check(vkEndCommandBuffer(initCmd), "lod nn dummy r8ui cmd end failed");
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &initCmd;
    check(vkQueueSubmit(g_queue, 1u, &si, VK_NULL_HANDLE),
          "lod nn dummy r8ui submit failed");
    check(vkQueueWaitIdle(g_queue), "lod nn dummy r8ui wait failed");
    vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &initCmd);
  }

  if (g_lodNnWeightsBuffer == VK_NULL_HANDLE) {
    createBuffer(g_device, g_physicalDevice, LOD_NN_WEIGHTS_BYTES,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_lodNnWeightsBuffer,
                 g_lodNnWeightsMemory, false);
    createBuffer(g_device, g_physicalDevice, LOD_NN_WEIGHTS_BYTES,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_lodNnInferWeightsBuffer,
                 g_lodNnInferWeightsMemory, false);
    createBuffer(g_device, g_physicalDevice, LOD_NN_ADAM_BYTES,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_lodNnAdamBuffer,
                 g_lodNnAdamMemory, false);
    createBuffer(g_device, g_physicalDevice, LOD_NN_GRADS_BYTES,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_lodNnGradsBuffer,
                 g_lodNnGradsMemory, false);
    g_seamEpoch = UINT32_MAX;
    g_seamWidth = g_seamHeight = 0;
    createBuffer(g_device, g_physicalDevice, kDirectBufferBytes + kBandBytes,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, g_lodNnMetaBuffer,
                 g_lodNnMetaMemory, false);
    const VkDeviceAddress metaAddress = getBufferDeviceAddress(g_device, g_lodNnMetaBuffer);
    g_directSnapshot = metaAddress ? metaAddress + LOD_NN_META_BYTES : 0;

    createBuffer(g_device, g_physicalDevice, LOD_NN_WEIGHTS_BYTES,
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                 g_lodNnInitStagingBuffer, g_lodNnInitStagingMemory, true);
    void *initPtr = nullptr;
    check(vkMapMemory(g_device, g_lodNnInitStagingMemory, 0u,
                      LOD_NN_WEIGHTS_BYTES, 0u, &initPtr),
          "lod neural init staging map failed");
    std::memset(initPtr, 0, static_cast<size_t>(LOD_NN_WEIGHTS_BYTES));
    float *wInit = static_cast<float *>(initPtr);
    uint32_t rng = 0x9E3779B9u;
    auto nextSigned = [&rng]() -> float {
      rng = rng * 1664525u + 1013904223u;
      return static_cast<float>((rng >> 8u) & 0xFFFFu) * (2.0f / 65535.0f) -
             1.0f;
    };
    const float lim0 = std::sqrt(6.0f / (20.0f + 24.0f));
    for (uint32_t i = 0u; i < 480u; ++i) {
      const uint32_t col = i % 20u;
      wInit[i] = nextSigned() * lim0 * ((col >= 16u) ? 0.35f : 1.0f);
    }
    const float lim1 = std::sqrt(6.0f / (24.0f + 24.0f));
    for (uint32_t i = 504u; i < 1080u; ++i) {
      wInit[i] = nextSigned() * lim1;
    }
    for (uint32_t i = LOD_NN_MLP_PARAMS; i < LOD_NN_TOTAL_PARAMS; ++i) {
      wInit[i] = nextSigned() * 0.002f;
    }
    vkUnmapMemory(g_device, g_lodNnInitStagingMemory);

    VkEventCreateInfo eventInfo{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    check(vkCreateEvent(g_device, &eventInfo, nullptr, &g_directReady),
          "lod direct recovery event creation failed");
    createBuffer(g_device, g_physicalDevice, kNnReadbackBytes,
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                 g_lodNnReadbackBuffer, g_lodNnReadbackMemory, true);
    check(vkMapMemory(g_device, g_lodNnReadbackMemory, 0u, kNnReadbackBytes,
                      0u, &g_lodNnReadbackMapped),
          "lod neural readback map failed");
    std::memset(g_lodNnReadbackMapped, 0,
                static_cast<size_t>(LOD_NN_META_BYTES));
    g_lodNeuralResetRequested.store(true);
  }

  return true;
}
} // namespace

// Tail after the capture and tag arrays. Written only on probe frames.
VkDeviceAddress lodFactorAddressForFrame() {
  return g_directSnapshot && g_directAudit && g_lodNnLogCounter%16u==7u &&
         g_lodNeuralMode.load()>0 && !g_lodNeuralResetRequested.load()
      ? g_directSnapshot + 8192u*20u : 0;
}

// Snapshot just before compose repurposes bindings 107/108. The next LOD
// dispatch verifies frame and dimensions before consuming any captured data.
void recordLodDirectCapture(VkCommandBuffer cmd, VkPipeline pipeline,
                            VkPipelineLayout layout, uint32_t width, uint32_t height) {
  g_directCaptured = false;
  if ((g_lodNnLogCounter % 16u) != 7u || !pipeline || !g_directAudit ||
      !g_directSnapshot || !g_cameraUboMapped || !width || !height ||
      g_sceneSkipLodThisFrame || !g_lodLastRenderedSlices || !orionBuiltinLodActive() ||
      g_lodNeuralMode.load() <= 0 || g_lodNeuralResetRequested.load() ||
      !g_nrdDiffuseColorView || !g_nrdSpecularColorView || !g_k2DirectView ||
      !k2DirectIndirectSplitEnabled() || isFarVoxelNightRtActiveThisFrame()) return;
  const auto *cam = static_cast<const CameraUBO *>(g_cameraUboMapped);
  struct CapturePC { uint32_t w,h,frame,flags; VkDeviceAddress address; };
  static_assert(sizeof(CapturePC) == 24);
  const CapturePC push{width,height,cam->frameCount,0u,g_directSnapshot};
  VkMemoryBarrier ready{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  ready.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  ready.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      0,1,&ready,0,nullptr,0,nullptr);
  vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline);
  vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,
                          &g_rayTracingDescriptorSet,0,nullptr);
  vkCmdPushConstants(cmd,layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(push),&push);
  vkCmdDispatch(cmd,128,1,1);
  vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&ready,0,nullptr,0,nullptr);
  g_directCaptured = true;
  g_directFrame = push.frame;
  g_directWidth = width;
  g_directHeight = height;
}

void recordOrionLodNeuralRadiance(VkCommandBuffer cmd, uint32_t renderWidth,
                                  uint32_t renderHeight) {
  const int32_t mode = g_lodNeuralMode.load();
  if (g_lodLastRenderedSlices == 0u || cmd == VK_NULL_HANDLE ||
      !orionBuiltinLodActive() || renderWidth == 0u ||
      renderHeight == 0u || g_cameraUboBuffer == VK_NULL_HANDLE ||
      g_rtOutputView == VK_NULL_HANDLE || g_rtOutputImage == VK_NULL_HANDLE ||
      g_dlssDepthView == VK_NULL_HANDLE || g_dlssDepthImage == VK_NULL_HANDLE ||
      g_rrDiffuseAlbedoView == VK_NULL_HANDLE ||
      g_rrDiffuseAlbedoImage == VK_NULL_HANDLE ||
      g_rrNormalRoughnessView == VK_NULL_HANDLE ||
      g_rrNormalRoughnessImage == VK_NULL_HANDLE ||
      g_rrSpecularHitDistanceView == VK_NULL_HANDLE ||
      g_rrSpecularHitDistanceImage == VK_NULL_HANDLE ||
      g_orionLodColorView == VK_NULL_HANDLE ||
      g_orionLodColorImage == VK_NULL_HANDLE ||
      g_orionLodNormalMatView == VK_NULL_HANDLE ||
      g_orionLodNormalMatImage == VK_NULL_HANDLE ||
      g_orionLodDepthOutView == VK_NULL_HANDLE ||
      g_orionLodDepthOutImage == VK_NULL_HANDLE ||
      g_skyAerialView == VK_NULL_HANDLE || g_hilLutSampler == VK_NULL_HANDLE) {
    return;
  }

  if (!ensureOrionLodNeuralResources(renderWidth,renderHeight)) {
    return;
  }

  const bool hasSkyScat = (g_skyScatteringView != VK_NULL_HANDLE);
  // Binding 9 must match RT binding 43. The sky pass outputs normalized
  // tint in RGB, whereas skyHilTransmittanceToSun needs the physical LUT.
  const bool hasSkyTrans = (g_hilTransmittanceView != VK_NULL_HANDLE);
  const bool hasSkyAerial = (g_skyAerialView != VK_NULL_HANDLE &&
                             g_skyAerialLayout == VK_IMAGE_LAYOUT_GENERAL);
  const bool hasSunFar = (g_sunShadowFarView != VK_NULL_HANDLE &&
                          g_sunShadowFarSampler != VK_NULL_HANDLE &&
                          g_sunShadowFarLayout != VK_IMAGE_LAYOUT_UNDEFINED);

  const VkImageView skyScatView =
      hasSkyScat ? g_skyScatteringView : g_orionLodFallbackAtlasView;
  const VkImageView skyTransView =
      hasSkyTrans ? g_hilTransmittanceView : g_orionLodFallbackAtlasView;
  const VkImageView skyAerialView = g_skyAerialView;
  const VkImageView sunFarView =
      hasSunFar ? g_sunShadowFarView : g_orionLodFallbackAtlasView;

  const bool hasK1Landing =
      k1k2SplitEnabled() && g_k1LandingBuffer != VK_NULL_HANDLE;
  const bool hasK2GiTrace =
      hasK1Landing && k2DirectIndirectSplitEnabled() &&
      g_k2GiTraceView != VK_NULL_HANDLE && g_k2DirectView != VK_NULL_HANDLE &&
      g_cameraUboHost.giHalfParams[0] == 0.0f &&
      g_perfGiBounces.load(std::memory_order_relaxed) > 0u;
  const bool checkSparseMask =
      hasK2GiTrace && g_sparseActiveMaskView != VK_NULL_HANDLE &&
      g_sparseActiveMaskLayout == VK_IMAGE_LAYOUT_GENERAL &&
      sparseRatePercent() > 0 && sparseRatePercent() < 100;

  const VkImageView k2GiView =
      (g_k2GiTraceView != VK_NULL_HANDLE) ? g_k2GiTraceView : g_rtOutputView;
  const VkImageView k2DirView =
      (g_k2DirectView != VK_NULL_HANDLE) ? g_k2DirectView : g_rtOutputView;
  const VkBuffer k1LandingBuf = (g_k1LandingBuffer != VK_NULL_HANDLE)
                                    ? g_k1LandingBuffer
                                    : g_lodNnMetaBuffer;
  const VkImageView sparseMaskView =
      (g_sparseActiveMaskView != VK_NULL_HANDLE &&
       g_sparseActiveMaskLayout == VK_IMAGE_LAYOUT_GENERAL)
          ? g_sparseActiveMaskView
          : g_lodNnDummyR8uiView;

  VkSampler farRtShadowSampler = VK_NULL_HANDLE;
  VkImageView farRtShadowView = VK_NULL_HANDLE;
  const bool hasFarRtShadow =
      getFarVoxelRtShadowSamplerView(farRtShadowSampler, farRtShadowView);
  const bool hasLodSunShadow =
      !hasFarRtShadow &&
      (g_orionLodShadowValid && g_orionLodShadowView != VK_NULL_HANDLE &&
       g_orionLodShadowSampler != VK_NULL_HANDLE);
  VkSampler cloudDomeSampler = VK_NULL_HANDLE;
  VkImageView cloudDomeView = VK_NULL_HANDLE;
  const bool hasCloudReflDome =
      getCloudReflDomeSamplerView(cloudDomeSampler, cloudDomeView);

  const VkImageView lodShadowView =
      hasFarRtShadow ? farRtShadowView
                     : (hasLodSunShadow ? g_orionLodShadowView
                                        : g_orionLodFallbackAtlasView);
  const VkImageView cloudDomeBoundView =
      hasCloudReflDome ? cloudDomeView : g_orionLodFallbackAtlasView;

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
      g_lodNnBoundSunFar != sunFarView || g_lodNnBoundK2Gi != k2GiView ||
      g_lodNnBoundK2Dir != k2DirView || g_lodNnBoundK1Landing != k1LandingBuf ||
      g_lodNnBoundSparseMask != sparseMaskView ||
      g_lodNnBoundSpecHitDist != g_rrSpecularHitDistanceView ||
      g_lodNnBoundLodShadow != lodShadowView ||
      g_lodNnBoundCloudDome != cloudDomeBoundView ||
      g_lodNnBoundAuditTlas != g_tlas) {
    if (g_lodNnBoundRtOut != VK_NULL_HANDLE) {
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
        {VK_NULL_HANDLE, g_orionLodDepthOutView, VK_IMAGE_LAYOUT_GENERAL}};
    VkDescriptorImageInfo sampInfos[4]{
        {g_hilLutSampler, skyScatView,
         hasSkyScat ? VK_IMAGE_LAYOUT_GENERAL
                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {g_hilLutSampler, skyTransView,
         hasSkyTrans ? VK_IMAGE_LAYOUT_GENERAL
                     : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {g_hilLutSampler, skyAerialView,
         hasSkyAerial ? VK_IMAGE_LAYOUT_GENERAL
                      : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {hasSunFar ? g_sunShadowFarSampler : g_orionLodAtlasSampler, sunFarView,
         hasSunFar ? g_sunShadowFarLayout
                   : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkDescriptorBufferInfo ssboInfos[5]{
        {g_lodNnWeightsBuffer, 0u, LOD_NN_WEIGHTS_BYTES},
        {g_lodNnAdamBuffer, 0u, LOD_NN_ADAM_BYTES},
        {g_lodNnGradsBuffer, 0u, LOD_NN_GRADS_BYTES},
        {g_lodNnMetaBuffer, 0u, kDirectBufferBytes + kBandBytes},
        {g_lodNnInferWeightsBuffer, 0u, LOD_NN_WEIGHTS_BYTES}};
    VkDescriptorImageInfo extraImgInfos[4]{
        {VK_NULL_HANDLE, k2GiView, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, k2DirView, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, sparseMaskView, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, g_rrSpecularHitDistanceView, VK_IMAGE_LAYOUT_GENERAL}};
    VkDescriptorImageInfo extraSampInfos[2]{
        {hasFarRtShadow ? farRtShadowSampler
                        : (hasLodSunShadow ? g_orionLodShadowSampler
                                           : g_orionLodAtlasSampler),
         lodShadowView,
         hasFarRtShadow ? VK_IMAGE_LAYOUT_GENERAL
                        : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {hasCloudReflDome ? cloudDomeSampler : g_orionLodAtlasSampler,
         cloudDomeBoundView,
         hasCloudReflDome ? VK_IMAGE_LAYOUT_GENERAL
                          : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkDescriptorBufferInfo landingInfo{k1LandingBuf, 0u, VK_WHOLE_SIZE};

    std::array<VkWriteDescriptorSet, 25> writes{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr,
                 g_lodNnDescSet,
                 0u,
                 0u,
                 1u,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                 nullptr,
                 &camInfo,
                 nullptr};
    for (uint32_t i = 0u; i < 7u; ++i) {
      writes[1u + i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                        nullptr,
                        g_lodNnDescSet,
                        1u + i,
                        0u,
                        1u,
                        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                        &imgInfos[i],
                        nullptr,
                        nullptr};
    }
    for (uint32_t i = 0u; i < 4u; ++i) {
      writes[8u + i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                        nullptr,
                        g_lodNnDescSet,
                        8u + i,
                        0u,
                        1u,
                        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                        &sampInfos[i],
                        nullptr,
                        nullptr};
    }
    for (uint32_t i = 0u; i < 5u; ++i) {
      writes[12u + i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                         nullptr,
                         g_lodNnDescSet,
                         12u + i,
                         0u,
                         1u,
                         VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                         nullptr,
                         &ssboInfos[i],
                         nullptr};
    }
    writes[17] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  g_lodNnDescSet,
                  17u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                  &extraImgInfos[0],
                  nullptr,
                  nullptr};
    writes[18] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  g_lodNnDescSet,
                  18u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                  &extraImgInfos[1],
                  nullptr,
                  nullptr};
    writes[19] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  g_lodNnDescSet,
                  19u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                  nullptr,
                  &landingInfo,
                  nullptr};
    writes[20] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  g_lodNnDescSet,
                  20u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                  &extraImgInfos[2],
                  nullptr,
                  nullptr};
    writes[21] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  g_lodNnDescSet,
                  21u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                  &extraImgInfos[3],
                  nullptr,
                  nullptr};
    writes[22] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  g_lodNnDescSet,
                  22u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                  &extraSampInfos[0],
                  nullptr,
                  nullptr};
    writes[23] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  nullptr,
                  g_lodNnDescSet,
                  23u,
                  0u,
                  1u,
                  VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                  &extraSampInfos[1],
                  nullptr,
                  nullptr};
    // Only the optional census shader statically uses binding 24.
    VkWriteDescriptorSetAccelerationStructureKHR scene{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    if (g_tlas) {
      scene.accelerationStructureCount = 1u;
      scene.pAccelerationStructures = &g_tlas;
      writes[24] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &scene, g_lodNnDescSet,
                    24u, 0u, 1u, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
                    nullptr, nullptr, nullptr};
    }
    vkUpdateDescriptorSets(g_device, g_tlas ? 25u : 24u,
                           writes.data(), 0u, nullptr);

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
    g_lodNnBoundLodShadow = lodShadowView;
    g_lodNnBoundCloudDome = cloudDomeBoundView;
    g_lodNnBoundAuditTlas = g_tlas;
  }

  if (g_lodNeuralResetRequested.exchange(false)) {
    g_lodNnLastTrainStep = 0u;
    g_lodNnHasReadback = false; // Never label the previous world's snapshot as current.
    g_nnWindow = g_nnPending = {};
    g_lodLightCadence = {};
    g_directRecovery = {};
    g_directDiscard = g_directPending;
    RTLog("[LOD-NN-DIAG] state=reset");
    VkBufferCopy copyReg{0u, 0u, LOD_NN_WEIGHTS_BYTES};
    vkCmdCopyBuffer(cmd, g_lodNnInitStagingBuffer, g_lodNnWeightsBuffer, 1u,
                    &copyReg);
    vkCmdCopyBuffer(cmd, g_lodNnInitStagingBuffer, g_lodNnInferWeightsBuffer,
                    1u, &copyReg);
    vkCmdFillBuffer(cmd, g_lodNnAdamBuffer, 0u, LOD_NN_ADAM_BYTES, 0u);
    vkCmdFillBuffer(cmd, g_lodNnGradsBuffer, 0u, LOD_NN_GRADS_BYTES, 0u);
    vkCmdFillBuffer(cmd, g_lodNnMetaBuffer, 0u, LOD_NN_META_BYTES, 0u);

    VkMemoryBarrier transferBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    transferBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    transferBar.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u,
                         &transferBar, 0u, nullptr, 0u, nullptr);
  }

  VkImageMemoryBarrier preBarriers[5]{};
  auto setPre = [](VkImageMemoryBarrier &b, VkImage img, VkAccessFlags dst) {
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
  setPre(preBarriers[0], g_rtOutputImage,
         VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  setPre(preBarriers[1], g_dlssDepthImage, VK_ACCESS_SHADER_READ_BIT);
  setPre(preBarriers[2], g_rrDiffuseAlbedoImage,
         VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  setPre(preBarriers[3], g_rrNormalRoughnessImage,
         VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  setPre(preBarriers[4], g_rrSpecularHitDistanceImage,
         VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  VkMemoryBarrier memPreBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  memPreBar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  memPreBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u, &memPreBar,
                       0u, nullptr, 5u, preBarriers);

  uint32_t frameCount = 0u;
  float jx = 0.0f;
  float jy = 0.0f;
  if (g_cameraUboMapped != nullptr) {
    const CameraUBO *ubo = static_cast<const CameraUBO *>(g_cameraUboMapped);
    frameCount = ubo->frameCount;
    jx = ubo->cloudLightParams[0];
    jy = ubo->cloudLightParams[1];
  }

  static constexpr float kModeStrengths[4] = {0.0f, 0.50f, 0.85f, 1.00f};
  const bool hasRealNightRt = isFarVoxelNightRtActiveThisFrame();
  LodNnPushConstants pc{};
  pc.width = renderWidth;
  pc.height = renderHeight;
  pc.frameSeed = frameCount;
  pc.flags = (hasSkyScat ? 1u : 0u) | (hasSkyTrans ? 2u : 0u) |
             (hasSkyAerial ? 4u : 0u) | (hasSunFar ? 8u : 0u) |
             (hasK1Landing ? 16u : 0u) | (hasK2GiTrace ? 32u : 0u) |
             (checkSparseMask ? 64u : 0u) |
             (hasLodSunShadow ? 128u : 0u) |
             (hasCloudReflDome ? 256u : 0u) |
             (hasFarRtShadow ? 512u : 0u) |
             (hasRealNightRt ? 1024u : 0u);
  const bool directDue = mode > 0 && !hasRealNightRt && g_lodNnLogCounter % 16u == 7u;
  const bool directAvailable = directDue && g_directAudit && g_tlas && hasK1Landing &&
      k2DirectIndirectSplitEnabled() && g_k2DirectView && g_cameraUboMapped;
  const bool captured = directAvailable && g_directCaptured && g_directFrame == frameCount &&
      g_directWidth == renderWidth && g_directHeight == renderHeight;
  g_directCaptured = false;
  if (directDue && !directAvailable) ++g_nnWindow.unavailable;
  const bool probeSeam = mode > 0 && (g_lodNnLogCounter + 1u) % 300u == 0u;
  const bool runBand = hasK1Landing && mode > 0 &&
      (checkSparseMask || sparseRatePercent() <= 0 || sparseRatePercent() >= 100);
  if (runBand) {
    // Protect the previous frame's reduction and any diagnostic copy.
    const bool clear = g_seamEpoch != (frameCount>>16u) ||
                       g_seamWidth != renderWidth || g_seamHeight != renderHeight;
    VkBufferMemoryBarrier bar{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    bar.buffer=g_lodNnMetaBuffer;
    bar.offset=kDirectBufferBytes;
    bar.size=kBandBytes;
    bar.srcQueueFamilyIndex=bar.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    bar.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_TRANSFER_READ_BIT;
    bar.dstAccessMask=clear ? VK_ACCESS_TRANSFER_WRITE_BIT :
                             VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,
                         clear ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0,0,nullptr,1,&bar,0,nullptr);
    if(clear) {
      vkCmdFillBuffer(cmd,g_lodNnMetaBuffer,kDirectBufferBytes,kBandBytes-64u,0u);
      bar.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
      bar.dstAccessMask=VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_SHADER_READ_BIT;
      vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0,0,nullptr,1,&bar,0,nullptr);
      g_seamEpoch=frameCount>>16u;
      g_seamWidth=renderWidth;
      g_seamHeight=renderHeight;
    }
  }
  if (probeSeam) {
    pc.flags |= 2048u | 8192u; // extended sparse seam probe
    VkMemoryBarrier before{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    before.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    before.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 1, &before, 0, nullptr, 0, nullptr);
    vkCmdFillBuffer(cmd, g_lodNnMetaBuffer, 32u, 96u, 0u);
    vkCmdFillBuffer(cmd, g_lodNnMetaBuffer, kStrataGpu, kStrataBytes, 0u);
    vkCmdFillBuffer(cmd,g_lodNnMetaBuffer,kDirectBufferBytes+kBandBytes-64u,64u,0u);
    VkMemoryBarrier ready{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    ready.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ready.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &ready, 0, nullptr, 0, nullptr);
  }
  pc.jitterX = jx;
  pc.jitterY = jy;
  pc.strength = kModeStrengths[std::clamp(mode, 0, 3)];
  pc.maxLodDist = static_cast<float>(std::max(32, g_lodMaxDistanceChunks.load()) * 16);
  if (hasLodSunShadow) {
    std::memcpy(pc.lodSunViewProj, g_orionLodShadowViewProj,
                sizeof(pc.lodSunViewProj));
    pc.lodSunShadowParams[0] = 1.0f / static_cast<float>(ORION_LOD_SHADOW_RES);
    pc.lodSunShadowParams[1] = ORION_LOD_SHADOW_HALF_EXTENT;
    pc.lodSunShadowParams[2] = ORION_LOD_SHADOW_Z_HALF;
    pc.lodSunShadowParams[3] = 1.0f;
  } else {
    std::memset(pc.lodSunViewProj, 0, sizeof(pc.lodSunViewProj));
    std::memset(pc.lodSunShadowParams, 0, sizeof(pc.lodSunShadowParams));
  }

  const auto *lightCam = static_cast<const CameraUBO *>(g_cameraUboMapped);
  const bool trackDirect = mode > 0 && !hasRealNightRt && hasK2GiTrace && lightCam &&
      std::abs(lightCam->weatherParams[2] - 1.0f) < 0.25f &&
      lightCam->historyParamsPadding1 > 0.0f && lightCam->historyParamsPadding1 < 0.5f;
  uint32_t header[8]{};
  bool sampled = false;
  if (!trackDirect && g_directPending) g_directDiscard = true;
  if (g_directPending && vkGetEventStatus(g_device,g_directReady) == VK_EVENT_SET) {
    if (!g_directDiscard) {
      std::memcpy(header,static_cast<const char *>(g_lodNnReadbackMapped)+LOD_NN_META_BYTES,sizeof(header));
      sampled = true;
    }
    check(vkResetEvent(g_device,g_directReady),"lod direct recovery event reset failed");
    g_directPending = g_directDiscard = false;
  }
  const uint32_t recovery = g_directRecovery.tick(frameCount,trackDirect,sampled ? header : nullptr);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_lodNnPipeLayout, 0u, 1u, &g_lodNnDescSet, 0u,
                          nullptr);
  vkCmdPushConstants(cmd, g_lodNnPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                     sizeof(pc), &pc);

  const bool fastTrain = g_lodLightCadence.update(lightCam, mode > 0, hasRealNightRt) || recovery != 0;
  const bool regularTrain = g_lodNnLastTrainStep < 256u ||
      (g_lodNnLastTrainStep < 1024u ? ((frameCount & 3u) == 0u)
                                   : ((frameCount % 24u) == 0u));
  const bool runTrainThisFrame = mode > 0 && !hasRealNightRt && (fastTrain || regularTrain);
  if (mode > 0) {
    g_nnWindow.fastFrames += fastTrain ? 1u : 0u;
    g_nnWindow.extraAttempts += (fastTrain && !regularTrain) ? 1u : 0u;
    ++g_nnWindow.frames;
    g_nnWindow.night += hasRealNightRt ? 1u : 0u;
  }
  if (runTrainThisFrame) {
    const bool measure = g_nnTimer && (g_nnWindow.scheduled % 16u == 0u) &&
                         g_nnWindow.samples < kNnPairs;
    ++g_nnWindow.scheduled;
    const uint32_t query = 5u * (g_nnWindow.bank * kNnPairs + g_nnWindow.samples);
    if (measure) {
      ++g_nnWindow.samples;
      vkCmdResetQueryPool(cmd, g_nnTimer, query, 5u);
      vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, g_nnTimer, query);
    }
    // Pass 1: Self-Supervised Online Training (2,048 samples)
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                      g_lodNnTrainPipeline);
    vkCmdDispatch(cmd, 32u, 1u, 1u);

    VkMemoryBarrier ssboBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    ssboBar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    ssboBar.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u, &ssboBar,
                         0u, nullptr, 0u, nullptr);

    if (measure) vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,g_nnTimer,query+1u);
    // Direct-only refill reads the completed batch and shares its Adam step.
    // The GPU selects 0/4096/8192 candidates without synchronous readback.
    if (hasK2GiTrace) {
      if(measure) {
        auto tagged=pc;
        tagged.flags|=g_nnWindow.samples<<16u;
        vkCmdPushConstants(cmd,g_lodNnPipeLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(tagged),&tagged);
      }
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_lodNnRefillPipeline);
      vkCmdDispatch(cmd, 128u, 1u, 1u);
      if(measure) vkCmdPushConstants(cmd,g_lodNnPipeLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(pc),&pc);
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u, &ssboBar,
                           0u, nullptr, 0u, nullptr);
    }

    if (measure) vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,g_nnTimer,query+2u);
    // Pass 2: Sparse Adam Update + Gradient Clear
    const bool captureLabels = trackDirect && !recovery && !g_directPending;
    if (captureLabels) {
      VkMemoryBarrier ready{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      ready.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      ready.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0,1,&ready,0,nullptr,0,nullptr);
      VkBufferCopy labels{0,LOD_NN_META_BYTES,sizeof(header)};
      vkCmdCopyBuffer(cmd,g_lodNnMetaBuffer,g_lodNnReadbackBuffer,1,&labels);
      VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,
                           0,1,&host,0,nullptr,0,nullptr);
      vkCmdSetEvent(cmd,g_directReady,VK_PIPELINE_STAGE_TRANSFER_BIT);
      g_directPending = true;
    }
    // Only Adam sees the level. The audit dispatch uses bit 12 for capture validity.
    if (recovery) {
      const uint32_t flags = pc.flags | (recovery << 12u);
      vkCmdPushConstants(cmd,g_lodNnPipeLayout,VK_SHADER_STAGE_COMPUTE_BIT,
                         offsetof(LodNnPushConstants,flags),sizeof(flags),&flags);
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_lodNnAdamPipeline);
    vkCmdDispatch(cmd, (LOD_NN_TOTAL_PARAMS + 255u) / 256u, 1u, 1u);
    if (recovery)
      vkCmdPushConstants(cmd,g_lodNnPipeLayout,VK_SHADER_STAGE_COMPUTE_BIT,
                         offsetof(LodNnPushConstants,flags),sizeof(pc.flags),&pc.flags);

    // All Adam groups must finish reading the same batch before its reset.
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                         (captureLabels ? VK_PIPELINE_STAGE_TRANSFER_BIT : 0u),
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u, &ssboBar,
                         0u, nullptr, 0u, nullptr);
    if (measure) vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,g_nnTimer,query+3u);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                      g_lodNnFinalizePipeline);
    vkCmdDispatch(cmd, 1u, 1u, 1u);

    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u, &ssboBar,
                         0u, nullptr, 0u, nullptr);
    if (measure)
      vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, g_nnTimer, query+4);
  }

  if (directAvailable) {
    auto audit = pc;
    if (captured) audit.flags |= 4096u;
    const bool sparse = g_sparseActiveMaskView && g_sparseActiveMaskLayout == VK_IMAGE_LAYOUT_GENERAL &&
        sparseRatePercent() > 0 && sparseRatePercent() < 100;
    if (sparse) audit.flags |= 64u;
    ++g_nnWindow.probes;
    g_nnWindow.captured += captured ? 1u : 0u;
    g_nnWindow.noGi += hasK2GiTrace ? 0u : 1u;
    g_nnWindow.sparseProbes += sparse ? 1u : 0u;
    vkCmdPushConstants(cmd,g_lodNnPipeLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(audit),&audit);
    vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,g_directAudit);
    vkCmdDispatch(cmd,128,1,1);
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,0,nullptr,0,nullptr,0,nullptr);
    vkCmdPushConstants(cmd,g_lodNnPipeLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(pc),&pc);
  }

  // Same filtered holdout for both weight sets. No gradient or optimizer writes.
  if (probeSeam && !hasRealNightRt) {
    for (auto pipeline : g_nnValidation) {
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdDispatch(cmd, 32u, 1u, 1u);
    }
    // Inference overwrites RT inputs that validation just read.
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                         0, nullptr, 0, nullptr);
  }

  // Pass 3: True Light Color Restoration + Far-Field Differential Radiance
  // Inference
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_lodNnInferPipeline);
  vkCmdDispatch(cmd, (renderWidth + 7u) / 8u, (renderHeight + 7u) / 8u, 1u);

  VkImageMemoryBarrier postRtBarriers[4]{};
  for (uint32_t i = 0u; i < 4u; ++i) {
    postRtBarriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    postRtBarriers[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    postRtBarriers[i].dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    postRtBarriers[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    postRtBarriers[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    postRtBarriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    postRtBarriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    postRtBarriers[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                          1u};
  }
  postRtBarriers[0].image = g_rtOutputImage;
  postRtBarriers[1].image = g_rrDiffuseAlbedoImage;
  postRtBarriers[2].image = g_rrNormalRoughnessImage;
  postRtBarriers[3].image = g_rrSpecularHitDistanceImage;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0u, 0u, nullptr, 0u, nullptr, 4u, postRtBarriers);

  // Pass 4 (Nighttime only, 0.000 ms in daytime): True Far-Field Night Ray Tracing
  // (ReSTIR DI over real extracted 3D lights + hardware shadow rays + true RT reflections)
  if (hasRealNightRt) {
    recordFarVoxelNightRtPass(
        cmd, renderWidth, renderHeight, g_orionLodColorView,
        g_orionLodNormalMatView, g_orionLodDepthOutView, g_voxyAtlasView,
        g_orionLodFallbackAtlasView, g_orionLodAtlasSampler, skyAerialView,
        hasSkyAerial);
  }

  // Measure both sides AFTER the night RT pass. The first dispatch reads
  // only last frame's gain and writes this frame's disjoint accumulators.
  if (runBand) {
    auto bandBarrier = [&]() {
      VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
      b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&b,0,nullptr,0,nullptr);
    };
    bandBarrier();
    vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,g_lodNnPipeLayout,
                            0,1,&g_lodNnDescSet,0,nullptr);
    vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,g_lodNnInferPipeline);
    auto band = pc;
    band.flags |= 0x10000u;
    vkCmdPushConstants(cmd,g_lodNnPipeLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(band),&band);
    vkCmdDispatch(cmd,(renderWidth+7u)/8u,(renderHeight+7u)/8u,1u);
    bandBarrier();
    band.flags |= 0x20000u;
    vkCmdPushConstants(cmd,g_lodNnPipeLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(band),&band);
    vkCmdDispatch(cmd,1,1,1);
    bandBarrier();
    vkCmdPushConstants(cmd,g_lodNnPipeLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(pc),&pc);
  }

  if (mode > 0) {
    ++g_lodNnLogCounter;
    if ((g_lodNnLogCounter % 300u) == 0u) {
      if (g_lodNnHasReadback && g_lodNnReadbackMapped != nullptr) {
        const LodNnMetaReadback *meta =
            static_cast<const LodNnMetaReadback *>(g_lodNnReadbackMapped);
        g_lodNnLastTrainStep = meta->trainStep;
        char logBuf[192];
        std::snprintf(logBuf, sizeof(logBuf),
                      "[ORION-LOD-NN] step=%u valid=%u/2048 meanLoss=%.4f "
                      "strength=%.2f k2gi=%d",
                      meta->trainStep, meta->lastValidSamples,
                      meta->lastMeanLoss, g_nnPending.strength, g_nnPending.k2 ? 1 : 0);
        logNnWindow(*meta, g_nnPending);
        RTLog(std::string(logBuf));
        const auto &s = meta->seam;
        uint32_t bandStats[16]{};
        std::memcpy(bandStats,static_cast<const char*>(g_lodNnReadbackMapped)+kBandHost,sizeof(bandStats));
        char bandMsg[256];
        std::snprintf(bandMsg,sizeof(bandMsg),
            "[LOD-BAND] frame=%u pairs=%u activeBuckets=%u applied=%u meanGainRGB=%.3f/%.3f/%.3f",
            s[0],bandStats[0],bandStats[1],bandStats[2],
            bandStats[3]/(256.0*std::max(1u,bandStats[2])),
            bandStats[4]/(256.0*std::max(1u,bandStats[2])),
            bandStats[5]/(256.0*std::max(1u,bandStats[2])));
        RTLog(std::string(bandMsg));
        char report[640];
        std::snprintf(report, sizeof(report),
            "[LOD-SEAM] frame=%u flags=%x edge=%u depth=%u guide=%u opaque=%u day=%u "
            "range=%u called=%u bright=%u search=%u hit=%u plane=%u rough=%u normal=%u "
            "alb=%u dist=%u chroma=%u light=%u matched=%u changed=%u "
            "meanRelDelta=%.4f up=%u upChanged=%u",
            s[0],s[1],s[2],s[3],s[4],s[5],s[6],s[7],s[8],s[9],s[10],s[11],s[12],
            s[13],s[14],s[15],s[16],s[17],s[18],s[19],s[20],
            double(s[21]) / (1024.0 * std::max(1u,s[8])),s[22],s[23]);
        RTLog(std::string(report));
        if ((s[1] & 8192u) && s[8]) {
          uint32_t v[24]{};
          std::memcpy(v,static_cast<const char*>(g_lodNnReadbackMapped)+kStrataHost,sizeof(v));
          auto mean = [&](unsigned i) {
            return v[0] ? (v[i]+4294967296.0*v[i+5])/(1024.0*v[0]) : -1.0;
          };
          std::snprintf(report,sizeof(report),
            "[LOD-SEAM-STRATA] frame=%u pairs=%u tracedY=%.6f skippedY=%.6f lodY=%.6f "
            "rateMixY=%.6f pooledY=%.6f ratioOfMeans=%.4f nearEqual=%u over2=%u "
            "multiTraced=%u spreadOver2_5=%u clipped=%u ratePct=%.2f reuse=%u "
            "axisNoTraced=%u axisNoSkipped=%u axisBothMissing=%u rateRejected=%u pooledRejected=%u historyUsed=%u",
            s[0],v[0],mean(1),mean(2),mean(3),mean(4),mean(5),
            mean(2)>0.0 ? mean(1)/mean(2) : -1.0,v[11],v[12],v[13],v[14],v[15],
            v[16]*0.01,v[17],v[18],v[19],v[20],v[21],v[22],v[23]);
          RTLog(std::string(report));
        }
      }
      VkMemoryBarrier readMeta{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      readMeta.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
      readMeta.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &readMeta, 0, nullptr, 0, nullptr);
      const VkBufferCopy rbCopy[] = {{0u,0u,LOD_NN_META_BYTES},
                                     {kStrataGpu,kStrataHost,kStrataBytes},
                                     {kDirectBufferBytes+kBandBytes-64u,kBandHost,64u}};
      vkCmdCopyBuffer(cmd, g_lodNnMetaBuffer, g_lodNnReadbackBuffer, 3u, rbCopy);
      VkMemoryBarrier copied{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      // Clear only the diagnostics tail after its transfer, never the optimizer header.
      VkMemoryBarrier clear{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      clear.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      clear.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 1, &clear, 0, nullptr, 0, nullptr);
      vkCmdFillBuffer(cmd, g_lodNnMetaBuffer, 128u, LOD_NN_META_BYTES - 128u, 0u);
      copied.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
      copied.dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_SHADER_READ_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0, 1, &copied, 0, nullptr, 0, nullptr);
      g_nnPending = g_nnWindow;
      g_nnPending.frame = frameCount;
      g_nnPending.nightNow = hasRealNightRt;
      g_nnPending.k2 = hasK2GiTrace;
      g_nnPending.strength = pc.strength;
      g_nnWindow = {};
      g_nnWindow.bank = g_nnPending.bank ^ 1u;
      g_lodNnHasReadback = true;
    }
  }
}

void clearOrionLodState() {
  clearFarVoxelRtState();
  g_lodEpoch.fetch_add(1u);
  g_lodNeuralResetRequested.store(true);
  std::lock_guard<std::mutex> ql(g_lodQueueMutex);
  g_pendingQuadColumns.clear();
  g_evictedColKeys.clear();
  g_pendingQuadCount.store(0, std::memory_order_relaxed);
}

void destroyOrionLodResources() {
  destroyFarVoxelRtResources();
  destroyOrionLodHiZResources();
  destroyOrionLodShadowResources();
  destroyOrionLodNeuralResources();
  if (g_device != VK_NULL_HANDLE) {
    destroyOrionLodRenderTargets();
    destroyOrionLodPoolAndStaging();

    destroyLodImage2D(g_orionLodDummyRgba8Image, g_orionLodDummyRgba8Memory,
                      g_orionLodDummyRgba8View);
    destroyLodImage2D(g_orionLodDummyR32fImage, g_orionLodDummyR32fMemory,
                      g_orionLodDummyR32fView);
    destroyLodImage2D(g_orionLodFallbackAtlasImage,
                      g_orionLodFallbackAtlasMemory,
                      g_orionLodFallbackAtlasView);
    destroyLodImage2D(g_orionLodMaskImage, g_orionLodMaskMemory,
                      g_orionLodMaskView);

    for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
      if (g_orionLodMaskStagingMapped[i] != nullptr) {
        vkUnmapMemory(g_device, g_orionLodMaskStagingMemory[i]);
        g_orionLodMaskStagingMapped[i] = nullptr;
      }
      if (g_orionLodMaskStagingBuffer[i] != VK_NULL_HANDLE) {
        vkDestroyBuffer(g_device, g_orionLodMaskStagingBuffer[i], nullptr);
        g_orionLodMaskStagingBuffer[i] = VK_NULL_HANDLE;
      }
      if (g_orionLodMaskStagingMemory[i] != VK_NULL_HANDLE) {
        vkFreeMemory(g_device, g_orionLodMaskStagingMemory[i], nullptr);
        g_orionLodMaskStagingMemory[i] = VK_NULL_HANDLE;
      }
    }
    if (g_orionLodAtlasSampler != VK_NULL_HANDLE) {
      vkDestroySampler(g_device, g_orionLodAtlasSampler, nullptr);
      g_orionLodAtlasSampler = VK_NULL_HANDLE;
    }
    if (g_orionLodMaskSampler != VK_NULL_HANDLE) {
      vkDestroySampler(g_device, g_orionLodMaskSampler, nullptr);
      g_orionLodMaskSampler = VK_NULL_HANDLE;
    }

    if (g_orionLodSolidPipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(g_device, g_orionLodSolidPipeline, nullptr);
      g_orionLodSolidPipeline = VK_NULL_HANDLE;
    }
    if (g_orionLodPipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(g_device, g_orionLodPipeline, nullptr);
      g_orionLodPipeline = VK_NULL_HANDLE;
    }
    if (g_orionLodPipelineLayout != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(g_device, g_orionLodPipelineLayout, nullptr);
      g_orionLodPipelineLayout = VK_NULL_HANDLE;
    }
    if (g_orionLodDescriptorPool != VK_NULL_HANDLE) {
      vkDestroyDescriptorPool(g_device, g_orionLodDescriptorPool, nullptr);
      g_orionLodDescriptorPool = VK_NULL_HANDLE;
      for (uint32_t i = 0u; i < ORION_LOD_STAGING_FRAMES; ++i) {
        g_orionLodDescriptorSet[i] = VK_NULL_HANDLE;
      }
    }
    if (g_orionLodSetLayout != VK_NULL_HANDLE) {
      vkDestroyDescriptorSetLayout(g_device, g_orionLodSetLayout, nullptr);
      g_orionLodSetLayout = VK_NULL_HANDLE;
    }
    if (g_orionLodRenderPass != VK_NULL_HANDLE) {
      vkDestroyRenderPass(g_device, g_orionLodRenderPass, nullptr);
      g_orionLodRenderPass = VK_NULL_HANDLE;
    }
  }
  g_orionLodBoundAtlasView = VK_NULL_HANDLE;
  g_orionLodBoundAtlasGeneration = 0u;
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
extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_setOrionLodMultiDraw(
    JNIEnv *, jclass, jboolean enabled) {
  g_lodMultiDrawRequested.store(enabled == JNI_TRUE);
}

void orionWorldHeight(float &bottom, float &top) {
  bottom = float(g_lodMinY.load()) - 0.5f;
  top = float(g_lodMaxY.load()) + 0.5f;
}

VkImageView orionCloudDepthView() {
  return g_lodEnabled.load() ? g_orionLodDepthOutView : VK_NULL_HANDLE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_configureOrionLod(
    JNIEnv *env, jclass, jboolean enabled, jint maxDistanceChunks,
    jint seaLevel, jint minY, jint maxY, jint dimKind, jstring cacheDir) {
  const bool en = (enabled == JNI_TRUE);
  const int32_t clampedDist = std::clamp<int32_t>(maxDistanceChunks, 32, 1024);

  const bool prevEn = g_lodEnabled.exchange(en);
  if (prevEn != en) {
    g_fogFroxelHistoryNeedsClear.store(true);
  }
  g_lodMaxDistanceChunks.store(clampedDist);
  g_lodSeaLevel.store(seaLevel);
  g_lodMinY.store(minY);
  g_lodMaxY.store(maxY);
  g_lodDimKind.store(dimKind);
  if (g_lodNeuralLastDimKind != dimKind) {
    g_lodNeuralLastDimKind = dimKind;
    g_lodNeuralResetRequested.store(true);
  }

  std::string dirStr;
  if (cacheDir != nullptr) {
    const char *utf = env->GetStringUTFChars(cacheDir, nullptr);
    if (utf != nullptr) {
      dirStr.assign(utf);
      env->ReleaseStringUTFChars(cacheDir, utf);
    }
  }

  bool changedWorld = false;
  {
    std::lock_guard<std::mutex> ql(g_lodQueueMutex);
    if (g_lodCacheDir != dirStr) {
      g_lodCacheDir = std::move(dirStr);
      changedWorld = true;
    }
  }
  if (changedWorld) {
    clearOrionLodState();
  }
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_updateOrionLodCamera(
    JNIEnv *, jclass, jdouble camX, jdouble camY, jdouble camZ,
    jint vanillaRenderDistanceChunks) {
  g_lodCamX.store(camX);
  g_lodCamY.store(camY);
  g_lodCamZ.store(camZ);
  g_lodVanillaRd.store(vanillaRenderDistanceChunks);
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_setOrionLodQuality(JNIEnv *, jclass,
                                                        jint quality) {
  g_lodQuality.store(std::clamp(static_cast<int32_t>(quality), 0, 4));
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_submitOrionLodColumnQuads(
    JNIEnv *env, jclass, jint lodLevel, jint colX, jint colZ,
    jintArray sliceTys, jintArray opaqueCounts, jintArray waterCounts,
    jbyteArray quadBytes) {
  if (!g_lodEnabled.load() || lodLevel < 0 ||
      lodLevel >= static_cast<jint>(ORION_LOD_MAX_LEVELS) ||
      sliceTys == nullptr || opaqueCounts == nullptr ||
      waterCounts == nullptr || quadBytes == nullptr) {
    return;
  }

  const jsize sliceLen = env->GetArrayLength(sliceTys);
  if (sliceLen < 0 || env->GetArrayLength(opaqueCounts) != sliceLen ||
      env->GetArrayLength(waterCounts) != sliceLen) {
    return;
  }

  const jsize byteLen = env->GetArrayLength(quadBytes);
  if (byteLen < 0 ||
      (byteLen % static_cast<jsize>(ORION_LOD_QUAD_BYTES)) != 0) {
    return;
  }

  std::vector<int32_t> tys(static_cast<size_t>(sliceLen));
  std::vector<int32_t> opa(static_cast<size_t>(sliceLen));
  std::vector<int32_t> wat(static_cast<size_t>(sliceLen));
  if (sliceLen > 0) {
    env->GetIntArrayRegion(sliceTys, 0, sliceLen,
                           reinterpret_cast<jint *>(tys.data()));
    env->GetIntArrayRegion(opaqueCounts, 0, sliceLen,
                           reinterpret_cast<jint *>(opa.data()));
    env->GetIntArrayRegion(waterCounts, 0, sliceLen,
                           reinterpret_cast<jint *>(wat.data()));
  }

  uint64_t expectedQuads = 0u;
  std::vector<PendingSliceMeta> slices;
  slices.reserve(static_cast<size_t>(sliceLen));
  for (jsize i = 0; i < sliceLen; ++i) {
    const uint32_t oq =
        static_cast<uint32_t>(std::max(0, opa[static_cast<size_t>(i)]));
    const uint32_t wq =
        static_cast<uint32_t>(std::max(0, wat[static_cast<size_t>(i)]));
    expectedQuads += static_cast<uint64_t>(oq) + wq;
    slices.push_back({tys[static_cast<size_t>(i)], oq, wq});
  }
  if (expectedQuads * ORION_LOD_QUAD_BYTES != static_cast<uint64_t>(byteLen)) {
    return;
  }

  PendingColumnUpload col{};
  col.key = {lodLevel, colX, colZ};
  col.epoch = g_lodEpoch.load();
  col.slices = std::move(slices);
  col.quadBytes.resize(static_cast<size_t>(byteLen));
  if (byteLen > 0) {
    env->GetByteArrayRegion(quadBytes, 0, byteLen,
                            reinterpret_cast<jbyte *>(col.quadBytes.data()));
    std::vector<uint8_t> sortScratch;
    size_t byteOffset = 0u;
    for (auto &s : col.slices) {
      const size_t oqBytes = static_cast<size_t>(s.opaqueQuads) * 8u;
      if (s.opaqueQuads > 0u && byteOffset + oqBytes <= col.quadBytes.size()) {
        sortAndAnalyzeLodSliceQuads(col.quadBytes.data() + byteOffset,
                                    s.opaqueQuads, s.opaqueBuckets, sortScratch);
      }
      byteOffset += oqBytes;
      const size_t wqBytes = static_cast<size_t>(s.waterQuads) * 8u;
      if (s.waterQuads > 0u && byteOffset + wqBytes <= col.quadBytes.size()) {
        sortAndAnalyzeLodSliceQuads(col.quadBytes.data() + byteOffset,
                                    s.waterQuads, s.waterBuckets, sortScratch);
      }
      byteOffset += wqBytes;
    }
  }

  std::lock_guard<std::mutex> ql(g_lodQueueMutex);
  if (g_pendingQuadColumns.size() < 16384u ||
      g_pendingQuadColumns.find(col.key) != g_pendingQuadColumns.end()) {
    g_pendingQuadColumns[col.key] = std::move(col);
    g_pendingQuadCount.store(static_cast<int32_t>(g_pendingQuadColumns.size()),
                             std::memory_order_relaxed);
  } else if (g_evictedColKeys.size() < 32768u) {
    g_evictedColKeys.push_back(packOrionLodColKey(lodLevel, colX, colZ));
  }
}

extern "C" JNIEXPORT jint JNICALL
Java_com_example_vulkan_NativeVulkan_getOrionLodPendingCount(JNIEnv *, jclass) {
  if constexpr (kORION_LOD_PURE_BRICK_RT) {
    return static_cast<jint>(getFarVoxelRtPendingCount());
  }
  return static_cast<jint>(g_pendingQuadCount.load(std::memory_order_relaxed));
}

extern "C" JNIEXPORT jlongArray JNICALL
Java_com_example_vulkan_NativeVulkan_drainEvictedOrionLodKeys(JNIEnv *env,
                                                              jclass) {
  std::vector<int64_t> drained;
  if constexpr (kORION_LOD_PURE_BRICK_RT) {
    drainFarVoxelRtEvictedKeys(drained);
    if (drained.empty()) {
      return nullptr;
    }
  } else {
    std::lock_guard<std::mutex> ql(g_lodQueueMutex);
    if (g_evictedColKeys.empty()) {
      return nullptr;
    }
    drained.swap(g_evictedColKeys);
  }
  const jsize count = static_cast<jsize>(drained.size());
  jlongArray arr = env->NewLongArray(count);
  if (arr != nullptr && count > 0) {
    env->SetLongArrayRegion(arr, 0, count,
                            reinterpret_cast<const jlong *>(drained.data()));
  }
  return arr;
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_updateOrionLodChunkMask(JNIEnv *, jclass,
                                                             jint, jint,
                                                             jbyteArray) {
  // 掩码已由 recordOrionLodPass 直接从当帧 g_sectionBLAS 生成，保留空 JNI
  // 签名保持二进制兼容
}

// 兼容保留旧 JNI 签名（空实现）
extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_submitOrionLodRealChunk(JNIEnv *, jclass,
                                                             jint, jint,
                                                             jbyteArray) {}

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_submitOrionLodTile(JNIEnv *, jclass, jint,
                                                        jint, jint, jbyteArray,
                                                        jboolean) {}

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_setOrionLodNeuralMode(JNIEnv *, jclass,
                                                           jint mode) {
  g_lodNeuralMode.store(std::clamp(static_cast<int32_t>(mode), 0, 3));
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_clearOrionLod(JNIEnv *, jclass) {
  clearOrionLodState();
}
