// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// ============================================================================
// Orion Far-Field Voxel RT Backend (Phase 1.5 + Phase 2)
//
// 架构要点：
//   1. 严格 200 MB VRAM 硬上限（固定容量池 + LRU 淘汰）：
//      - RegionMeta 16,384 × 32 B  = 0.5 MB
//      - BrickMeta  400,000 × 16 B = 6.4 MB
//      - BrickMask  400,000 × 64 B = 25.6 MB
//      - VoxelMat   26,000,000 × 4 B = 104.0 MB (32-bit: 11b tileId + 12b RGB444 + 3b mat + 4b aux + 2b skyAO)
//      - BLAS 池预算上限 48 MB（ALLOW_COMPACTION 实测仅 ~3.3 MB / 115k Bricks）
//      - 单固定句柄 g_farSingleTlas（~1.2 MB，同队列屏障原地重建，零 vkDeviceWaitIdle、零每帧描述符改写）
//      - 单固定句柄 g_farParamsUboBuf（32 B，vkCmdUpdateBuffer 帧内同步）
//   2. Phase 1.5：
//      - 绑定近场原版 g_tlas (binding 11) + 资源包 1024x1024 图集 lodBlockAtlas (binding 12)，
//        在 orion_lod_brick_trace.comp 中还原 16x16 真纹理、草方块侧面叠加、短草盖度压暗与近场实体投影。
//   3. Phase 2：
//      - 将 g_farSingleTlas + 4 张 Brick SSBO + g_farParamsUboBuf 一次性绑定至主 RT 全部 6 槽
//        描述符环（binding 112..117），供 K2-Water / K2-Loc-Glossy / K2-SunB / K2-I / SHaRC 消费。
// ============================================================================

#include "OrionInternal.h"
extern std::vector<uint64_t> g_primaryLodSections;

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

static constexpr uint32_t kFarRingCount = 4u;
static constexpr uint64_t kFarRetireDelayFrames = 6u;

// Render-thread interval, including disk cache uploads and region rebuilds.
static int g_uploadLoY = 32767, g_uploadHiY = -32768;
static uint64_t g_uploadAbove = 0, g_uploadBelow = 0;
static constexpr uint32_t kMaxRegions = 16384u;
static constexpr uint32_t kMaxBricks = 500000u;
static constexpr uint32_t kMaxVoxels = 36000000u;
static constexpr uint32_t kMaxTlasInstances = 4096u;
static constexpr uint32_t kMaxCompactQueries = 16u;

// 2026-12-22 (§126): FarVoxelRt 渲染线程 CPU 预算与非阻塞锁优化（根治 25-47.7ms [RT SPIKE]
// 与 5-6ms CPUPHASE rt 气泡；0 视觉变化，设 false 一键回退）。
static constexpr bool kFAR_RT_CPU_BUDGET_OPT = true;
// 2026-12-23 (§127): 64 MB 预分配单块 BLAS 显存池（256B 对齐 RangeAllocator 子分配），
// 运行期 vkAllocateMemory / vkFreeMemory 彻底清零，根治 WDDM 显存分配 25-57ms [RT SPIKE] 卡顿。
static constexpr bool kFAR_RT_BLAS_POOL_OPT = true;
static constexpr VkDeviceSize kFarBlasPoolBytes = 64ull * 1024ull * 1024ull;
static constexpr uint32_t kFarBlasPoolGranularity = 256u;
static constexpr uint32_t kFarBlasPoolUnits =
    static_cast<uint32_t>(kFarBlasPoolBytes / kFarBlasPoolGranularity);
static constexpr uint32_t kMaxBlasBuildsPerFrame = kFAR_RT_CPU_BUDGET_OPT ? 2u : 6u;
static constexpr uint32_t kMaxBlasCompactsPerFrame = kFAR_RT_CPU_BUDGET_OPT ? 2u : 4u;
static constexpr double kBlasBuildCpuBudgetMs = 1.2;
static constexpr double kBlasCompactCpuBudgetMs = 0.6;
static constexpr uint64_t kNightLightGridRebuildIntervalFrames =
    kFAR_RT_CPU_BUDGET_OPT ? 30u : 8u;
static constexpr VkDeviceSize kBlasBudgetSoftBytes = 42ull * 1024ull * 1024ull;
static constexpr VkDeviceSize kBlasBudgetHardBytes = 48ull * 1024ull * 1024ull;
static constexpr VkDeviceSize kStagingRingBytes = 16ull * 1024ull * 1024ull;
static constexpr uint32_t kAabbStagingMaxBricks = 65536u;
static constexpr VkDeviceSize kSharedScratchBytes = 16ull * 1024ull * 1024ull;
static constexpr uint32_t kSectionWords = 128u * 128u * 8u;
static constexpr VkDeviceSize kNearChunkMaskBytes = (512u + kSectionWords + 6u) * sizeof(uint32_t);
struct HandoffStats {
  uint64_t hits=0, rescued=0, traces=0, misses=0, outer=0;
  uint32_t maxHit=0, sections=0;
  uint64_t evicted=0, recent=0, bricks=0, voxels=0, forced=0, retryFailed=0;
  uint64_t byLod[7]{};
};
static HandoffStats g_handoff;
static uint64_t g_maskEpoch[kFarRingCount]{};

static constexpr int32_t kFarLevels = 7;
static constexpr int32_t kMacroBlocks[kFarLevels] = {64, 128, 256, 512, 512, 1024, 2048};
static constexpr int32_t kColsPerRegSide[kFarLevels] = {2, 2, 2, 2, 1, 1, 1};

struct alignas(16) FarLodRegionMeta {
  int32_t originWorldX;
  int32_t originWorldY;
  int32_t originWorldZ;
  uint32_t brickBaseIndex;
  uint32_t lodLevel;
  uint32_t brickCount;
  uint32_t pad0;
  uint32_t pad1;
};
static_assert(sizeof(FarLodRegionMeta) == 32u, "FarLodRegionMeta must be 32 bytes");

struct alignas(16) FarLodBrickMeta {
  int16_t localBrickX;
  int16_t localBrickY;
  int16_t localBrickZ;
  uint8_t subMask;
  uint8_t flags;
  uint32_t voxelBaseOffset;
  uint32_t packedBounds;
};
static_assert(sizeof(FarLodBrickMeta) == 16u, "FarLodBrickMeta must be 16 bytes");

struct alignas(16) FarLodParamsUBO {
  int32_t tlasAnchorInt[3];
  uint32_t activeFlag; // 1 = farLodTlas has active instances
  float maxTraceDist;
  uint32_t grassTilesPacked; // low16 = grassTopTileId, high16 = grassSideTileId
  uint32_t flags;            // bit0 = hasAtlas
  uint32_t pad0;
};
static_assert(sizeof(FarLodParamsUBO) == 32u, "FarLodParamsUBO must be 32 bytes");

struct FarVoxelTracePush {
  int32_t camOriginInt[3];
  uint32_t width;
  float camOriginFrac[3];
  uint32_t height;
  int32_t tlasAnchorInt[3];
  uint32_t flags; // bit0=traceSunShadow, bit1=nearMaskValid, bit2=hasAtlas, bit3=hasNearTlas
  int32_t maskCenterChunk[2];
  float maxTraceDist;
  uint32_t grassTilesPacked; // low16 = grassTopTileId, high16 = grassSideTileId
};
static_assert(sizeof(FarVoxelTracePush) == 64u, "FarVoxelTracePush must be 64 bytes");

// ============================================================================
// Far-Field True Night RT (M2 + M3):
//   - M2: BrickPreFilterGpu (2x2x2 RGB9E5 emissive + discrete aux4 stabilizer)
//   - M3: Collision-Proof Light Grid (L0 24m + L1 96m, 4-step linear probe)
//         + World-Space Brick Surface Radiance Cache (2x2x2 x 6 faces RGB9E5)
//         + Async Compute Updater (2048..4096 tasks/frame)
// ============================================================================
static constexpr uint32_t kMaxFarNightLights = 32768u;
static constexpr uint32_t kLightGridL0Buckets = 32768u;
static constexpr uint32_t kLightGridL0Mask = kLightGridL0Buckets - 1u;
static constexpr uint32_t kLightGridL1Buckets = 16384u;
static constexpr uint32_t kLightGridL1Mask = kLightGridL1Buckets - 1u;
static constexpr uint32_t kLightGridSlots = 8u;
static constexpr uint32_t kMaxLightsPerRegion = 192u;
static constexpr uint32_t kBrickRadCacheUintsPerBrick = 48u; // 8 sub-cells x 6 faces RGB9E5
static constexpr uint32_t kMaxBrickCacheTasks = 4096u;
static constexpr uint32_t kSteadyBrickCacheTasks = 2048u;

struct alignas(16) BrickPreFilterGpu {
  uint32_t em[8];      // sub-cells 0..7 RGB9E5 pre-filtered emissive
  uint32_t auxPack[2]; // 8x uint8: [0..3]=dominant aux4 (1..14), [4..7]=litFrac4 (0..15)
  uint32_t pad0;
  uint32_t pad1;
};
static_assert(sizeof(BrickPreFilterGpu) == 48u, "BrickPreFilterGpu must be 48 bytes");

struct alignas(16) FarLightGridBucketGpu {
  int32_t cellX;
  int32_t cellY;
  int32_t cellZ;
  uint32_t count;      // 0..8 (0 = empty slot)
  uint32_t lights[8];  // matches GLSL uvec4 l0, uvec4 l1
};
static_assert(sizeof(FarLightGridBucketGpu) == 48u, "FarLightGridBucketGpu must be 48 bytes");

struct BrickCacheTaskGpu {
  uint32_t packedId; // [0..19]=brickId, [20..22]=subIdx, [23..25]=faceIdx, [26]=isNewBrick
  uint32_t regIdx;   // regionSlot
};
static_assert(sizeof(BrickCacheTaskGpu) == 8u, "BrickCacheTaskGpu must be 8 bytes");
constexpr VkDeviceSize kTaskEnd = kMaxBrickCacheTasks * sizeof(BrickCacheTaskGpu);
static_assert(kTaskEnd == 32768u);
// Binding 10 has a separate timestamp tail for every sixteenth brick.
// Both compute shaders address the tail in uints, not bytes.
constexpr VkDeviceSize kCacheStride = kBrickRadCacheUintsPerBrick * sizeof(uint32_t);
constexpr VkDeviceSize kCacheDataBytes = VkDeviceSize(kMaxBricks) * kCacheStride;
static_assert(kCacheDataBytes / sizeof(uint32_t) == 24000000u && kMaxBricks % 16 == 0);
struct NightAuditBin {
  uint32_t count, source, brightened, before, added, clipped;
  uint32_t reads, lit, surface, delta, probes, valid, age, stale;
};
static_assert(sizeof(NightAuditBin) == 14u*sizeof(uint32_t));
static constexpr uint32_t kNightBins = 6;
static constexpr const char *kNightRanges[kNightBins] = {
    "0-900","900-1800","1800-2600","2600-4096","4096-8192","8192+"};
static VkEvent g_nightAuditEvent = VK_NULL_HANDLE;
static bool g_nightAuditPending = false;
static uint32_t g_nightAuditFrame = 0;

struct alignas(16) FarNightLightGpu {
  float posX;
  float posY;
  float posZ;
  float radius;
  float fluxR;
  float fluxG;
  float fluxB;
  uint32_t packedMeta; // [0..10]=tileId, [11..13]=kind(0=emissive,1=glass,2=wall), [14..16]=lod
};
static_assert(sizeof(FarNightLightGpu) == 32u, "FarNightLightGpu must be 32 bytes");

struct FarNightRtPush {
  int32_t camOriginInt[3];
  uint32_t width;
  float camOriginFrac[3];
  uint32_t height;
  int32_t tlasAnchorInt[3];
  uint32_t frameSeed;
  uint32_t lightCount;
  uint32_t flags; // bit0=hasNearTlas, bit1=hasAtlas, bit2=hasAerial
  float nightFactor;
  float maxTraceDist;
  float jitterX;
  float jitterY;
  uint32_t numUpdateTasks;
  uint32_t pad0;
};
static_assert(sizeof(FarNightRtPush) == 80u, "FarNightRtPush must be 80 bytes");

inline uint32_t packRgb9e5Cpu(float r, float g, float b) {
  r = std::clamp(r, 0.0f, 65408.0f);
  g = std::clamp(g, 0.0f, 65408.0f);
  b = std::clamp(b, 0.0f, 65408.0f);
  const float maxC = std::max(r, std::max(g, b));
  if (maxC <= 1.0e-7f) {
    return 0u;
  }
  int32_t expShared = std::max(-15, static_cast<int32_t>(std::floor(std::log2(maxC))) + 1);
  expShared = std::clamp(expShared, -15, 16);
  float denom = std::ldexp(1.0f, expShared - 9);
  const int32_t maxM = static_cast<int32_t>(std::floor(maxC / denom + 0.5f));
  if (maxM == 512) {
    ++expShared;
    denom *= 2.0f;
  }
  const uint32_t ru = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(std::floor(r / denom + 0.5f)), 0, 511));
  const uint32_t gu = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(std::floor(g / denom + 0.5f)), 0, 511));
  const uint32_t bu = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(std::floor(b / denom + 0.5f)), 0, 511));
  const uint32_t eu = static_cast<uint32_t>(std::clamp(expShared + 15, 0, 31));
  return ru | (gu << 9u) | (bu << 18u) | (eu << 27u);
}

inline uint32_t farLightCellHash(int32_t cx, int32_t cy, int32_t cz, uint32_t mask) {
  uint32_t h = (static_cast<uint32_t>(cx) * 73856093u) ^
               (static_cast<uint32_t>(cy) * 19349663u) ^
               (static_cast<uint32_t>(cz) * 83492791u);
  h ^= h >> 16u;
  h *= 0x7feb352du;
  h ^= h >> 15u;
  return h & mask;
}

#include "NightLightBudget.h"

inline void farLightFamilyRgb(uint32_t fam, float &r, float &g, float &b) {
  r = 1.00f; g = 0.64f; b = 0.27f;
  if (fam == 1u)      { r = 1.00f; g = 0.78f; b = 0.54f; }
  else if (fam == 2u) { r = 0.95f; g = 0.98f; b = 1.00f; }
  else if (fam == 3u) { r = 0.24f; g = 0.78f; b = 1.00f; }
  else if (fam == 4u) { r = 1.00f; g = 0.34f; b = 0.12f; }
  else if (fam == 5u) { r = 0.76f; g = 0.40f; b = 1.00f; }
  else if (fam == 6u) { r = 0.46f; g = 0.92f; b = 0.56f; }
  const float luma = r * 0.2126f + g * 0.7152f + b * 0.0722f;
  const float inv = 0.72f / std::max(luma, 0.18f);
  r *= inv; g *= inv; b *= inv;
}

inline uint32_t farCountTrailingZeros64(uint64_t v) {
  uint32_t n = 0u;
  while ((v & 1ull) == 0ull) {
    v >>= 1u;
    ++n;
  }
  return n;
}

inline int32_t floorDivInt(int32_t a, int32_t b) {
  int32_t q = a / b;
  int32_t r = a % b;
  if (r != 0 && ((r < 0) != (b < 0))) {
    --q;
  }
  return q;
}

inline int32_t floorModInt(int32_t a, int32_t b) {
  int32_t r = a % b;
  if (r < 0) {
    r += b;
  }
  return r;
}

inline VkDeviceSize alignUpSize(VkDeviceSize v, VkDeviceSize a) {
  return (a <= 1u) ? v : ((v + a - 1u) & ~(a - 1u));
}

struct RegionKey {
  int32_t lod = 0;
  int32_t regX = 0;
  int32_t regZ = 0;
  bool operator==(const RegionKey &o) const noexcept {
    return lod == o.lod && regX == o.regX && regZ == o.regZ;
  }
};

struct RegionKeyHash {
  size_t operator()(const RegionKey &k) const noexcept {
    uint64_t h = static_cast<uint64_t>(static_cast<uint32_t>(k.lod)) << 56;
    h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.regX)) * 0x9E3779B97F4A7C15ull;
    h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.regZ)) * 0xBF58476D1CE4E5B9ull;
    h ^= (h >> 30);
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= (h >> 27);
    return static_cast<size_t>(h);
  }
};

struct ColKey {
  int32_t lod = 0;
  int32_t colX = 0;
  int32_t colZ = 0;
  bool operator==(const ColKey &o) const noexcept {
    return lod == o.lod && colX == o.colX && colZ == o.colZ;
  }
};

struct ColKeyHash {
  size_t operator()(const ColKey &k) const noexcept {
    uint64_t h = static_cast<uint64_t>(static_cast<uint32_t>(k.lod)) << 56;
    h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.colX)) * 0x9E3779B97F4A7C15ull;
    h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.colZ)) * 0x94D049BB133111EBull;
    return static_cast<size_t>(h ^ (h >> 29));
  }
};

struct CpuColumnBricks {
  std::vector<FarLodBrickMeta> metas;
  std::vector<uint8_t> masks;
  std::vector<uint32_t> voxelMats;
};

struct RangeAllocator {
  struct Span {
    uint32_t offset;
    uint32_t count;
  };
  uint32_t capacity = 0u;
  uint32_t used = 0u;
  std::vector<Span> freeList;

  void reset(uint32_t cap) {
    capacity = cap;
    used = 0u;
    freeList.clear();
    if (cap > 0u) {
      freeList.push_back({0u, cap});
    }
  }

  bool alloc(uint32_t count, uint32_t &outOffset) {
    if (count == 0u) {
      outOffset = 0u;
      return true;
    }
    size_t bestIdx = freeList.size();
    uint32_t bestSpan = UINT32_MAX;
    for (size_t i = 0u; i < freeList.size(); ++i) {
      if (freeList[i].count >= count && freeList[i].count < bestSpan) {
        bestSpan = freeList[i].count;
        bestIdx = i;
        if (bestSpan == count) {
          break;
        }
      }
    }
    if (bestIdx == freeList.size()) {
      return false;
    }
    outOffset = freeList[bestIdx].offset;
    if (freeList[bestIdx].count == count) {
      freeList.erase(freeList.begin() + static_cast<ptrdiff_t>(bestIdx));
    } else {
      freeList[bestIdx].offset += count;
      freeList[bestIdx].count -= count;
    }
    used += count;
    return true;
  }

  void freeRange(uint32_t offset, uint32_t count) {
    if (count == 0u) {
      return;
    }
    used = (used >= count) ? (used - count) : 0u;
    auto it = std::lower_bound(
        freeList.begin(), freeList.end(), offset,
        [](const Span &s, uint32_t off) { return s.offset < off; });
    it = freeList.insert(it, {offset, count});
    if (it != freeList.begin()) {
      auto prev = std::prev(it);
      if (prev->offset + prev->count == it->offset) {
        prev->count += it->count;
        it = freeList.erase(it);
        it = prev;
      }
    }
    auto next = std::next(it);
    if (next != freeList.end() && it->offset + it->count == next->offset) {
      it->count += next->count;
      freeList.erase(next);
    }
  }
};

struct MacroRegion {
  RegionKey key{};
  int32_t originWorldX = 0;
  int32_t originWorldZ = 0;
  std::unordered_map<uint8_t, CpuColumnBricks> columns;
  uint16_t presentColMask = 0u;
  uint16_t gpuColMask = 0u; // Only committed BLAS columns can replace a parent.
  bool dirty = false;
  uint64_t dirtySinceFrame = 0u;
  uint64_t lastUsedFrame = 0u;

  uint32_t regionSlot = UINT32_MAX;
  uint32_t brickOffset = 0u;
  uint32_t brickCount = 0u;
  uint32_t voxelOffset = 0u;
  uint32_t voxelCount = 0u;

  VkAccelerationStructureKHR blas = VK_NULL_HANDLE;
  VkBuffer blasBuf = VK_NULL_HANDLE;
  VkDeviceMemory blasMem = VK_NULL_HANDLE;
  uint32_t blasPoolOffsetUnits = 0u;
  uint32_t blasPoolCountUnits = 0u;
  VkDeviceAddress blasAddr = 0u;
  VkDeviceSize blasBytes = 0u;
  bool compacted = false;
  uint64_t blasGen = 0u;
  std::vector<FarNightLightGpu> lights;
  uint32_t beforeRegionCap = 0;
  double regionalLoss = 0, regionalFolded = 0;
  std::vector<uint8_t> brickSubMasks;
  uint32_t freshPassesLeft = 0u;
  uint32_t freshCursor = 0u;
  uint32_t steadyCursor = 0u;
  bool scheduledFresh = false;
};

struct PendingCompaction {
  RegionKey key{};
  uint64_t blasGen = 0u;
  VkAccelerationStructureKHR srcBlas = VK_NULL_HANDLE;
  VkDeviceSize srcBytes = 0u;
  uint32_t queryIdx = 0u;
  uint64_t readyAfterFrame = 0u;
};

struct RetiredGpuResource {
  uint64_t retireAfterFrame = 0u;
  VkAccelerationStructureKHR as = VK_NULL_HANDLE;
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  uint32_t blasPoolOffsetUnits = 0u;
  uint32_t blasPoolCountUnits = 0u;
  VkDeviceSize blasBytesToSubtract = 0u;
  uint32_t regionSlot = UINT32_MAX;
  uint32_t brickOffset = 0u;
  uint32_t brickCount = 0u;
  uint32_t voxelOffset = 0u;
  uint32_t voxelCount = 0u;
};

// ============================================================================
// 全局状态
// ============================================================================
static std::mutex g_farMutex;
static std::unordered_map<ColKey, CpuColumnBricks, ColKeyHash> g_farPendingCols;
static std::atomic<int32_t> g_farPendingCount{0};
static std::vector<int64_t> g_farEvictedColKeys;
static std::atomic<uint64_t> g_farEpoch{1u};

static int64_t packFarColKey(int32_t lod, int32_t cx, int32_t cz) {
  const uint64_t xBits =
      (static_cast<uint64_t>(static_cast<int64_t>(cx)) & 0xFFFFFFFull) << 28u;
  const uint64_t zBits =
      (static_cast<uint64_t>(static_cast<int64_t>(cz)) & 0xFFFFFFFull);
  return static_cast<int64_t>((static_cast<uint64_t>(lod & 0xF) << 56u) |
                              xBits | zBits);
}
static std::atomic<uint32_t> g_farGrassTopTile{2047u};
static std::atomic<uint32_t> g_farGrassSideTile{2047u};
static uint64_t g_farRenderedEpoch = 1u;
static uint64_t g_farFrame = 0u;
static uint64_t g_farBlasGenCounter = 1u;
static bool g_farRenderedThisFrame = false;

static std::unordered_map<RegionKey, MacroRegion, RegionKeyHash> g_farRegions;
static RangeAllocator g_brickAlloc;
static RangeAllocator g_voxelAlloc;
static RangeAllocator g_farBlasPoolAlloc;
static VkBuffer g_farBlasPoolBuf = VK_NULL_HANDLE;
static VkDeviceMemory g_farBlasPoolMem = VK_NULL_HANDLE;
static std::vector<uint32_t> g_freeRegionSlots;
static std::deque<RetiredGpuResource> g_retiredResources;
static uint32_t g_pendingRetireBricks = 0u;
static uint32_t g_pendingRetireVoxels = 0u;
static VkDeviceSize g_pendingRetireBlasBytes = 0u;
static std::deque<PendingCompaction> g_pendingCompactions;
static std::array<bool, kMaxCompactQueries> g_compactQueryInUse{};
static VkDeviceSize g_totalBlasBytes = 0u;

static bool g_farInitialized = false;
static bool g_farInitFailed = false;
static VkDeviceSize g_scratchAlignment = 256u;

static VkBuffer g_regionMetaBuf = VK_NULL_HANDLE;
static VkDeviceMemory g_regionMetaMem = VK_NULL_HANDLE;
static VkBuffer g_brickMetaBuf = VK_NULL_HANDLE;
static VkDeviceMemory g_brickMetaMem = VK_NULL_HANDLE;
static VkBuffer g_brickMaskBuf = VK_NULL_HANDLE;
static VkDeviceMemory g_brickMaskMem = VK_NULL_HANDLE;
static VkBuffer g_voxelMatBuf = VK_NULL_HANDLE;
static VkDeviceMemory g_voxelMatMem = VK_NULL_HANDLE;
static VkBuffer g_brickPreFilterBuf = VK_NULL_HANDLE;
static VkDeviceMemory g_brickPreFilterMem = VK_NULL_HANDLE;
static VkBuffer g_brickRadCacheBuf = VK_NULL_HANDLE;
static VkDeviceMemory g_brickRadCacheMem = VK_NULL_HANDLE;
static VkBuffer g_farParamsUboBuf = VK_NULL_HANDLE;
static VkDeviceMemory g_farParamsUboMem = VK_NULL_HANDLE;
static VkBuffer g_farFallbackZeroUboBuf = VK_NULL_HANDLE;
static VkDeviceMemory g_farFallbackZeroUboMem = VK_NULL_HANDLE;

static VkBuffer g_sharedScratchBuf = VK_NULL_HANDLE;
static VkDeviceMemory g_sharedScratchMem = VK_NULL_HANDLE;
static VkDeviceAddress g_sharedScratchAddr = 0u;

static std::array<VkBuffer, kFarRingCount> g_stagingBuf{};
static std::array<VkDeviceMemory, kFarRingCount> g_stagingMem{};
static std::array<void *, kFarRingCount> g_stagingMapped{};

static std::array<VkBuffer, kFarRingCount> g_aabbStagingBuf{};
static std::array<VkDeviceMemory, kFarRingCount> g_aabbStagingMem{};
static std::array<void *, kFarRingCount> g_aabbStagingMapped{};
static std::array<VkDeviceAddress, kFarRingCount> g_aabbStagingAddr{};

static std::array<VkBuffer, kFarRingCount> g_nearMaskBuf{};
static std::array<VkDeviceMemory, kFarRingCount> g_nearMaskMem{};
static std::array<void *, kFarRingCount> g_nearMaskMapped{};

static std::array<VkBuffer, kFarRingCount> g_tlasInstBuf{};
static std::array<VkDeviceMemory, kFarRingCount> g_tlasInstMem{};
static std::array<void *, kFarRingCount> g_tlasInstMapped{};
static std::array<VkDeviceAddress, kFarRingCount> g_tlasInstAddr{};

// 单固定句柄远景 TLAS（原地同队列屏障重建，主 RT 6 槽描述符环一次绑定终身复用）
static VkAccelerationStructureKHR g_farSingleTlas = VK_NULL_HANDLE;
static VkBuffer g_farSingleTlasBuf = VK_NULL_HANDLE;
static VkDeviceMemory g_farSingleTlasMem = VK_NULL_HANDLE;
static VkDeviceSize g_farSingleTlasBytes = 0u;
static bool g_farSingleTlasBuiltOnce = false;
static uint64_t g_farSingleTlasBuiltVer = 0u;

static VkQueryPool g_compactQueryPool = VK_NULL_HANDLE;

// 精确太阳阴影图（R8_UNORM）与 M2 命中索引图（R32_UINT: brickId/subIdx/faceIdx/lod）
static VkImage g_farRtShadowImage = VK_NULL_HANDLE;
static VkDeviceMemory g_farRtShadowMem = VK_NULL_HANDLE;
static VkImageView g_farRtShadowView = VK_NULL_HANDLE;
static VkSampler g_farRtShadowSampler = VK_NULL_HANDLE;
static VkImage g_farHitInfoImage = VK_NULL_HANDLE;
static VkDeviceMemory g_farHitInfoMem = VK_NULL_HANDLE;
static VkImageView g_farHitInfoView = VK_NULL_HANDLE;
static uint32_t g_farRtShadowW = 0u;
static uint32_t g_farRtShadowH = 0u;

// 2026-12-25 (§141 Clean P1): Orion LOD (mode=16) 合成已从 K1-Primary 迁至 Wave 4 K2-I-Compose，
// K1-Primary 不再读 orionLod*，故 Far-Voxel Brick RT 可安全在 K1-Glass 之后与 K2-Mat-Resolve 并发执行，
// 零 1 帧滞后鬼影抖动，并借 ptLandingRecords 跳过 60%-97% 近场像素。回退：置 false（并置 ORION_LOD_COMPOSE_IN_K2I 0）。
static constexpr bool kFAR_VOXEL_RT_POST_K1_OPT = true;

// Compute 管线与描述符（17 绑定：含 binding 11 nearVanillaTlas, 12 atlas, 13 hitInfo, 14 preFilter, 15 k1Landing, 16 sceneDepthOut）
static VkDescriptorSetLayout g_farDescLayout = VK_NULL_HANDLE;
static VkDescriptorPool g_farDescPool = VK_NULL_HANDLE;
static VkPipelineLayout g_farPipeLayout = VK_NULL_HANDLE;
static VkPipeline g_farTracePipeline = VK_NULL_HANDLE;
static std::array<VkDescriptorSet, kFarRingCount> g_farDescSets{};
static std::array<VkImageView, kFarRingCount> g_farBoundCol{};
static std::array<VkImageView, kFarRingCount> g_farBoundNorm{};
static std::array<VkImageView, kFarRingCount> g_farBoundDepth{};
static std::array<VkImageView, kFarRingCount> g_farBoundShad{};
static std::array<VkImageView, kFarRingCount> g_farBoundHitInfo{};
static std::array<VkBuffer, kFarRingCount> g_farBoundCam{};
static std::array<VkAccelerationStructureKHR, kFarRingCount> g_farBoundNearTlas{};
static std::array<VkImageView, kFarRingCount> g_farBoundAtlas{};
// A recreated atlas can have the same VkImageView value as the destroyed view.
static std::array<uint64_t, kFarRingCount> g_farBoundAtlasGeneration{};
static std::array<VkBuffer, kFarRingCount> g_farBoundK1Landing{};
static std::array<uint64_t, kFarRingCount> g_farFogGeneration{};
static std::array<VkImageView, kFarRingCount> g_farBoundSceneDepth{};

struct DeferredFarVoxelTraceState {
  bool pending = false;
  uint32_t ringIdx = 0u;
  uint32_t width = 0u;
  uint32_t height = 0u;
  FarVoxelTracePush pc{};
  VkImage targets[5]{};
};
static DeferredFarVoxelTraceState g_deferredFarTrace{};

// 主 RT 绑定追踪（bindings 112..117）
static VkDescriptorPool g_farBoundMainRtPool = VK_NULL_HANDLE;
static bool g_farBoundMainRtReal = false;

// TLAS 拓扑状态
static uint64_t g_tlasTopologyVersion = 1u;
static bool g_tlasTopologyDirty = true;
static int32_t g_lastTlasAnchorX = std::numeric_limits<int32_t>::min();
static int32_t g_lastTlasAnchorZ = std::numeric_limits<int32_t>::min();
static int32_t g_lastTlasCamCellX = std::numeric_limits<int32_t>::min();
static int32_t g_lastTlasCamCellZ = std::numeric_limits<int32_t>::min();
static float g_lastTlasOuterRadius = -1.0f;
static float g_lastTlasVanillaBlocks = -1.0f;

// Far-Field True Night RT (M2 + M3 Brick Surface Radiance Cache) 状态与 GPU 池
static std::vector<RegionKey> g_activeTlasRegionKeys;
static bool g_farNightLightsDirty = true;
static uint32_t g_farNightLightCount = 0u;
static uint32_t g_farNightEmissiveCount = 0u;
static uint32_t g_farNightFacadeCount = 0u;
static uint64_t g_lastLightGridBuildFrame = 0u;
static bool g_farNightInitialized = false;
static bool g_farNightInitFailed = false;
static uint64_t g_farNightLogCounter = 0u;
static float g_lastNightMaxTraceDist = 2048.0f;
static uint32_t g_brickCacheNearRegionCursor = 0u;
static uint32_t g_brickCacheFarRegionCursor = 0u;

static VkBuffer g_farNightLightBuf = VK_NULL_HANDLE;
static VkDeviceMemory g_farNightLightMem = VK_NULL_HANDLE;
static VkBuffer g_farLightGridL0Buf = VK_NULL_HANDLE;
static VkDeviceMemory g_farLightGridL0Mem = VK_NULL_HANDLE;
static VkBuffer g_farLightGridL1Buf = VK_NULL_HANDLE;
static VkDeviceMemory g_farLightGridL1Mem = VK_NULL_HANDLE;
static VkBuffer g_farLightUploadBuf = VK_NULL_HANDLE;
static VkDeviceMemory g_farLightUploadMem = VK_NULL_HANDLE;
static void *g_farLightUploadMapped = nullptr;

static VkBuffer g_brickTaskBuf = VK_NULL_HANDLE;
static VkDeviceMemory g_brickTaskMem = VK_NULL_HANDLE;
static void *g_brickTaskMapped = nullptr;
static std::array<VkBuffer, kFarRingCount> g_brickTaskUploadBuf{};
static std::array<VkDeviceMemory, kFarRingCount> g_brickTaskUploadMem{};
static std::array<void *, kFarRingCount> g_brickTaskUploadMapped{};

static VkDescriptorSetLayout g_farNightDescLayout = VK_NULL_HANDLE;
static VkDescriptorPool g_farNightDescPool = VK_NULL_HANDLE;
static VkPipelineLayout g_farNightPipeLayout = VK_NULL_HANDLE;
static VkPipeline g_farBrickCacheUpdatePipeline = VK_NULL_HANDLE;
static VkPipeline g_farNightPipeline = VK_NULL_HANDLE;
static VkDescriptorSet g_farNightDescSet = VK_NULL_HANDLE;

static VkImageView g_farNightBoundRtOut = VK_NULL_HANDLE;
static VkImageView g_farNightBoundDepth = VK_NULL_HANDLE;
static VkImageView g_farNightBoundDiffAlb = VK_NULL_HANDLE;
static VkImageView g_farNightBoundNormRough = VK_NULL_HANDLE;
static VkImageView g_farNightBoundLodCol = VK_NULL_HANDLE;
static VkImageView g_farNightBoundLodNorm = VK_NULL_HANDLE;
static VkImageView g_farNightBoundLodDepth = VK_NULL_HANDLE;
static VkImageView g_farNightBoundSpecHit = VK_NULL_HANDLE;
static VkImageView g_farNightBoundHitInfo = VK_NULL_HANDLE;
static VkBuffer g_farNightBoundCam = VK_NULL_HANDLE;
static VkAccelerationStructureKHR g_farNightBoundNearTlas = VK_NULL_HANDLE;
static VkImageView g_farNightBoundAtlas = VK_NULL_HANDLE;
static uint64_t g_farNightBoundAtlasGeneration = 0u;
static VkImageView g_farNightBoundAerial = VK_NULL_HANDLE;

static std::vector<FarNightLightGpu> g_cpuNightLights;
static std::mutex g_cityMutex;
static cloud_city::Field g_cityMap;
static uint32_t g_cityFrame = 0;

static void clearCityMap() {
  std::lock_guard<std::mutex> lock(g_cityMutex);
  g_cityMap = {};
}
static std::vector<FarLightGridBucketGpu> g_cpuGridL0;
static std::vector<FarLightGridBucketGpu> g_cpuGridL1;
static std::vector<float> g_cpuGridL0Flux;
static std::vector<float> g_cpuGridL1Flux;
static int32_t g_lastTlasQuality = -1;
static std::vector<VkAccelerationStructureInstanceKHR> g_cachedTlasInstances;
static int32_t g_cachedTlasAnchorX = 0;
static int32_t g_cachedTlasAnchorZ = 0;

// ============================================================================
// Vulkan 缓冲/图像辅助函数
// ============================================================================
static bool createFarBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                            VkMemoryPropertyFlags props, bool hostUpload,
                            VkBuffer &outBuf, VkDeviceMemory &outMem) {
  outBuf = VK_NULL_HANDLE;
  outMem = VK_NULL_HANDLE;
  if (g_device == VK_NULL_HANDLE || size == 0u) {
    return false;
  }

  VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bci.size = size;
  bci.usage = usage;
  bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (vkCreateBuffer(g_device, &bci, nullptr, &outBuf) != VK_SUCCESS) {
    return false;
  }

  VkMemoryRequirements mr{};
  vkGetBufferMemoryRequirements(g_device, outBuf, &mr);

  VkMemoryAllocateFlagsInfo flagsInfo{
      VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
  flagsInfo.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;

  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = mr.size;
  try {
    mai.memoryTypeIndex =
        hostUpload ? findHostUploadMemoryType(g_physicalDevice,
                                              mr.memoryTypeBits, props)
                   : findMemoryType(g_physicalDevice, mr.memoryTypeBits, props);
  } catch (...) {
    vkDestroyBuffer(g_device, outBuf, nullptr);
    outBuf = VK_NULL_HANDLE;
    return false;
  }
  if ((usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0u) {
    mai.pNext = &flagsInfo;
  }

  if (vkAllocateMemory(g_device, &mai, nullptr, &outMem) != VK_SUCCESS) {
    vkDestroyBuffer(g_device, outBuf, nullptr);
    outBuf = VK_NULL_HANDLE;
    return false;
  }
  if (vkBindBufferMemory(g_device, outBuf, outMem, 0u) != VK_SUCCESS) {
    vkDestroyBuffer(g_device, outBuf, nullptr);
    vkFreeMemory(g_device, outMem, nullptr);
    outBuf = VK_NULL_HANDLE;
    outMem = VK_NULL_HANDLE;
    return false;
  }
  return true;
}

static void destroyFarBuffer(VkBuffer &buf, VkDeviceMemory &mem) {
  if (g_device != VK_NULL_HANDLE) {
    if (buf != VK_NULL_HANDLE) {
      vkDestroyBuffer(g_device, buf, nullptr);
    }
    if (mem != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, mem, nullptr);
    }
  }
  buf = VK_NULL_HANDLE;
  mem = VK_NULL_HANDLE;
}

static void destroyFarShadowTarget() {
  if (g_device != VK_NULL_HANDLE) {
    if (g_farRtShadowView != VK_NULL_HANDLE) {
      vkDestroyImageView(g_device, g_farRtShadowView, nullptr);
    }
    if (g_farRtShadowImage != VK_NULL_HANDLE) {
      vkDestroyImage(g_device, g_farRtShadowImage, nullptr);
    }
    if (g_farRtShadowMem != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, g_farRtShadowMem, nullptr);
    }
    if (g_farHitInfoView != VK_NULL_HANDLE) {
      vkDestroyImageView(g_device, g_farHitInfoView, nullptr);
    }
    if (g_farHitInfoImage != VK_NULL_HANDLE) {
      vkDestroyImage(g_device, g_farHitInfoImage, nullptr);
    }
    if (g_farHitInfoMem != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, g_farHitInfoMem, nullptr);
    }
  }
  g_farRtShadowView = VK_NULL_HANDLE;
  g_farRtShadowImage = VK_NULL_HANDLE;
  g_farRtShadowMem = VK_NULL_HANDLE;
  g_farHitInfoView = VK_NULL_HANDLE;
  g_farHitInfoImage = VK_NULL_HANDLE;
  g_farHitInfoMem = VK_NULL_HANDLE;
  g_farRtShadowW = 0u;
  g_farRtShadowH = 0u;
}

static bool ensureFarShadowTarget(uint32_t w, uint32_t h) {
  if (w == 0u || h == 0u || g_device == VK_NULL_HANDLE) {
    return false;
  }
  if (g_farRtShadowImage != VK_NULL_HANDLE &&
      g_farHitInfoImage != VK_NULL_HANDLE && g_farRtShadowW == w &&
      g_farRtShadowH == h) {
    return true;
  }
  if (g_farRtShadowImage != VK_NULL_HANDLE ||
      g_farHitInfoImage != VK_NULL_HANDLE) {
    FGDeviceWaitIdle(g_device);
    destroyFarShadowTarget();
  }

  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = VK_FORMAT_R8_UNORM;
  ici.extent = {w, h, 1u};
  ici.mipLevels = 1u;
  ici.arrayLayers = 1u;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (vkCreateImage(g_device, &ici, nullptr, &g_farRtShadowImage) !=
      VK_SUCCESS) {
    return false;
  }

  VkMemoryRequirements mr{};
  vkGetImageMemoryRequirements(g_device, g_farRtShadowImage, &mr);
  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = mr.size;
  mai.memoryTypeIndex = findMemoryType(g_physicalDevice, mr.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (vkAllocateMemory(g_device, &mai, nullptr, &g_farRtShadowMem) !=
      VK_SUCCESS) {
    destroyFarShadowTarget();
    return false;
  }
  vkBindImageMemory(g_device, g_farRtShadowImage, g_farRtShadowMem, 0u);

  VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vci.image = g_farRtShadowImage;
  vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vci.format = VK_FORMAT_R8_UNORM;
  vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
  if (vkCreateImageView(g_device, &vci, nullptr, &g_farRtShadowView) !=
      VK_SUCCESS) {
    destroyFarShadowTarget();
    return false;
  }

  // M2: R32_UINT exact hit info target (brickId | subIdx | faceIdx | lod | valid)
  VkImageCreateInfo hci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  hci.imageType = VK_IMAGE_TYPE_2D;
  hci.format = VK_FORMAT_R32_UINT;
  hci.extent = {w, h, 1u};
  hci.mipLevels = 1u;
  hci.arrayLayers = 1u;
  hci.samples = VK_SAMPLE_COUNT_1_BIT;
  hci.tiling = VK_IMAGE_TILING_OPTIMAL;
  hci.usage = VK_IMAGE_USAGE_STORAGE_BIT;
  hci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  hci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (vkCreateImage(g_device, &hci, nullptr, &g_farHitInfoImage) != VK_SUCCESS) {
    destroyFarShadowTarget();
    return false;
  }

  VkMemoryRequirements hmr{};
  vkGetImageMemoryRequirements(g_device, g_farHitInfoImage, &hmr);
  VkMemoryAllocateInfo hmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  hmai.allocationSize = hmr.size;
  hmai.memoryTypeIndex = findMemoryType(g_physicalDevice, hmr.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (vkAllocateMemory(g_device, &hmai, nullptr, &g_farHitInfoMem) !=
      VK_SUCCESS) {
    destroyFarShadowTarget();
    return false;
  }
  vkBindImageMemory(g_device, g_farHitInfoImage, g_farHitInfoMem, 0u);

  VkImageViewCreateInfo hvci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  hvci.image = g_farHitInfoImage;
  hvci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  hvci.format = VK_FORMAT_R32_UINT;
  hvci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
  if (vkCreateImageView(g_device, &hvci, nullptr, &g_farHitInfoView) !=
      VK_SUCCESS) {
    destroyFarShadowTarget();
    return false;
  }

  if (g_farRtShadowSampler == VK_NULL_HANDLE) {
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    vkCreateSampler(g_device, &sci, nullptr, &g_farRtShadowSampler);
  }

  g_farRtShadowW = w;
  g_farRtShadowH = h;
  return true;
}

static void initAllocators() {
  g_brickAlloc.reset(kMaxBricks);
  g_voxelAlloc.reset(kMaxVoxels);
  g_farBlasPoolAlloc.reset(kFarBlasPoolUnits);
  g_freeRegionSlots.clear();
  g_freeRegionSlots.reserve(kMaxRegions);
  for (uint32_t i = kMaxRegions; i > 0u; --i) {
    g_freeRegionSlots.push_back(i - 1u);
  }
}

static uint32_t allocRegionSlot() {
  if (g_freeRegionSlots.empty()) {
    return UINT32_MAX;
  }
  uint32_t s = g_freeRegionSlots.back();
  g_freeRegionSlots.pop_back();
  return s;
}

static void freeRegionSlot(uint32_t slot) {
  if (slot < kMaxRegions) {
    g_freeRegionSlots.push_back(slot);
  }
}

static void enqueueRetire(RetiredGpuResource r) {
  r.retireAfterFrame = g_farFrame + kFarRetireDelayFrames;
  g_pendingRetireBricks += r.brickCount;
  g_pendingRetireVoxels += r.voxelCount;
  g_pendingRetireBlasBytes += r.blasBytesToSubtract;
  g_retiredResources.push_back(r);
}

static void flushRetiredResources(bool forceAll) {
  auto destroyAS = getDestroyAccelerationStructure();
  while (!g_retiredResources.empty()) {
    const auto &front = g_retiredResources.front();
    if (!forceAll && front.retireAfterFrame > g_farFrame) {
      break;
    }
    RetiredGpuResource r = front;
    g_retiredResources.pop_front();

    if (r.brickCount > 0u) {
      g_pendingRetireBricks = (g_pendingRetireBricks >= r.brickCount)
                                  ? (g_pendingRetireBricks - r.brickCount)
                                  : 0u;
    }
    if (r.voxelCount > 0u) {
      g_pendingRetireVoxels = (g_pendingRetireVoxels >= r.voxelCount)
                                  ? (g_pendingRetireVoxels - r.voxelCount)
                                  : 0u;
    }
    if (r.blasBytesToSubtract > 0u) {
      g_pendingRetireBlasBytes =
          (g_pendingRetireBlasBytes >= r.blasBytesToSubtract)
              ? (g_pendingRetireBlasBytes - r.blasBytesToSubtract)
              : 0u;
    }

    if (r.as != VK_NULL_HANDLE && destroyAS != nullptr &&
        g_device != VK_NULL_HANDLE) {
      destroyAS(g_device, r.as, nullptr);
    }
    if (r.blasPoolCountUnits > 0u) {
      g_farBlasPoolAlloc.freeRange(r.blasPoolOffsetUnits, r.blasPoolCountUnits);
    } else {
      destroyFarBuffer(r.buf, r.mem);
    }
    if (r.blasBytesToSubtract > 0u) {
      g_totalBlasBytes = (g_totalBlasBytes >= r.blasBytesToSubtract)
                             ? (g_totalBlasBytes - r.blasBytesToSubtract)
                             : 0u;
    }
    if (r.regionSlot != UINT32_MAX) {
      freeRegionSlot(r.regionSlot);
    }
    if (r.brickCount > 0u) {
      g_brickAlloc.freeRange(r.brickOffset, r.brickCount);
    }
    if (r.voxelCount > 0u) {
      g_voxelAlloc.freeRange(r.voxelOffset, r.voxelCount);
    }
  }
}

static bool allocFarBlasStorage(VkDeviceSize allocBytes, VkBuffer &outBindBuf,
                                VkDeviceSize &outBindOffset,
                                VkBuffer &outOwnedBuf,
                                VkDeviceMemory &outOwnedMem,
                                uint32_t &outPoolOffsetUnits,
                                uint32_t &outPoolCountUnits) {
  outBindBuf = VK_NULL_HANDLE;
  outBindOffset = 0u;
  outOwnedBuf = VK_NULL_HANDLE;
  outOwnedMem = VK_NULL_HANDLE;
  outPoolOffsetUnits = 0u;
  outPoolCountUnits = 0u;
  if constexpr (kFAR_RT_BLAS_POOL_OPT) {
    if (g_farBlasPoolBuf != VK_NULL_HANDLE) {
      const uint32_t units = static_cast<uint32_t>(
          (allocBytes + kFarBlasPoolGranularity - 1u) / kFarBlasPoolGranularity);
      uint32_t poolOff = 0u;
      if (units > 0u && g_farBlasPoolAlloc.alloc(units, poolOff)) {
        outBindBuf = g_farBlasPoolBuf;
        outBindOffset = VkDeviceSize(poolOff) * kFarBlasPoolGranularity;
        outPoolOffsetUnits = poolOff;
        outPoolCountUnits = units;
        return true;
      }
    }
  }
  if (!createFarBuffer(
          allocBytes,
          VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
              VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false, outOwnedBuf,
          outOwnedMem)) {
    return false;
  }
  outBindBuf = outOwnedBuf;
  outBindOffset = 0u;
  return true;
}

static void releaseFarBlasStorageImmediate(VkBuffer &ownedBuf,
                                           VkDeviceMemory &ownedMem,
                                           uint32_t poolOffUnits,
                                           uint32_t poolCountUnits) {
  if (poolCountUnits > 0u) {
    g_farBlasPoolAlloc.freeRange(poolOffUnits, poolCountUnits);
  } else {
    destroyFarBuffer(ownedBuf, ownedMem);
  }
}

static void retireRegionGpuState(MacroRegion &reg, bool keepSlot) {
  RetiredGpuResource r{};
  r.as = reg.blas;
  r.buf = reg.blasBuf;
  r.mem = reg.blasMem;
  r.blasPoolOffsetUnits = reg.blasPoolOffsetUnits;
  r.blasPoolCountUnits = reg.blasPoolCountUnits;
  r.blasBytesToSubtract = reg.blasBytes;
  r.regionSlot = keepSlot ? UINT32_MAX : reg.regionSlot;
  r.brickOffset = reg.brickOffset;
  r.brickCount = reg.brickCount;
  r.voxelOffset = reg.voxelOffset;
  r.voxelCount = reg.voxelCount;

  if (r.as != VK_NULL_HANDLE || r.buf != VK_NULL_HANDLE ||
      r.blasPoolCountUnits > 0u || r.regionSlot != UINT32_MAX ||
      r.brickCount > 0u || r.voxelCount > 0u) {
    enqueueRetire(r);
  }

  reg.blas = VK_NULL_HANDLE;
  reg.blasBuf = VK_NULL_HANDLE;
  reg.blasMem = VK_NULL_HANDLE;
  reg.blasPoolOffsetUnits = 0u;
  reg.blasPoolCountUnits = 0u;
  reg.blasAddr = 0u;
  reg.blasBytes = 0u;
  reg.compacted = false;
  if (!keepSlot) {
    reg.regionSlot = UINT32_MAX;
  }
  reg.brickOffset = 0u;
  reg.brickCount = 0u;
  reg.voxelOffset = 0u;
  reg.voxelCount = 0u;
  reg.brickSubMasks.clear();
  reg.freshPassesLeft = 0u;
  reg.freshCursor = 0u;
  reg.steadyCursor = 0u;
}

static bool ensureFarVoxelRtResources() {
  if (g_farInitialized) {
    return true;
  }
  if (g_farInitFailed || g_device == VK_NULL_HANDLE ||
      g_physicalDevice == VK_NULL_HANDLE) {
    return false;
  }

  auto createAS = getCreateAccelerationStructure();
  auto getBuildSizes = getGetAccelerationStructureBuildSizes();
  auto cmdBuildAS = getCmdBuildAccelerationStructures();
  auto getASAddr = getGetAccelerationStructureDeviceAddress();
  if (!createAS || !getBuildSizes || !cmdBuildAS || !getASAddr) {
    RTLog("[FAR-VOXEL-RT] missing VK_KHR_acceleration_structure functions");
    g_farInitFailed = true;
    return false;
  }

  VkPhysicalDeviceAccelerationStructurePropertiesKHR asProps{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
  VkPhysicalDeviceProperties2 props2{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  props2.pNext = &asProps;
  vkGetPhysicalDeviceProperties2(g_physicalDevice, &props2);
  g_scratchAlignment = std::max<VkDeviceSize>(
      256u, asProps.minAccelerationStructureScratchOffsetAlignment);

  VkPhysicalDeviceRayQueryFeaturesKHR rqFeat{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
  VkPhysicalDeviceFeatures2 feat2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  feat2.pNext = &rqFeat;
  vkGetPhysicalDeviceFeatures2(g_physicalDevice, &feat2);
  if (rqFeat.rayQuery != VK_TRUE) {
    RTLog("[FAR-VOXEL-RT] rayQuery feature unavailable, staying on raster LOD");
    g_farInitFailed = true;
    return false;
  }

  initAllocators();

  const VkBufferUsageFlags ssboUsage =
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  if (!createFarBuffer(kMaxRegions * sizeof(FarLodRegionMeta), ssboUsage,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false,
                       g_regionMetaBuf, g_regionMetaMem) ||
      !createFarBuffer(kMaxBricks * sizeof(FarLodBrickMeta), ssboUsage,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false,
                       g_brickMetaBuf, g_brickMetaMem) ||
      !createFarBuffer(VkDeviceSize(kMaxBricks) * 64ull, ssboUsage,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false,
                       g_brickMaskBuf, g_brickMaskMem) ||
      !createFarBuffer(VkDeviceSize(kMaxVoxels) * sizeof(uint32_t), ssboUsage,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false,
                       g_voxelMatBuf, g_voxelMatMem) ||
      !createFarBuffer(VkDeviceSize(kMaxBricks) * sizeof(BrickPreFilterGpu),
                       ssboUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false,
                       g_brickPreFilterBuf, g_brickPreFilterMem) ||
      !createFarBuffer(kCacheDataBytes + kCacheDataBytes / 16u,
                       ssboUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false,
                       g_brickRadCacheBuf, g_brickRadCacheMem) ||
      !createFarBuffer(sizeof(FarLodParamsUBO),
                       VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                           VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false,
                       g_farParamsUboBuf, g_farParamsUboMem) ||
      !createFarBuffer(kSharedScratchBytes + g_scratchAlignment,
                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                           VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false,
                       g_sharedScratchBuf, g_sharedScratchMem)) {
    RTLog("[FAR-VOXEL-RT] failed to allocate GPU SSBO/UBO/scratch pools");
    g_farInitFailed = true;
    return false;
  }
  g_sharedScratchAddr = getBufferDeviceAddress(g_device, g_sharedScratchBuf);

  if constexpr (kFAR_RT_BLAS_POOL_OPT) {
    if (!createFarBuffer(
            kFarBlasPoolBytes,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false, g_farBlasPoolBuf,
            g_farBlasPoolMem)) {
      RTLog("[FAR-VOXEL-RT] warn: 64MB BLAS pool alloc failed, falling back to per-BLAS alloc");
    } else {
      RTLog("[FAR-VOXEL-RT] 64MB pre-allocated BLAS sub-allocator pool ready (0 runtime vkAllocateMemory)");
    }
  }

  // 单固定句柄远景 TLAS（容量 kMaxTlasInstances）
  VkAccelerationStructureGeometryKHR tlasGeom{
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
  tlasGeom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
  tlasGeom.geometry.instances.sType =
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
  VkAccelerationStructureBuildGeometryInfoKHR tlasBuildInfo{
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
  tlasBuildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
  tlasBuildInfo.flags =
      VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
  tlasBuildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
  tlasBuildInfo.geometryCount = 1u;
  tlasBuildInfo.pGeometries = &tlasGeom;
  VkAccelerationStructureBuildSizesInfoKHR tlasSizes{
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  getBuildSizes(g_device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                &tlasBuildInfo, &kMaxTlasInstances, &tlasSizes);
  g_farSingleTlasBytes = alignUpSize(tlasSizes.accelerationStructureSize, 256u);

  if (!createFarBuffer(
          g_farSingleTlasBytes,
          VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
              VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false, g_farSingleTlasBuf,
          g_farSingleTlasMem)) {
    g_farInitFailed = true;
    return false;
  }
  VkAccelerationStructureCreateInfoKHR tlasCi{
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
  tlasCi.buffer = g_farSingleTlasBuf;
  tlasCi.offset = 0u;
  tlasCi.size = g_farSingleTlasBytes;
  tlasCi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
  if (createAS(g_device, &tlasCi, nullptr, &g_farSingleTlas) != VK_SUCCESS) {
    g_farInitFailed = true;
    return false;
  }
  g_farSingleTlasBuiltOnce = false;
  g_farSingleTlasBuiltVer = 0u;

  const VkMemoryPropertyFlags hostCoherent =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  for (uint32_t i = 0u; i < kFarRingCount; ++i) {
    if (!createFarBuffer(kStagingRingBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         hostCoherent, true, g_stagingBuf[i],
                         g_stagingMem[i]) ||
        vkMapMemory(g_device, g_stagingMem[i], 0u, kStagingRingBytes, 0u,
                    &g_stagingMapped[i]) != VK_SUCCESS) {
      g_farInitFailed = true;
      return false;
    }

    const VkDeviceSize aabbBytes =
        VkDeviceSize(kAabbStagingMaxBricks) * sizeof(VkAabbPositionsKHR);
    if (!createFarBuffer(
            aabbBytes,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            hostCoherent, true, g_aabbStagingBuf[i], g_aabbStagingMem[i]) ||
        vkMapMemory(g_device, g_aabbStagingMem[i], 0u, aabbBytes, 0u,
                    &g_aabbStagingMapped[i]) != VK_SUCCESS) {
      g_farInitFailed = true;
      return false;
    }
    g_aabbStagingAddr[i] =
        getBufferDeviceAddress(g_device, g_aabbStagingBuf[i]);

    if (!createFarBuffer(kNearChunkMaskBytes,
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, hostCoherent,
                         false, g_nearMaskBuf[i], g_nearMaskMem[i]) ||
        vkMapMemory(g_device, g_nearMaskMem[i], 0u, kNearChunkMaskBytes, 0u,
                    &g_nearMaskMapped[i]) != VK_SUCCESS) {
      g_farInitFailed = true;
      return false;
    }
    std::memset(g_nearMaskMapped[i], 0, kNearChunkMaskBytes);

    const VkDeviceSize instBytes =
        VkDeviceSize(kMaxTlasInstances) *
        sizeof(VkAccelerationStructureInstanceKHR);
    if (!createFarBuffer(
            instBytes,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            hostCoherent, false, g_tlasInstBuf[i], g_tlasInstMem[i]) ||
        vkMapMemory(g_device, g_tlasInstMem[i], 0u, instBytes, 0u,
                    &g_tlasInstMapped[i]) != VK_SUCCESS) {
      g_farInitFailed = true;
      return false;
    }
    g_tlasInstAddr[i] = getBufferDeviceAddress(g_device, g_tlasInstBuf[i]);
  }

  VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
  qpci.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
  qpci.queryCount = kMaxCompactQueries;
  if (vkCreateQueryPool(g_device, &qpci, nullptr, &g_compactQueryPool) !=
      VK_SUCCESS) {
    g_compactQueryPool = VK_NULL_HANDLE;
  }
  g_compactQueryInUse.fill(false);

  // Compute 描述符布局（17 绑定：+13 hitInfo R32UI, +14 preFilter SSBO, +15 k1Landing SSBO, +16 sceneDepthOut R32F）
  std::array<VkDescriptorSetLayoutBinding, 18> bindings{};
  bindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                 VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bindings[1] = {1u, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u,
                 VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  for (uint32_t b = 2u; b <= 6u; ++b) {
    bindings[b] = {b, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  }
  for (uint32_t b = 7u; b <= 10u; ++b) {
    bindings[b] = {b, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  }
  bindings[11] = {11u, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u,
                  VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bindings[12] = {12u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                  VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bindings[13] = {13u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                  VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bindings[14] = {14u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                  VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bindings[15] = {15u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                  VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bindings[17] = {17u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                  VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bindings[16] = {16u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                  VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

  VkDescriptorSetLayoutCreateInfo dslci{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dslci.bindingCount = static_cast<uint32_t>(bindings.size());
  dslci.pBindings = bindings.data();
  if (vkCreateDescriptorSetLayout(g_device, &dslci, nullptr,
                                  &g_farDescLayout) != VK_SUCCESS) {
    g_farInitFailed = true;
    return false;
  }

  VkDescriptorPoolSize poolSizes[5] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kFarRingCount},
      {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, kFarRingCount * 2u},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kFarRingCount * 8u},
      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kFarRingCount * 6u},
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kFarRingCount}};
  VkDescriptorPoolCreateInfo dpci{
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpci.maxSets = kFarRingCount;
  dpci.poolSizeCount = 5u;
  dpci.pPoolSizes = poolSizes;
  if (vkCreateDescriptorPool(g_device, &dpci, nullptr, &g_farDescPool) !=
      VK_SUCCESS) {
    g_farInitFailed = true;
    return false;
  }

  std::array<VkDescriptorSetLayout, kFarRingCount> layouts{};
  layouts.fill(g_farDescLayout);
  VkDescriptorSetAllocateInfo dsai{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dsai.descriptorPool = g_farDescPool;
  dsai.descriptorSetCount = kFarRingCount;
  dsai.pSetLayouts = layouts.data();
  if (vkAllocateDescriptorSets(g_device, &dsai, g_farDescSets.data()) !=
      VK_SUCCESS) {
    g_farInitFailed = true;
    return false;
  }

  VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                          sizeof(FarVoxelTracePush)};
  VkPipelineLayoutCreateInfo plci{
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plci.setLayoutCount = 1u;
  plci.pSetLayouts = &g_farDescLayout;
  plci.pushConstantRangeCount = 1u;
  plci.pPushConstantRanges = &pcr;
  if (vkCreatePipelineLayout(g_device, &plci, nullptr, &g_farPipeLayout) !=
      VK_SUCCESS) {
    g_farInitFailed = true;
    return false;
  }

  std::vector<uint8_t> spv;
  try {
    spv = loadSpv("shaders/orion_lod_brick_trace.comp.spv");
  } catch (const std::exception &e) {
    RTLog(std::string("[FAR-VOXEL-RT] missing spv: ") + e.what());
    g_farInitFailed = true;
    return false;
  }
  VkShaderModule mod = createShaderModule(g_device, spv);
  VkComputePipelineCreateInfo cpci{
      VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  cpci.stage.module = mod;
  cpci.stage.pName = "main";
  cpci.layout = g_farPipeLayout;
  VkResult pres = vkCreateComputePipelines(g_device, VK_NULL_HANDLE, 1u, &cpci,
                                           nullptr, &g_farTracePipeline);
  vkDestroyShaderModule(g_device, mod, nullptr);
  if (pres != VK_SUCCESS) {
    RTLog("[FAR-VOXEL-RT] failed to create orion_lod_brick_trace compute pipeline");
    g_farInitFailed = true;
    return false;
  }

  g_farInitialized = true;
  RTLog("[FAR-VOXEL-RT] Phase1.5+2 initialized: BrickPool=" +
        std::to_string(kMaxBricks) + " VoxelPool=" +
        std::to_string(kMaxVoxels) + " SingleTlas=" +
        std::to_string(g_farSingleTlasBytes / 1024u) +
        " KB scratchAlign=" + std::to_string(g_scratchAlignment));

  // 立即将真实远景 TLAS + Brick SSBO 写入主 RT 6 槽描述符环（binding 112..117）
  updateFarVoxelRtMainRtDescriptors();
  return true;
}

static void evictFarthestRegionsIfNeeded(double camX, double camZ,
                                         bool forceOne) {
  auto effUsedBricks = []() -> uint32_t {
    return (g_brickAlloc.used > g_pendingRetireBricks)
               ? (g_brickAlloc.used - g_pendingRetireBricks)
               : 0u;
  };
  auto effUsedVoxels = []() -> uint32_t {
    return (g_voxelAlloc.used > g_pendingRetireVoxels)
               ? (g_voxelAlloc.used - g_pendingRetireVoxels)
               : 0u;
  };
  auto effUsedBlas = []() -> VkDeviceSize {
    return (g_totalBlasBytes > g_pendingRetireBlasBytes)
               ? (g_totalBlasBytes - g_pendingRetireBlasBytes)
               : 0u;
  };

  const bool overBricks = effUsedBricks() > (kMaxBricks * 85u) / 100u;
  const bool overVoxels = effUsedVoxels() > (kMaxVoxels * 85u) / 100u;
  const bool overBlas = effUsedBlas() > kBlasBudgetHardBytes;
  if (!forceOne && !overBricks && !overVoxels && !overBlas) {
    return;
  }

  struct Candidate {
    RegionKey key;
    bool inActiveTlas;
    double distSq;
    uint64_t lastUsed;
  };
  std::vector<Candidate> cands;
  cands.reserve(g_farRegions.size());
  for (const auto &kv : g_farRegions) {
    const auto &r = kv.second;
    if (r.blas == VK_NULL_HANDLE && r.brickCount == 0u) {
      continue;
    }
    const double half = 0.5 * static_cast<double>(kMacroBlocks[r.key.lod]);
    const double dx = (static_cast<double>(r.originWorldX) + half) - camX;
    const double dz = (static_cast<double>(r.originWorldZ) + half) - camZ;
    const bool active = (r.lastUsedFrame + 30u >= g_farFrame);
    cands.push_back({r.key, active, dx * dx + dz * dz, r.lastUsedFrame});
  }
  // 严格先淘汰已被细级/粗级遮蔽的闲置区（如已被 L0 替代的旧 L1），再按从远到近淘汰，绝不伤及近场可见区
  std::sort(cands.begin(), cands.end(), [](const Candidate &a, const Candidate &b) {
    if (a.inActiveTlas != b.inActiveTlas) {
      return !a.inActiveTlas;
    }
    if (std::abs(a.distSq - b.distSq) > 1.0) {
      return a.distSq > b.distSq;
    }
    return a.lastUsed < b.lastUsed;
  });

  uint32_t evicted = 0u;
  const uint32_t maxEvictThisFrame = forceOne ? 8u : 12u;
  std::vector<int64_t> newlyEvictedKeys;
  for (const auto &c : cands) {
    auto it = g_farRegions.find(c.key);
    if (it == g_farRegions.end()) {
      continue;
    }
    const int32_t lod = it->first.lod;
    if (lod >= 0 && lod < kFarLevels) {
      const int32_t colsSide = kColsPerRegSide[lod];
      for (const auto &ckv : it->second.columns) {
        const int32_t localCx = static_cast<int32_t>(ckv.first) % colsSide;
        const int32_t localCz = static_cast<int32_t>(ckv.first) / colsSide;
        newlyEvictedKeys.push_back(packFarColKey(
            lod, it->first.regX * colsSide + localCx,
            it->first.regZ * colsSide + localCz));
      }
    }
    ++g_handoff.evicted;
    g_handoff.recent += c.inActiveTlas;
    g_handoff.forced += forceOne;
    g_handoff.bricks += it->second.brickCount;
    g_handoff.voxels += it->second.voxelCount;
    if (lod >= 0 && lod < kFarLevels) ++g_handoff.byLod[lod];
    retireRegionGpuState(it->second, false);
    g_farRegions.erase(it);
    g_tlasTopologyDirty = true;
    ++evicted;
    if (evicted >= maxEvictThisFrame) {
      break;
    }
    if (!forceOne &&
        effUsedBricks() < (kMaxBricks * 75u) / 100u &&
        effUsedVoxels() < (kMaxVoxels * 75u) / 100u &&
        effUsedBlas() < kBlasBudgetSoftBytes) {
      break;
    }
  }
  if (!newlyEvictedKeys.empty()) {
    std::lock_guard<std::mutex> lk(g_farMutex);
    const size_t avail = (g_farEvictedColKeys.size() < 32768u)
                             ? (32768u - g_farEvictedColKeys.size())
                             : 0u;
    const size_t toCopy = std::min(avail, newlyEvictedKeys.size());
    if (toCopy > 0u) {
      g_farEvictedColKeys.insert(g_farEvictedColKeys.end(),
                                 newlyEvictedKeys.begin(),
                                 newlyEvictedKeys.begin() + toCopy);
    }
  }
}

static void processBlasCompactions(VkCommandBuffer cmd) {
  if (g_compactQueryPool == VK_NULL_HANDLE || g_pendingCompactions.empty()) {
    return;
  }
  auto createAS = getCreateAccelerationStructure();
  auto cmdCopyAS = getCmdCopyAccelerationStructure();
  auto getASAddr = getGetAccelerationStructureDeviceAddress();
  if (!createAS || !cmdCopyAS || !getASAddr) {
    return;
  }

  const auto compactT0 = std::chrono::steady_clock::now();
  uint32_t done = 0u;
  size_t checked = 0u;
  const size_t total = g_pendingCompactions.size();
  while (checked < total && done < kMaxBlasCompactsPerFrame &&
         !g_pendingCompactions.empty()) {
    if (kFAR_RT_CPU_BUDGET_OPT && done > 0u) {
      const double elapsedMs =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - compactT0)
              .count();
      if (elapsedMs >= kBlasCompactCpuBudgetMs) {
        break;
      }
    }
    ++checked;
    PendingCompaction pc = g_pendingCompactions.front();
    if (pc.readyAfterFrame > g_farFrame) {
      break;
    }
    g_pendingCompactions.pop_front();

    auto it = g_farRegions.find(pc.key);
    if (it == g_farRegions.end() || it->second.blasGen != pc.blasGen ||
        it->second.blas != pc.srcBlas) {
      g_compactQueryInUse[pc.queryIdx] = false;
      continue;
    }

    uint64_t compactedSize = 0u;
    VkResult qr = vkGetQueryPoolResults(
        g_device, g_compactQueryPool, pc.queryIdx, 1u, sizeof(uint64_t),
        &compactedSize, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
    if (qr == VK_NOT_READY) {
      g_pendingCompactions.push_back(pc);
      continue;
    }
    g_compactQueryInUse[pc.queryIdx] = false;
    if (qr != VK_SUCCESS || compactedSize == 0u ||
        compactedSize >= pc.srcBytes) {
      it->second.compacted = true;
      continue;
    }

    const VkDeviceSize allocBytes = alignUpSize(compactedSize, 256u);
    VkBuffer compactBindBuf = VK_NULL_HANDLE;
    VkDeviceSize compactBindOff = 0u;
    VkBuffer compactBuf = VK_NULL_HANDLE;
    VkDeviceMemory compactMem = VK_NULL_HANDLE;
    uint32_t compactPoolOff = 0u;
    uint32_t compactPoolCount = 0u;
    if (!allocFarBlasStorage(allocBytes, compactBindBuf, compactBindOff,
                             compactBuf, compactMem, compactPoolOff,
                             compactPoolCount)) {
      continue;
    }

    VkAccelerationStructureCreateInfoKHR asci{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    asci.buffer = compactBindBuf;
    asci.offset = compactBindOff;
    asci.size = allocBytes;
    asci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    VkAccelerationStructureKHR compactAs = VK_NULL_HANDLE;
    if (createAS(g_device, &asci, nullptr, &compactAs) != VK_SUCCESS) {
      releaseFarBlasStorageImmediate(compactBuf, compactMem, compactPoolOff,
                                     compactPoolCount);
      continue;
    }

    VkCopyAccelerationStructureInfoKHR copyInfo{
        VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR};
    copyInfo.src = pc.srcBlas;
    copyInfo.dst = compactAs;
    copyInfo.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
    cmdCopyAS(cmd, &copyInfo);

    VkAccelerationStructureDeviceAddressInfoKHR addrInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    addrInfo.accelerationStructure = compactAs;
    VkDeviceAddress compactAddr = getASAddr(g_device, &addrInfo);

    RetiredGpuResource oldBlas{};
    oldBlas.as = it->second.blas;
    oldBlas.buf = it->second.blasBuf;
    oldBlas.mem = it->second.blasMem;
    oldBlas.blasPoolOffsetUnits = it->second.blasPoolOffsetUnits;
    oldBlas.blasPoolCountUnits = it->second.blasPoolCountUnits;
    oldBlas.blasBytesToSubtract = it->second.blasBytes;
    enqueueRetire(oldBlas);

    it->second.blas = compactAs;
    it->second.blasBuf = compactBuf;
    it->second.blasMem = compactMem;
    it->second.blasPoolOffsetUnits = compactPoolOff;
    it->second.blasPoolCountUnits = compactPoolCount;
    it->second.blasAddr = compactAddr;
    it->second.blasBytes = allocBytes;
    it->second.compacted = true;
    g_totalBlasBytes += allocBytes;
    g_tlasTopologyDirty = true;
    ++done;
  }

  if (done > 0u) {
    VkMemoryBarrier bar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    bar.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    bar.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         0u, 1u, &bar, 0u, nullptr, 0u, nullptr);
  }
}

static void processDirtyRegionBuilds(VkCommandBuffer cmd, uint32_t ringIdx,
                                     double camX, double camZ) {
  auto createAS = getCreateAccelerationStructure();
  auto getBuildSizes = getGetAccelerationStructureBuildSizes();
  auto cmdBuildAS = getCmdBuildAccelerationStructures();
  auto getASAddr = getGetAccelerationStructureDeviceAddress();
  auto cmdWriteProps = getCmdWriteAccelerationStructuresProperties();

  struct BuildCand {
    RegionKey key;
    bool hasBlas;
    double distSq;
  };
  std::vector<BuildCand> dirtyList;
  for (const auto &kv : g_farRegions) {
    const auto &r = kv.second;
    if (!r.dirty || r.columns.empty()) {
      continue;
    }
    const uint32_t fullMask =
        (1u << (kColsPerRegSide[r.key.lod] * kColsPerRegSide[r.key.lod])) - 1u;
    const bool complete = ((r.presentColMask & fullMask) == fullMask);
    if (r.blas != VK_NULL_HANDLE && !complete &&
        (g_farFrame - r.dirtySinceFrame) < 2u) {
      continue;
    }
    const double half = 0.5 * static_cast<double>(kMacroBlocks[r.key.lod]);
    const double dx = (static_cast<double>(r.originWorldX) + half) - camX;
    const double dz = (static_cast<double>(r.originWorldZ) + half) - camZ;
    dirtyList.push_back({r.key, r.blas != VK_NULL_HANDLE, dx * dx + dz * dz});
  }
  if (dirtyList.empty()) {
    return;
  }

  std::sort(dirtyList.begin(), dirtyList.end(),
            [](const BuildCand &a, const BuildCand &b) {
              if (a.hasBlas != b.hasBlas) {
                return !a.hasBlas;
              }
              return a.distSq < b.distSq;
            });

  VkDeviceSize stagingCursor = 0u;
  uint32_t aabbCursor = 0u;
  VkDeviceSize scratchCursor = 0u;
  uint32_t builtCount = 0u;
  bool anyBufferCopied = false;

  std::vector<FarLodBrickMeta> flatMetas;
  std::vector<uint8_t> flatMasks;
  std::vector<uint32_t> flatMats;
  std::vector<BrickPreFilterGpu> flatPreFilter;
  std::vector<VkAabbPositionsKHR> flatAabbs;

  const auto buildT0 = std::chrono::steady_clock::now();
  for (const auto &cand : dirtyList) {
    if (builtCount >= kMaxBlasBuildsPerFrame) {
      break;
    }
    if (kFAR_RT_CPU_BUDGET_OPT && builtCount > 0u) {
      const double elapsedMs =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - buildT0)
              .count();
      if (elapsedMs >= kBlasBuildCpuBudgetMs) {
        break;
      }
    }
    auto it = g_farRegions.find(cand.key);
    if (it == g_farRegions.end()) {
      continue;
    }
    MacroRegion &reg = it->second;
    const int32_t lod = reg.key.lod;
    const int32_t colsSide = kColsPerRegSide[lod];
    const float xzStep = static_cast<float>(1u << lod);

    uint32_t totalBricks = 0u;
    uint32_t totalVoxels = 0u;
    for (const auto &ckv : reg.columns) {
      totalBricks += static_cast<uint32_t>(ckv.second.metas.size());
      totalVoxels += static_cast<uint32_t>(ckv.second.voxelMats.size());
    }
    if (totalBricks == 0u || totalVoxels == 0u) {
      reg.dirty = false;
      continue;
    }
    if (aabbCursor + totalBricks > kAabbStagingMaxBricks) {
      if (builtCount > 0u) {
        break;
      }
      continue;
    }

    const VkDeviceSize metaBytes = totalBricks * sizeof(FarLodBrickMeta);
    const VkDeviceSize maskBytes = VkDeviceSize(totalBricks) * 64ull;
    const VkDeviceSize matBytes = totalVoxels * sizeof(uint32_t);
    const VkDeviceSize preFilterBytes =
        VkDeviceSize(totalBricks) * sizeof(BrickPreFilterGpu);
    const VkDeviceSize regMetaBytes = sizeof(FarLodRegionMeta);
    const VkDeviceSize needStaging = alignUpSize(metaBytes, 16u) +
                                     alignUpSize(maskBytes, 16u) +
                                     alignUpSize(matBytes, 16u) +
                                     alignUpSize(preFilterBytes, 16u) +
                                     alignUpSize(regMetaBytes, 16u);
    if (stagingCursor + needStaging > kStagingRingBytes) {
      if (builtCount > 0u) {
        break;
      }
      RTLog("[FAR-VOXEL-RT] warn: single region exceeds staging cap (" +
            std::to_string(needStaging / 1024u) + " KB) lod=" +
            std::to_string(lod) + " bricks=" + std::to_string(totalBricks) +
            " voxels=" + std::to_string(totalVoxels));
      reg.dirty = false;
      continue;
    }

    uint32_t newBrickOff = 0u;
    uint32_t newVoxelOff = 0u;
    bool gotBrick = g_brickAlloc.alloc(totalBricks, newBrickOff);
    bool gotVoxel = gotBrick && g_voxelAlloc.alloc(totalVoxels, newVoxelOff);
    if (!gotBrick || !gotVoxel) {
      if (gotBrick) {
        g_brickAlloc.freeRange(newBrickOff, totalBricks);
      }
      evictFarthestRegionsIfNeeded(camX, camZ, true);
      gotBrick = g_brickAlloc.alloc(totalBricks, newBrickOff);
      gotVoxel = gotBrick && g_voxelAlloc.alloc(totalVoxels, newVoxelOff);
      if (!gotBrick || !gotVoxel) {
        ++g_handoff.retryFailed;
        if (gotBrick) {
          g_brickAlloc.freeRange(newBrickOff, totalBricks);
        }
        break;
      }
    }

    uint32_t regSlot = reg.regionSlot;
    if (regSlot == UINT32_MAX) {
      regSlot = allocRegionSlot();
      if (regSlot == UINT32_MAX) {
        g_brickAlloc.freeRange(newBrickOff, totalBricks);
        g_voxelAlloc.freeRange(newVoxelOff, totalVoxels);
        break;
      }
    }

    flatMetas.clear();
    flatMasks.clear();
    flatMats.clear();
    flatAabbs.clear();
    flatMetas.reserve(totalBricks);
    flatMasks.reserve(totalBricks * 64u);
    flatMats.reserve(totalVoxels);
    flatAabbs.reserve(totalBricks);

    uint32_t curVoxelRel = 0u;
    for (const auto &ckv : reg.columns) {
      const uint8_t subCol = ckv.first;
      const int32_t localCx = subCol % colsSide;
      const int32_t localCz = subCol / colsSide;
      const int16_t brickOffX = static_cast<int16_t>(localCx * 4);
      const int16_t brickOffZ = static_cast<int16_t>(localCz * 4);
      const auto &col = ckv.second;

      for (size_t bi = 0u; bi < col.metas.size(); ++bi) {
        FarLodBrickMeta bm = col.metas[bi];
        bm.localBrickX = static_cast<int16_t>(bm.localBrickX + brickOffX);
        bm.localBrickZ = static_cast<int16_t>(bm.localBrickZ + brickOffZ);
        bm.voxelBaseOffset = newVoxelOff + curVoxelRel + bm.voxelBaseOffset;
        flatMetas.push_back(bm);

        const uint32_t pb = bm.packedBounds;
        const float bMinX = static_cast<float>(pb & 7u);
        const float bMinY = static_cast<float>((pb >> 3u) & 7u);
        const float bMinZ = static_cast<float>((pb >> 6u) & 7u);
        const float bMaxX = static_cast<float>(((pb >> 9u) & 7u) + 1u);
        const float bMaxY = static_cast<float>(((pb >> 12u) & 7u) + 1u);
        const float bMaxZ = static_cast<float>(((pb >> 15u) & 7u) + 1u);

        VkAabbPositionsKHR aabb{};
        aabb.minX = (static_cast<float>(bm.localBrickX) * 8.0f + bMinX) * xzStep;
        aabb.minY = static_cast<float>(bm.localBrickY) * 8.0f + bMinY;
        aabb.minZ = (static_cast<float>(bm.localBrickZ) * 8.0f + bMinZ) * xzStep;
        aabb.maxX = (static_cast<float>(bm.localBrickX) * 8.0f + bMaxX) * xzStep;
        aabb.maxY = static_cast<float>(bm.localBrickY) * 8.0f + bMaxY;
        aabb.maxZ = (static_cast<float>(bm.localBrickZ) * 8.0f + bMaxZ) * xzStep;
        g_uploadLoY = std::min(g_uploadLoY, int(aabb.minY));
        g_uploadHiY = std::max(g_uploadHiY, int(aabb.maxY));
        g_uploadAbove += aabb.maxY > 320.f;
        g_uploadBelow += aabb.minY < -64.f;
        flatAabbs.push_back(aabb);
      }
      flatMasks.insert(flatMasks.end(), col.masks.begin(), col.masks.end());
      flatMats.insert(flatMats.end(), col.voxelMats.begin(), col.voxelMats.end());
      curVoxelRel += static_cast<uint32_t>(col.voxelMats.size());
    }

    // Extract true 3D emissive lights (calibrated for physical 1/(d^2+softCore)) + M2 BrickPreFilterGpu
    {
      reg.lights.clear();
      flatPreFilter.assign(flatMetas.size(), BrickPreFilterGpu{});
      const float lodScale = std::pow(xzStep, 0.75f);
      const uint32_t lodBits = (static_cast<uint32_t>(lod) & 7u) << 14u;
      for (size_t bi = 0u; bi < flatMetas.size(); ++bi) {
        const FarLodBrickMeta &bm = flatMetas[bi];
        const uint32_t voxelStart = bm.voxelBaseOffset - newVoxelOff;
        const uint8_t *maskPtr = flatMasks.data() + bi * 64u;
        const float brickOrgX =
            static_cast<float>(reg.originWorldX) + static_cast<float>(bm.localBrickX) * 8.0f * xzStep;
        const float brickOrgY = static_cast<float>(bm.localBrickY) * 8.0f;
        const float brickOrgZ =
            static_cast<float>(reg.originWorldZ) + static_cast<float>(bm.localBrickZ) * 8.0f * xzStep;

        float ex = 0.0f, ey = 0.0f, ez = 0.0f, er = 0.0f, eg = 0.0f, eb = 0.0f;
        uint32_t eCount = 0u;
        uint32_t eTile = 2047u;

        float gx = 0.0f, gy = 0.0f, gz = 0.0f, gr = 0.0f, gg = 0.0f, gb = 0.0f, gwSum = 0.0f;
        uint32_t gCount = 0u;
        uint32_t glassCount = 0u;

        BrickPreFilterGpu &pf = flatPreFilter[bi];
        // L2+ surface bricks: bounds[18..31] and flags[3..7] carry
        // eight density tiers and the strongest source's colour family.
        if (lod >= 2) {
          const uint32_t summary = (bm.packedBounds >> 18u) |
                                   (uint32_t(bm.flags >> 3u) << 14u);
          pf.pad0 = summary & 65535u;
          if (pf.pad0) {
            float r, g, b;
            farLightFamilyRgb(summary >> 16u, r, g, b);
            pf.pad1 = packRgb9e5Cpu(r, g, b);
          }
        }
        uint32_t rank = 0u;
        for (uint32_t s = 0u; s < 8u; ++s) {
          if ((bm.subMask & (1u << s)) == 0u) {
            continue;
          }
          uint64_t m64 = 0ull;
          std::memcpy(&m64, maskPtr + s * 8u, sizeof(uint64_t));
          const uint32_t sx = (s & 1u) << 2u;
          const uint32_t sy = ((s >> 1u) & 1u) << 2u;
          const uint32_t sz = ((s >> 2u) & 1u) << 2u;

          float subEmR = 0.0f, subEmG = 0.0f, subEmB = 0.0f;
          uint8_t auxHist[16]{};
          uint32_t subOccCnt = 0u;
          uint32_t subLitCnt = 0u;

          while (m64 != 0ull) {
            const uint32_t bitIdx = farCountTrailingZeros64(m64);
            m64 &= (m64 - 1ull);
            const uint32_t matIdx = voxelStart + rank;
            ++rank;
            if (matIdx >= flatMats.size()) {
              break;
            }
            const uint32_t mw = flatMats[matIdx];
            const uint32_t mc = (mw >> 23u) & 7u;
            const uint32_t aux4 = (mw >> 26u) & 15u;
            if (mc != 1u && mc != 4u) {
              ++subOccCnt;
              if (aux4 >= 1u && aux4 <= 14u) {
                ++auxHist[aux4];
                ++subLitCnt;
              }
            }
            if (mc == 4u) {
              const float vx = brickOrgX + (static_cast<float>(sx + (bitIdx & 3u)) + 0.5f) * xzStep;
              const float vy = brickOrgY + static_cast<float>(sy + ((bitIdx >> 2u) & 3u)) + 0.5f;
              const float vz = brickOrgZ + (static_cast<float>(sz + ((bitIdx >> 4u) & 3u)) + 0.5f) * xzStep;
              const float tr = static_cast<float>((mw >> 19u) & 15u) * (1.0f / 15.0f);
              const float tg = static_cast<float>((mw >> 15u) & 15u) * (1.0f / 15.0f);
              const float tb = static_cast<float>((mw >> 11u) & 15u) * (1.0f / 15.0f);
              const float lr = std::max(tr * tr, 0.15f);
              const float lg = std::max(tg * tg, 0.15f);
              const float lb = std::max(tb * tb, 0.15f);
              subEmR += lr * 5.8f;
              subEmG += lg * 5.8f;
              subEmB += lb * 5.8f;
              ex += vx; ey += vy; ez += vz;
              er += lr; eg += lg; eb += lb;
              const uint32_t tid = mw & 0x7FFu;
              if (eCount == 0u || (eTile == 2047u && tid < 2047u)) {
                eTile = tid;
              }
              ++eCount;
            } else if ((mc == 3u && aux4 >= 1u) || (mc == 0u && aux4 >= 8u)) {
              const float vx = brickOrgX + (static_cast<float>(sx + (bitIdx & 3u)) + 0.5f) * xzStep;
              const float vy = brickOrgY + static_cast<float>(sy + ((bitIdx >> 2u) & 3u)) + 0.5f;
              const float vz = brickOrgZ + (static_cast<float>(sz + ((bitIdx >> 4u) & 3u)) + 0.5f) * xzStep;
              const uint32_t fam = (aux4 >= 8u && aux4 <= 14u) ? (aux4 - 8u)
                                 : ((aux4 >= 1u && aux4 <= 7u) ? (aux4 - 1u) : 0u);
              float fr, fg, fb;
              farLightFamilyRgb(fam, fr, fg, fb);
              if (mc == 3u) {
                const float winScale = (aux4 >= 8u) ? 1.15f : 0.60f;
                subEmR += fr * winScale;
                subEmG += fg * winScale;
                subEmB += fb * winScale;
              }
              const float w = (aux4 >= 8u) ? 1.0f : 0.55f;
              gx += vx * w; gy += vy * w; gz += vz * w;
              gr += fr * w; gg += fg * w; gb += fb * w;
              gwSum += w;
              ++gCount;
              if (mc == 3u) {
                ++glassCount;
              }
            }
          }

          // Energy-conserving sub-cell average over all 64 voxels in 4x4x4 sub-cell
          pf.em[s] = packRgb9e5Cpu(subEmR * (1.0f / 64.0f),
                                   subEmG * (1.0f / 64.0f),
                                   subEmB * (1.0f / 64.0f));
          uint32_t domAux4 = 0u;
          uint8_t bestHist = 0u;
          for (uint32_t a = 1u; a <= 14u; ++a) {
            if (auxHist[a] > bestHist || (auxHist[a] == bestHist && auxHist[a] > 0u && a > domAux4)) {
              bestHist = auxHist[a];
              domAux4 = a;
            }
          }
          const uint32_t litFrac4 =
              (subOccCnt > 0u)
                  ? std::min(15u, (subLitCnt * 15u + (subOccCnt >> 1u)) / subOccCnt)
                  : 0u;
          const uint32_t subAux8 = (domAux4 & 15u) | ((litFrac4 & 15u) << 4u);
          pf.auxPack[s >> 2u] |= (subAux8 << ((s & 3u) * 8u));
        }

        if (eCount > 0u) {
          const float invE = 1.0f / static_cast<float>(eCount);
          const float pwr = std::min(static_cast<float>(eCount), 8.0f) * 24.0f * lodScale;
          FarNightLightGpu lt{};
          lt.posX = ex * invE;
          lt.posY = ey * invE;
          lt.posZ = ez * invE;
          lt.radius = std::min(110.0f, 30.0f + 16.0f * xzStep);
          lt.fluxR = std::max(er * invE, 0.15f) * pwr;
          lt.fluxG = std::max(eg * invE, 0.15f) * pwr;
          lt.fluxB = std::max(eb * invE, 0.15f) * pwr;
          lt.packedMeta = (eTile & 0x7FFu) | (0u << 11u) | lodBits;
          reg.lights.push_back(lt);
        }
        if (gCount >= (lod >= 2 ? 2u : 4u) && gwSum > 0.01f) {
          const float invG = 1.0f / gwSum;
          const float pwr = std::min(static_cast<float>(gCount), 24.0f) * 3.2f * lodScale;
          FarNightLightGpu lt{};
          lt.posX = gx * invG;
          lt.posY = gy * invG;
          lt.posZ = gz * invG;
          lt.radius = std::min(160.0f, 48.0f + 22.0f * xzStep);
          lt.fluxR = gr * invG * pwr;
          lt.fluxG = gg * invG * pwr;
          lt.fluxB = gb * invG * pwr;
          const uint32_t kindBits = ((glassCount > 0u) ? 1u : 2u) << 11u;
          lt.packedMeta = 2047u | kindBits | lodBits;
          reg.lights.push_back(lt);
        }
      }

      reg.beforeRegionCap = static_cast<uint32_t>(reg.lights.size());
      reg.regionalLoss = reg.regionalFolded = 0;
      if (reg.lights.size() > kMaxLightsPerRegion) {
        static night_budget::Planner local;
        local.select(reg.lights,0,0,true);
        local.fold(reg.lights);
        const auto &e=local.energy[0];
        reg.regionalFolded=e.folded;
        reg.regionalLoss=std::max(0.,e.input-e.selected-e.folded);
      }
      g_farNightLightsDirty = true;
    }

    VkAccelerationStructureGeometryKHR blasGeom{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    blasGeom.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
    blasGeom.flags = 0u;
    blasGeom.geometry.aabbs.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
    blasGeom.geometry.aabbs.stride = sizeof(VkAabbPositionsKHR);
    blasGeom.geometry.aabbs.data.deviceAddress =
        g_aabbStagingAddr[ringIdx] +
        VkDeviceSize(aabbCursor) * sizeof(VkAabbPositionsKHR);

    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    buildInfo.flags =
        VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
        VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
    buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.geometryCount = 1u;
    buildInfo.pGeometries = &blasGeom;

    VkAccelerationStructureBuildSizesInfoKHR buildSizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    getBuildSizes(g_device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                  &buildInfo, &totalBricks, &buildSizes);

    const VkDeviceSize scratchNeed =
        alignUpSize(buildSizes.buildScratchSize, g_scratchAlignment);
    if (scratchCursor + scratchNeed > kSharedScratchBytes) {
      g_brickAlloc.freeRange(newBrickOff, totalBricks);
      g_voxelAlloc.freeRange(newVoxelOff, totalVoxels);
      if (reg.regionSlot == UINT32_MAX) {
        freeRegionSlot(regSlot);
      }
      break;
    }

    const VkDeviceSize blasAllocBytes =
        alignUpSize(buildSizes.accelerationStructureSize, 256u);
    VkBuffer newBlasBindBuf = VK_NULL_HANDLE;
    VkDeviceSize newBlasBindOff = 0u;
    VkBuffer newBlasBuf = VK_NULL_HANDLE;
    VkDeviceMemory newBlasMem = VK_NULL_HANDLE;
    uint32_t newBlasPoolOff = 0u;
    uint32_t newBlasPoolCount = 0u;
    if (!allocFarBlasStorage(blasAllocBytes, newBlasBindBuf, newBlasBindOff,
                             newBlasBuf, newBlasMem, newBlasPoolOff,
                             newBlasPoolCount)) {
      g_brickAlloc.freeRange(newBrickOff, totalBricks);
      g_voxelAlloc.freeRange(newVoxelOff, totalVoxels);
      if (reg.regionSlot == UINT32_MAX) {
        freeRegionSlot(regSlot);
      }
      break;
    }

    VkAccelerationStructureCreateInfoKHR asci{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    asci.buffer = newBlasBindBuf;
    asci.offset = newBlasBindOff;
    asci.size = blasAllocBytes;
    asci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    VkAccelerationStructureKHR newBlas = VK_NULL_HANDLE;
    if (createAS(g_device, &asci, nullptr, &newBlas) != VK_SUCCESS) {
      releaseFarBlasStorageImmediate(newBlasBuf, newBlasMem, newBlasPoolOff,
                                     newBlasPoolCount);
      g_brickAlloc.freeRange(newBrickOff, totalBricks);
      g_voxelAlloc.freeRange(newVoxelOff, totalVoxels);
      if (reg.regionSlot == UINT32_MAX) {
        freeRegionSlot(regSlot);
      }
      break;
    }

    uint8_t *stgBase = static_cast<uint8_t *>(g_stagingMapped[ringIdx]);
    const VkDeviceSize offMeta = stagingCursor;
    std::memcpy(stgBase + offMeta, flatMetas.data(), metaBytes);
    stagingCursor = alignUpSize(offMeta + metaBytes, 16u);

    const VkDeviceSize offMask = stagingCursor;
    std::memcpy(stgBase + offMask, flatMasks.data(), maskBytes);
    stagingCursor = alignUpSize(offMask + maskBytes, 16u);

    const VkDeviceSize offMat = stagingCursor;
    std::memcpy(stgBase + offMat, flatMats.data(), matBytes);
    stagingCursor = alignUpSize(offMat + matBytes, 16u);

    const VkDeviceSize offPreFilter = stagingCursor;
    std::memcpy(stgBase + offPreFilter, flatPreFilter.data(), preFilterBytes);
    stagingCursor = alignUpSize(offPreFilter + preFilterBytes, 16u);

    FarLodRegionMeta rm{};
    rm.originWorldX = reg.originWorldX;
    rm.originWorldY = 0;
    rm.originWorldZ = reg.originWorldZ;
    rm.brickBaseIndex = newBrickOff;
    rm.lodLevel = static_cast<uint32_t>(lod);
    rm.brickCount = totalBricks;
    const VkDeviceSize offReg = stagingCursor;
    std::memcpy(stgBase + offReg, &rm, sizeof(rm));
    stagingCursor = alignUpSize(offReg + sizeof(rm), 16u);

    if (!anyBufferCopied) {
      VkMemoryBarrier preBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      preBar.srcAccessMask =
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
          VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
          VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
          VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
      preBar.dstAccessMask =
          VK_ACCESS_TRANSFER_WRITE_BIT |
          VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
          VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
      vkCmdPipelineBarrier(
          cmd,
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
              VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
              VK_PIPELINE_STAGE_TRANSFER_BIT |
              VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
          VK_PIPELINE_STAGE_TRANSFER_BIT |
              VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
          0u, 1u, &preBar, 0u, nullptr, 0u, nullptr);
    }

    VkBufferCopy cpMeta{offMeta, VkDeviceSize(newBrickOff) * sizeof(FarLodBrickMeta),
                        metaBytes};
    vkCmdCopyBuffer(cmd, g_stagingBuf[ringIdx], g_brickMetaBuf, 1u, &cpMeta);
    VkBufferCopy cpMask{offMask, VkDeviceSize(newBrickOff) * 64ull, maskBytes};
    vkCmdCopyBuffer(cmd, g_stagingBuf[ringIdx], g_brickMaskBuf, 1u, &cpMask);
    VkBufferCopy cpMat{offMat, VkDeviceSize(newVoxelOff) * sizeof(uint32_t),
                       matBytes};
    vkCmdCopyBuffer(cmd, g_stagingBuf[ringIdx], g_voxelMatBuf, 1u, &cpMat);
    VkBufferCopy cpPreFilter{
        offPreFilter, VkDeviceSize(newBrickOff) * sizeof(BrickPreFilterGpu),
        preFilterBytes};
    vkCmdCopyBuffer(cmd, g_stagingBuf[ringIdx], g_brickPreFilterBuf, 1u,
                    &cpPreFilter);
    // Zero newly allocated Brick Surface Radiance Cache slots so evicted slots never leak stale light
    vkCmdFillBuffer(
        cmd, g_brickRadCacheBuf,
        VkDeviceSize(newBrickOff) * kBrickRadCacheUintsPerBrick * sizeof(uint32_t),
        VkDeviceSize(totalBricks) * kBrickRadCacheUintsPerBrick * sizeof(uint32_t),
        0u);
    // Only clear timestamps whose sampled brick belongs to this allocation.
    const auto firstStamp = (newBrickOff + 15u) / 16u;
    const auto endStamp = (newBrickOff + totalBricks + 15u) / 16u;
    if (endStamp > firstStamp)
      vkCmdFillBuffer(cmd, g_brickRadCacheBuf,
                      kCacheDataBytes + firstStamp * kCacheStride,
                      (endStamp - firstStamp) * kCacheStride, 0u);
    VkBufferCopy cpReg{offReg, VkDeviceSize(regSlot) * sizeof(FarLodRegionMeta),
                       sizeof(rm)};
    vkCmdCopyBuffer(cmd, g_stagingBuf[ringIdx], g_regionMetaBuf, 1u, &cpReg);
    anyBufferCopied = true;

    auto *aabbDst =
        static_cast<VkAabbPositionsKHR *>(g_aabbStagingMapped[ringIdx]) +
        aabbCursor;
    std::memcpy(aabbDst, flatAabbs.data(),
                totalBricks * sizeof(VkAabbPositionsKHR));
    aabbCursor += totalBricks;

    buildInfo.dstAccelerationStructure = newBlas;
    buildInfo.scratchData.deviceAddress =
        alignUpSize(g_sharedScratchAddr + scratchCursor, g_scratchAlignment);
    scratchCursor += scratchNeed;

    VkAccelerationStructureBuildRangeInfoKHR rangeInfo{};
    rangeInfo.primitiveCount = totalBricks;
    const VkAccelerationStructureBuildRangeInfoKHR *pRange = &rangeInfo;
    cmdBuildAS(cmd, 1u, &buildInfo, &pRange);

    if (g_compactQueryPool != VK_NULL_HANDLE && cmdWriteProps != nullptr) {
      uint32_t qIdx = UINT32_MAX;
      for (uint32_t q = 0u; q < kMaxCompactQueries; ++q) {
        if (!g_compactQueryInUse[q]) {
          qIdx = q;
          break;
        }
      }
      if (qIdx != UINT32_MAX) {
        VkMemoryBarrier asBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        asBar.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        asBar.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        vkCmdPipelineBarrier(
            cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0u, 1u,
            &asBar, 0u, nullptr, 0u, nullptr);

        vkCmdResetQueryPool(cmd, g_compactQueryPool, qIdx, 1u);
        cmdWriteProps(cmd, 1u, &newBlas,
                      VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
                      g_compactQueryPool, qIdx);
        g_compactQueryInUse[qIdx] = true;

        PendingCompaction pc{};
        pc.key = reg.key;
        pc.blasGen = g_farBlasGenCounter + 1u;
        pc.srcBlas = newBlas;
        pc.srcBytes = blasAllocBytes;
        pc.queryIdx = qIdx;
        pc.readyAfterFrame = g_farFrame + 4u;
        g_pendingCompactions.push_back(pc);
      }
    }

    VkAccelerationStructureDeviceAddressInfoKHR addrInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    addrInfo.accelerationStructure = newBlas;
    VkDeviceAddress newBlasAddr = getASAddr(g_device, &addrInfo);

    retireRegionGpuState(reg, true);

    reg.regionSlot = regSlot;
    reg.brickOffset = newBrickOff;
    reg.brickCount = totalBricks;
    reg.voxelOffset = newVoxelOff;
    reg.voxelCount = totalVoxels;
    reg.brickSubMasks.resize(totalBricks);
    for (uint32_t bi = 0u; bi < totalBricks; ++bi) {
      reg.brickSubMasks[bi] = flatMetas[bi].subMask;
    }
    reg.freshPassesLeft = 3u;
    reg.freshCursor = 0u;
    reg.steadyCursor = 0u;
    reg.blas = newBlas;
    reg.blasBuf = newBlasBuf;
    reg.blasMem = newBlasMem;
    reg.blasPoolOffsetUnits = newBlasPoolOff;
    reg.blasPoolCountUnits = newBlasPoolCount;
    reg.blasAddr = newBlasAddr;
    reg.blasBytes = blasAllocBytes;
    reg.compacted = false;
    reg.blasGen = ++g_farBlasGenCounter;
    reg.dirty = false;
    reg.lastUsedFrame = g_farFrame;
    reg.gpuColMask = reg.presentColMask;
    g_totalBlasBytes += blasAllocBytes;
    g_tlasTopologyDirty = true;
    ++builtCount;
  }

  if (anyBufferCopied || builtCount > 0u) {
    VkMemoryBarrier bar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT |
                        VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                        VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
    vkCmdPipelineBarrier(
        cmd,
        VK_PIPELINE_STAGE_TRANSFER_BIT |
            VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
            VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
        0u, 1u, &bar, 0u, nullptr, 0u, nullptr);
  }
}

static MacroRegion *findReadyRegion(int32_t lod, int32_t rx, int32_t rz) {
  auto it = g_farRegions.find({lod, rx, rz});
  if (it == g_farRegions.end() || it->second.blas == VK_NULL_HANDLE ||
      it->second.blasAddr == 0u || it->second.brickCount == 0u) {
    return nullptr;
  }
  return &it->second;
}

static std::array<uint32_t, kFarLevels> g_lastLodInstCounts{};

static bool isRegionComplete(const MacroRegion *reg) {
  if (reg == nullptr || reg->blas == VK_NULL_HANDLE || reg->blasAddr == 0u ||
      reg->brickCount == 0u) {
    return false;
  }
  const uint32_t fullMask =
      (1u << (kColsPerRegSide[reg->key.lod] * kColsPerRegSide[reg->key.lod])) -
      1u;
  return (reg->gpuColMask & fullMask) == fullMask;
}

static void emitTlasRegion(MacroRegion *reg, int32_t anchorX, int32_t anchorZ,
                           std::vector<VkAccelerationStructureInstanceKHR> &out) {
  if (reg == nullptr || out.size() >= kMaxTlasInstances) {
    return;
  }
  reg->lastUsedFrame = g_farFrame;
  VkAccelerationStructureInstanceKHR inst{};
  inst.transform.matrix[0][0] = 1.0f;
  inst.transform.matrix[1][1] = 1.0f;
  inst.transform.matrix[2][2] = 1.0f;
  inst.transform.matrix[0][3] =
      static_cast<float>(reg->originWorldX - anchorX);
  inst.transform.matrix[1][3] = 0.0f;
  inst.transform.matrix[2][3] =
      static_cast<float>(reg->originWorldZ - anchorZ);
  inst.instanceCustomIndex = reg->regionSlot & 0xFFFFFFu;
  inst.mask = 0xFFu;
  inst.instanceShaderBindingTableRecordOffset = 0u;
  inst.flags = VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;
  inst.accelerationStructureReference = reg->blasAddr;
  out.push_back(inst);
  g_activeTlasRegionKeys.push_back(reg->key);
  if (reg->key.lod >= 0 && reg->key.lod < kFarLevels) {
    ++g_lastLodInstCounts[static_cast<size_t>(reg->key.lod)];
  }
}

static void rebuildDisjointTlasList(double camX, double camZ,
                                    float outerRadiusBlocks,
                                    float vanillaBlocks, int32_t quality) {
  std::vector<RegionKey> prevActiveKeys;
  if constexpr (kFAR_RT_CPU_BUDGET_OPT) {
    prevActiveKeys.swap(g_activeTlasRegionKeys);
  } else {
    g_activeTlasRegionKeys.clear();
    g_farNightLightsDirty = true;
  }
  g_cachedTlasInstances.clear();
  g_lastLodInstCounts.fill(0u);

  constexpr double kDhUnitBlocks[5] = {64.0, 128.0, 192.0, 256.0, 320.0};
  constexpr double kDhQuadBase[5] = {2.0, 2.0, 2.0, 2.2, 2.2};
  const int32_t q = std::clamp(quality, 0, 4);
  const double effUnit =
      std::max(kDhUnitBlocks[q], static_cast<double>(vanillaBlocks) + 32.0);
  const double base = kDhQuadBase[q];
  // 控制 L0(1m) 在原版视距外约 192m 黄金精锐环带、L1(2m) 至 +512m，避免 >350m 堆叠数百个亚像素 L0 实例拖慢全引擎 BVH
  const double r0 = std::min(effUnit * base, static_cast<double>(vanillaBlocks) + 192.0);
  const double r1 = std::min(r0 * base, static_cast<double>(vanillaBlocks) + 512.0);
  const double r2 = std::max(r1 * base, static_cast<double>(vanillaBlocks) + 1280.0);
  const double r3 = std::max(r2 * base, static_cast<double>(vanillaBlocks) + 2560.0);
  const double maxDist = static_cast<double>(outerRadiusBlocks) + 512.0;

  const int32_t anchorX = floorDivInt(static_cast<int32_t>(std::floor(camX)), 128) * 128;
  const int32_t anchorZ = floorDivInt(static_cast<int32_t>(std::floor(camZ)), 128) * 128;
  g_cachedTlasAnchorX = anchorX;
  g_cachedTlasAnchorZ = anchorZ;

  auto cellDist = [&](int32_t ox, int32_t oz, int32_t size) -> double {
    const double cx = static_cast<double>(ox) + 0.5 * static_cast<double>(size);
    const double cz = static_cast<double>(oz) + 0.5 * static_cast<double>(size);
    return std::hypot(cx - camX, cz - camZ);
  };

  // No distance-only coverage shortcut. Keep a coarser fallback until
  // all four columns have actually reached the GPU, including below camera.
  auto isL0CellFull = [&](int32_t x, int32_t z) -> bool {
    return isRegionComplete(findReadyRegion(0, x, z));
  };

  auto hasAnyL0In128 = [&](int32_t rx128, int32_t rz128) -> bool {
    for (int32_t dz = 0; dz < 2; ++dz) {
      for (int32_t dx = 0; dx < 2; ++dx) {
        if (findReadyRegion(0, rx128 * 2 + dx, rz128 * 2 + dz) != nullptr) {
          return true;
        }
      }
    }
    return false;
  };

  auto is128Full = [&](int32_t rx128, int32_t rz128) -> bool {
    if (isRegionComplete(findReadyRegion(1, rx128, rz128))) {
      return true;
    }
    for (int32_t dz = 0; dz < 2; ++dz) {
      for (int32_t dx = 0; dx < 2; ++dx) {
        if (!isL0CellFull(rx128 * 2 + dx, rz128 * 2 + dz)) {
          return false;
        }
      }
    }
    return true;
  };

  auto hasAnyIn128 = [&](int32_t rx128, int32_t rz128) -> bool {
    return findReadyRegion(1, rx128, rz128) != nullptr ||
           hasAnyL0In128(rx128, rz128);
  };

  auto is256Full = [&](int32_t rx256, int32_t rz256) -> bool {
    if (isRegionComplete(findReadyRegion(2, rx256, rz256))) {
      return true;
    }
    for (int32_t dz = 0; dz < 2; ++dz) {
      for (int32_t dx = 0; dx < 2; ++dx) {
        if (!is128Full(rx256 * 2 + dx, rz256 * 2 + dz)) {
          return false;
        }
      }
    }
    return true;
  };

  auto hasAnyIn256 = [&](int32_t rx256, int32_t rz256) -> bool {
    if (findReadyRegion(2, rx256, rz256) != nullptr) {
      return true;
    }
    for (int32_t dz = 0; dz < 2; ++dz) {
      for (int32_t dx = 0; dx < 2; ++dx) {
        if (hasAnyIn128(rx256 * 2 + dx, rz256 * 2 + dz)) {
          return true;
        }
      }
    }
    return false;
  };

  auto emit128Cell = [&](int32_t rx128, int32_t rz128) {
    const double d128 = cellDist(rx128 * 128, rz128 * 128, 128);
    MacroRegion *l1 = findReadyRegion(1, rx128, rz128);
    const bool wantL0 = (d128 <= r0 + 64.0);
    bool allL0Full = false;
    if (wantL0) {
      allL0Full = true;
      for (int32_t dz = 0; dz < 2 && allL0Full; ++dz) {
        for (int32_t dx = 0; dx < 2 && allL0Full; ++dx) {
          if (!isL0CellFull(rx128 * 2 + dx, rz128 * 2 + dz)) {
            allL0Full = false;
          }
        }
      }
    }
    if ((wantL0 && allL0Full) || (l1 == nullptr && hasAnyL0In128(rx128, rz128))) {
      for (int32_t dz = 0; dz < 2; ++dz) {
        for (int32_t dx = 0; dx < 2; ++dx) {
          MacroRegion *l0 = findReadyRegion(0, rx128 * 2 + dx, rz128 * 2 + dz);
          if (l0 != nullptr) {
            emitTlasRegion(l0, anchorX, anchorZ, g_cachedTlasInstances);
          }
        }
      }
    } else if (l1 != nullptr) {
      emitTlasRegion(l1, anchorX, anchorZ, g_cachedTlasInstances);
    }
  };

  auto visit512 = [&](int32_t rx5, int32_t rz5) {
    const double d5 = cellDist(rx5 * 512, rz5 * 512, 512);
    if (d5 > maxDist + 362.0) {
      return;
    }

    MacroRegion *l3 = findReadyRegion(3, rx5, rz5);
    MacroRegion *l4 = findReadyRegion(4, rx5, rz5);
    // L3 未全满时若有 L4 则暂用 L4 防半缺，除非 L4 为空
    MacroRegion *coarse512 =
        (d5 <= r3 + 256.0 && (isRegionComplete(l3) || l4 == nullptr) &&
         l3 != nullptr)
            ? l3
            : (l4 != nullptr ? l4 : l3);

    const bool wantSub512 = (d5 <= r2 + 362.0);
    bool all256Full = false;
    bool any256 = false;
    if (wantSub512 || coarse512 == nullptr) {
      all256Full = true;
      for (int32_t c2z = 0; c2z < 2; ++c2z) {
        for (int32_t c2x = 0; c2x < 2; ++c2x) {
          const int32_t rx2 = rx5 * 2 + c2x;
          const int32_t rz2 = rz5 * 2 + c2z;
          if (!is256Full(rx2, rz2)) {
            all256Full = false;
          }
          if (hasAnyIn256(rx2, rz2)) {
            any256 = true;
          }
        }
      }
    }

    // 若无粗级兜底（如玩家周边 512m 圈），只要存在任意子级就必须下钻，绝不整格留空
    const bool descend512 =
        (wantSub512 && all256Full) || (coarse512 == nullptr && any256);
    if (!descend512) {
      if (coarse512 != nullptr) {
        emitTlasRegion(coarse512, anchorX, anchorZ, g_cachedTlasInstances);
      }
      return;
    }

    for (int32_t c2z = 0; c2z < 2; ++c2z) {
      for (int32_t c2x = 0; c2x < 2; ++c2x) {
        const int32_t rx2 = rx5 * 2 + c2x;
        const int32_t rz2 = rz5 * 2 + c2z;
        const double d2 = cellDist(rx2 * 256, rz2 * 256, 256);
        MacroRegion *l2 = findReadyRegion(2, rx2, rz2);
        const bool wantSub256 = (d2 <= r1 + 181.0);
        bool all128Full = false;
        bool any128 = false;
        if (wantSub256 || l2 == nullptr) {
          all128Full = true;
          for (int32_t c1z = 0; c1z < 2; ++c1z) {
            for (int32_t c1x = 0; c1x < 2; ++c1x) {
              const int32_t rx1 = rx2 * 2 + c1x;
              const int32_t rz1 = rz2 * 2 + c1z;
              if (!is128Full(rx1, rz1)) {
                all128Full = false;
              }
              if (hasAnyIn128(rx1, rz1)) {
                any128 = true;
              }
            }
          }
        }

        const bool descend256 =
            (wantSub256 && all128Full) || (l2 == nullptr && any128);
        if (descend256) {
          for (int32_t c1z = 0; c1z < 2; ++c1z) {
            for (int32_t c1x = 0; c1x < 2; ++c1x) {
              emit128Cell(rx2 * 2 + c1x, rz2 * 2 + c1z);
            }
          }
        } else if (l2 != nullptr) {
          emitTlasRegion(l2, anchorX, anchorZ, g_cachedTlasInstances);
        }
      }
    }
  };

  // L5/L6 each cover four children. Emit one parent or its children,
  // never both. Keep a ready parent over incomplete children at a split.
  const int root = outerRadiusBlocks > 8192.f ? 6 : outerRadiusBlocks > 4096.f ? 5 : 4;
  const int size = kMacroBlocks[root];
  const int rootX = floorDivInt(static_cast<int>(std::floor(camX)), size);
  const int rootZ = floorDivInt(static_cast<int>(std::floor(camZ)), size);
  const int radius = static_cast<int>(std::ceil(maxDist / size));
  auto visit = [&](auto &&self, int level, int x, int z) -> void {
    if (level == 4) {
      visit512(x, z);
      return;
    }
    const int span = kMacroBlocks[level];
    const double d = cellDist(x * span, z * span, span);
    if (d > maxDist + span * 0.708) return;
    const double split = level == 6 ? 9216.0 : 4864.0;
    if (d > split - span * 0.5) {
      MacroRegion *parent = findReadyRegion(level, x, z);
      bool useParent = d > split;
      if (parent && !useParent) {
        for (int i = 0; i < 4; ++i) {
          if (!findReadyRegion(level - 1, 2*x + (i & 1), 2*z + (i >> 1))) {
            useParent = true;
            break;
          }
        }
      }
      if (parent && useParent) {
        emitTlasRegion(parent, anchorX, anchorZ, g_cachedTlasInstances);
        return;
      }
      // Outside the child prefetch band no finer work is scheduled.
      if (d > split + span) return;
    }
    for (int i = 0; i < 4; ++i)
      self(self, level - 1, 2*x + (i & 1), 2*z + (i >> 1));
  };
  for (int z = rootZ - radius; z <= rootZ + radius; ++z)
    for (int x = rootX - radius; x <= rootX + radius; ++x)
      visit(visit, root, x, z);
  if constexpr (kFAR_RT_CPU_BUDGET_OPT) {
    if (prevActiveKeys != g_activeTlasRegionKeys) {
      g_farNightLightsDirty = true;
    }
  }
}

static void syncNearChunkMaskBits(uint32_t ringIdx, const uint8_t *legacy,
                                  int32_t cx, int32_t cz) {
  auto *dst = static_cast<uint32_t *>(g_nearMaskMapped[ringIdx]);
  if (!dst) return;
  // Same host-coherent frame slot as the mask. Read only on slot reuse.
  auto *counts = dst + 512 + kSectionWords;
  if (g_maskEpoch[ringIdx] == g_farRenderedEpoch) {
    g_handoff.hits += counts[0];
    g_handoff.rescued += counts[1];
    g_handoff.traces += counts[2];
    g_handoff.misses += counts[3];
    g_handoff.maxHit = std::max(g_handoff.maxHit, counts[4]);
    g_handoff.outer += counts[5];
  }
  g_maskEpoch[ringIdx] = g_farRenderedEpoch;
  std::memset(counts, 0, 6 * sizeof(uint32_t));
  std::memset(dst, 0, 512 * sizeof(uint32_t));
  if (legacy) for (unsigned i=0; i<16384; ++i)
    if (legacy[i]) dst[i >> 5] |= 1u << (i & 31);
  // Only touch words that contained sections on this ring slot.
  static std::vector<uint32_t> touched[kFarRingCount];
  auto &changed = touched[ringIdx];
  auto *mask = dst + 512;
  static std::array<uint32_t, kSectionWords> cpuBits{};
  for (auto i : changed) mask[i] = 0;
  changed.clear();
  g_handoff.sections = 0;
  if (!legacy) return;
  std::lock_guard<std::mutex> guard(g_tlasPrimaryChunksMutex);
  for (uint64_t sk : g_primaryLodSections) {
    int x = sectionKeyColumnX(sk), z = sectionKeyColumnZ(sk);
    int y = static_cast<int16_t>(sk >> 44);
    if (std::abs(x-cx)>63 || std::abs(z-cz)>63 || y < -128 || y > 127) continue;
    uint32_t col = ((z & 127) << 7) | (x & 127);
    uint32_t i = col*8 + ((y+128)>>5), bit = 1u << ((y+128)&31);
    if (!cpuBits[i]) changed.push_back(i);
    if (!(cpuBits[i] & bit)) ++g_handoff.sections;
    cpuBits[i] |= bit;
  }
  for (auto i : changed) {
    mask[i] = cpuBits[i];
    cpuBits[i] = 0;
  }
}

static void updateTraceDescriptorSetIfNeeded(
    uint32_t ringIdx, VkImageView lodColorView, VkImageView lodNormalMatView,
    VkImageView lodDepthView, VkAccelerationStructureKHR nearTlasHandle,
    VkImageView atlasView, VkSampler atlasSampler, VkBuffer k1LandingBuf,
    VkImageView sceneDepthView) {
  if (g_farBoundCol[ringIdx] == lodColorView &&
      g_farBoundNorm[ringIdx] == lodNormalMatView &&
      g_farBoundDepth[ringIdx] == lodDepthView &&
      g_farBoundShad[ringIdx] == g_farRtShadowView &&
      g_farBoundHitInfo[ringIdx] == g_farHitInfoView &&
      g_farBoundCam[ringIdx] == g_cameraUboBuffer &&
      g_farBoundNearTlas[ringIdx] == nearTlasHandle &&
      g_farBoundAtlas[ringIdx] == atlasView &&
      g_farBoundAtlasGeneration[ringIdx] == g_voxyAtlasGeneration &&
      g_farBoundK1Landing[ringIdx] == k1LandingBuf &&
      g_farFogGeneration[ringIdx] == g_lodFogShadowGeneration &&
      g_farBoundSceneDepth[ringIdx] == sceneDepthView) {
    return;
  }

  VkDescriptorSet ds = g_farDescSets[ringIdx];
  VkDescriptorBufferInfo camInfo{g_cameraUboBuffer, 0u, sizeof(CameraUBO)};
  VkWriteDescriptorSetAccelerationStructureKHR farAsWrite{
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
  farAsWrite.accelerationStructureCount = 1u;
  farAsWrite.pAccelerationStructures = &g_farSingleTlas;

  VkWriteDescriptorSetAccelerationStructureKHR nearAsWrite{
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
  nearAsWrite.accelerationStructureCount = 1u;
  nearAsWrite.pAccelerationStructures = &nearTlasHandle;

  VkDescriptorBufferInfo ssboInfos[5] = {
      {g_regionMetaBuf, 0u, VK_WHOLE_SIZE},
      {g_brickMetaBuf, 0u, VK_WHOLE_SIZE},
      {g_brickMaskBuf, 0u, VK_WHOLE_SIZE},
      {g_voxelMatBuf, 0u, VK_WHOLE_SIZE},
      {g_nearMaskBuf[ringIdx], 0u, kNearChunkMaskBytes}};
  VkDescriptorImageInfo imgInfos[4] = {
      {VK_NULL_HANDLE, lodColorView, VK_IMAGE_LAYOUT_GENERAL},
      {VK_NULL_HANDLE, lodNormalMatView, VK_IMAGE_LAYOUT_GENERAL},
      {VK_NULL_HANDLE, lodDepthView, VK_IMAGE_LAYOUT_GENERAL},
      {VK_NULL_HANDLE, g_farRtShadowView, VK_IMAGE_LAYOUT_GENERAL}};
  VkDescriptorImageInfo atlasInfo{atlasSampler, atlasView,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkDescriptorImageInfo hitInfoImg{VK_NULL_HANDLE, g_farHitInfoView,
                                   VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorBufferInfo preFilterInfo{g_brickPreFilterBuf, 0u, VK_WHOLE_SIZE};
  VkDescriptorBufferInfo k1LandingInfo{k1LandingBuf, 0u, VK_WHOLE_SIZE};
  VkDescriptorImageInfo sceneDepthImg{VK_NULL_HANDLE, sceneDepthView,
                                      VK_IMAGE_LAYOUT_GENERAL};

  std::array<VkWriteDescriptorSet, 18> writes{};
  VkDescriptorBufferInfo fogMap{g_lodFogShadowBuffer ? g_lodFogShadowBuffer : g_brickPreFilterBuf,
                                0, VK_WHOLE_SIZE};
  writes[17] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 17u, 0u, 1u,
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &fogMap, nullptr};
  g_farFogGeneration[ringIdx] = g_lodFogShadowGeneration;
  writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               nullptr, ds, 0u, 0u, 1u,
               VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &camInfo, nullptr};
  writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               &farAsWrite, ds, 1u, 0u, 1u,
               VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, nullptr, nullptr,
               nullptr};
  for (uint32_t i = 0u; i < 5u; ++i) {
    writes[2u + i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                      nullptr, ds, 2u + i, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ssboInfos[i],
                      nullptr};
  }
  for (uint32_t i = 0u; i < 4u; ++i) {
    writes[7u + i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                      nullptr, ds, 7u + i, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &imgInfos[i], nullptr,
                      nullptr};
  }
  writes[11] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                &nearAsWrite, ds, 11u, 0u, 1u,
                VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, nullptr, nullptr,
                nullptr};
  writes[12] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr, ds, 12u, 0u, 1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &atlasInfo, nullptr,
                nullptr};
  writes[13] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr, ds, 13u, 0u, 1u,
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &hitInfoImg, nullptr,
                nullptr};
  writes[14] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr, ds, 14u, 0u, 1u,
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &preFilterInfo,
                nullptr};
  writes[15] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr, ds, 15u, 0u, 1u,
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &k1LandingInfo,
                nullptr};
  writes[16] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr, ds, 16u, 0u, 1u,
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &sceneDepthImg, nullptr,
                nullptr};
  vkUpdateDescriptorSets(g_device, static_cast<uint32_t>(writes.size()),
                         writes.data(), 0u, nullptr);

  g_farBoundCol[ringIdx] = lodColorView;
  g_farBoundNorm[ringIdx] = lodNormalMatView;
  g_farBoundDepth[ringIdx] = lodDepthView;
  g_farBoundShad[ringIdx] = g_farRtShadowView;
  g_farBoundHitInfo[ringIdx] = g_farHitInfoView;
  g_farBoundCam[ringIdx] = g_cameraUboBuffer;
  g_farBoundNearTlas[ringIdx] = nearTlasHandle;
  g_farBoundAtlas[ringIdx] = atlasView;
  g_farBoundAtlasGeneration[ringIdx] = g_voxyAtlasGeneration;
  g_farBoundK1Landing[ringIdx] = k1LandingBuf;
  g_farBoundSceneDepth[ringIdx] = sceneDepthView;
}

static void recordSingleTlasBuild(VkCommandBuffer cmd, uint32_t ringIdx,
                                  uint32_t instCount) {
  if (instCount > 0u) {
    std::memcpy(g_tlasInstMapped[ringIdx], g_cachedTlasInstances.data(),
                instCount * sizeof(VkAccelerationStructureInstanceKHR));
  }

  VkAccelerationStructureGeometryKHR tlasGeom{
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
  tlasGeom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
  tlasGeom.geometry.instances.sType =
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
  tlasGeom.geometry.instances.arrayOfPointers = VK_FALSE;
  tlasGeom.geometry.instances.data.deviceAddress = g_tlasInstAddr[ringIdx];

  VkAccelerationStructureBuildGeometryInfoKHR tlasBuild{
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
  tlasBuild.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
  tlasBuild.flags =
      VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
  tlasBuild.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
  tlasBuild.dstAccelerationStructure = g_farSingleTlas;
  tlasBuild.geometryCount = 1u;
  tlasBuild.pGeometries = &tlasGeom;
  tlasBuild.scratchData.deviceAddress =
      alignUpSize(g_sharedScratchAddr, g_scratchAlignment);

  VkAccelerationStructureBuildRangeInfoKHR tlasRange{};
  tlasRange.primitiveCount = instCount;
  const VkAccelerationStructureBuildRangeInfoKHR *pRange = &tlasRange;

  // 同队列原地重建：先等上一帧 RT/Compute 读完及本帧 BLAS 写完
  VkMemoryBarrier preTlasBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  preTlasBar.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                             VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
  preTlasBar.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                             VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
  vkCmdPipelineBarrier(
      cmd,
      VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
          VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
      VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0u, 1u,
      &preTlasBar, 0u, nullptr, 0u, nullptr);

  getCmdBuildAccelerationStructures()(cmd, 1u, &tlasBuild, &pRange);

  VkMemoryBarrier postTlasBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  postTlasBar.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
  postTlasBar.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                              VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                       0u, 1u, &postTlasBar, 0u, nullptr, 0u, nullptr);

  g_farSingleTlasBuiltOnce = true;
}

static void updateParamsUboInline(VkCommandBuffer cmd,
                                  const FarLodParamsUBO &ubo) {
  VkMemoryBarrier preBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  preBar.srcAccessMask = VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
  preBar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u, &preBar, 0u,
                       nullptr, 0u, nullptr);

  vkCmdUpdateBuffer(cmd, g_farParamsUboBuf, 0u, sizeof(FarLodParamsUBO), &ubo);

  VkMemoryBarrier postBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  postBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  postBar.dstAccessMask = VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       0u, 1u, &postBar, 0u, nullptr, 0u, nullptr);
}

} // namespace

// ============================================================================
// 公共接口实现（供 NativeLod.cpp / Vli.cpp / Cleanup.cpp 调用）
// ============================================================================

// One sampled frame per 120 calls. Fence the previous frame on the same
// graphics queue, even when an early return skipped the normal frame tail.
namespace {
struct CloudLodAudit {
  VkBuffer buf{};
  VkDeviceMemory mem{};
  VkEvent ready{};
  void *map{};
  bool armed=false, pending=false;
  uint32_t tick=0;
} cloudAudit;
void freeCloudAudit() {
  auto &a = cloudAudit;
  if (a.ready) vkDestroyEvent(g_device, a.ready, nullptr);
  if (a.map) vkUnmapMemory(g_device, a.mem);
  destroyFarBuffer(a.buf,a.mem);
  a = {};
}
}
VkDeviceAddress cloudLodAuditFrame(VkCommandBuffer cmd) {
  auto &a = cloudAudit;
  if (a.armed) {
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_HOST_BIT,
                         0,1,&barrier,0,nullptr,0,nullptr);
    vkCmdSetEvent(cmd,a.ready,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    a.armed=false;
    a.pending=true;
    return 0;
  }
  if (a.pending) {
    if (vkGetEventStatus(g_device,a.ready)!=VK_EVENT_SET) return 0;
    const auto *v=static_cast<const uint32_t *>(a.map);
    if (v[0] || v[4] || v[8] || v[10] || v[12] || v[14]) {
      auto n=[&](int i){return std::to_string(v[i]);};
      RTLog("[LOD-CLOUD] lodSamples="+n(0)+" blockedTaps="+n(1)+" frontTaps="+n(2)+
            " behindOnly="+n(3)+" skySamples="+n(4)+" gap1="+n(5)+" gap4="+n(6)+" gap12="+n(7)+
            " resolveBlocked="+n(16)+" historyRejected="+n(17)+" missingDepth="+n(18));
      std::string line="[LOD-ATM] metres";
      for (int i=0;i<4;++i) {
        uint32_t count=v[8+i*2];
        line+=" band"+std::to_string(i)+"="+std::to_string(count)+"/"+
              (count ? std::to_string(double(v[9+i*2])/(4096.0*count)) : "NA");
      }
      RTLog(line);
    }
    vkResetEvent(g_device,a.ready);
    a.pending=false;
  }
  if (!g_farInitialized || (++a.tick % 120)!=1) return 0;
  if (!a.map) {
    VkEventCreateInfo ci{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    if (!createFarBuffer(128,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         false,a.buf,a.mem) ||
        vkCreateEvent(g_device,&ci,nullptr,&a.ready)!=VK_SUCCESS ||
        vkMapMemory(g_device,a.mem,0,128,0,&a.map)!=VK_SUCCESS) {
      freeCloudAudit();
      return 0;
    }
  }
  std::memset(a.map,0,128);
  a.armed=true;
  return getBufferDeviceAddress(g_device,a.buf);
}

void updateFarVoxelRtMainRtDescriptors() {
  if (g_device == VK_NULL_HANDLE || g_rayTracingDescriptorSet == VK_NULL_HANDLE ||
      g_rayTracingDescriptorPool == VK_NULL_HANDLE) {
    return;
  }

  const bool useReal = g_farInitialized && g_farSingleTlas != VK_NULL_HANDLE &&
                       g_regionMetaBuf != VK_NULL_HANDLE &&
                       g_farParamsUboBuf != VK_NULL_HANDLE;
  if (g_farBoundMainRtPool == g_rayTracingDescriptorPool &&
      g_farBoundMainRtReal == useReal) {
    return;
  }

  // 未初始化前提供零填充兜底 UBO（activeFlag=0）+ 有效句柄，避免任何模式下未绑定描述符
  if (!useReal && g_farFallbackZeroUboBuf == VK_NULL_HANDLE) {
    if (createFarBuffer(sizeof(FarLodParamsUBO),
                        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                        true, g_farFallbackZeroUboBuf,
                        g_farFallbackZeroUboMem)) {
      void *mapped = nullptr;
      if (vkMapMemory(g_device, g_farFallbackZeroUboMem, 0u,
                      sizeof(FarLodParamsUBO), 0u, &mapped) == VK_SUCCESS) {
        std::memset(mapped, 0, sizeof(FarLodParamsUBO));
        vkUnmapMemory(g_device, g_farFallbackZeroUboMem);
      }
    }
  }

  VkAccelerationStructureKHR boundAs = useReal ? g_farSingleTlas : g_tlas;
  VkBuffer regBuf = useReal ? g_regionMetaBuf : g_farFallbackZeroUboBuf;
  VkBuffer brkBuf = useReal ? g_brickMetaBuf : g_farFallbackZeroUboBuf;
  VkBuffer mskBuf = useReal ? g_brickMaskBuf : g_farFallbackZeroUboBuf;
  VkBuffer matBuf = useReal ? g_voxelMatBuf : g_farFallbackZeroUboBuf;
  VkBuffer uboBuf = useReal ? g_farParamsUboBuf : g_farFallbackZeroUboBuf;

  if (boundAs == VK_NULL_HANDLE || regBuf == VK_NULL_HANDLE ||
      uboBuf == VK_NULL_HANDLE) {
    return;
  }

  if (g_farBoundMainRtPool == g_rayTracingDescriptorPool) {
    FGDeviceWaitIdle(g_device);
  }

  VkWriteDescriptorSetAccelerationStructureKHR asWrite{
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
  asWrite.accelerationStructureCount = 1u;
  asWrite.pAccelerationStructures = &boundAs;

  VkDescriptorBufferInfo ssboInfos[4] = {
      {regBuf, 0u, VK_WHOLE_SIZE},
      {brkBuf, 0u, VK_WHOLE_SIZE},
      {mskBuf, 0u, VK_WHOLE_SIZE},
      {matBuf, 0u, VK_WHOLE_SIZE}};
  VkDescriptorBufferInfo uboInfo{uboBuf, 0u, sizeof(FarLodParamsUBO)};

  const uint32_t ringCount =
      g_rtDescriptorRingReady ? RT_DESCRIPTOR_RING_SIZE : 1u;
  for (uint32_t r = 0u; r < ringCount; ++r) {
    VkDescriptorSet dstSet = g_rtDescriptorRingReady
                                 ? g_rtDescriptorRingSets[r]
                                 : g_rayTracingDescriptorSet;
    if (dstSet == VK_NULL_HANDLE) {
      continue;
    }
    std::array<VkWriteDescriptorSet, 6> writes{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 &asWrite, dstSet, 112u, 0u, 1u,
                 VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, nullptr,
                 nullptr, nullptr};
    for (uint32_t i = 0u; i < 4u; ++i) {
      writes[1u + i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                        nullptr, dstSet, 113u + i, 0u, 1u,
                        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr,
                        &ssboInfos[i], nullptr};
    }
    writes[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 nullptr, dstSet, 117u, 0u, 1u,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &uboInfo,
                 nullptr};
    vkUpdateDescriptorSets(g_device, static_cast<uint32_t>(writes.size()),
                           writes.data(), 0u, nullptr);
  }

  for (uint32_t b = 112u; b <= 117u; ++b) {
    g_rtDescriptorWrittenBindingCount[b] = 1u;
  }
  g_farBoundMainRtPool = g_rayTracingDescriptorPool;
  g_farBoundMainRtReal = useReal;
}

bool farVoxelRtRenderedThisFrame() { return g_farRenderedThisFrame; }

void resetFarVoxelRtFrameFlag() {
  g_farRenderedThisFrame = false;
  g_deferredFarTrace.pending = false;
}

bool getFarVoxelRtShadowSamplerView(VkSampler &outSampler,
                                    VkImageView &outView) {
  if (!g_farRenderedThisFrame || g_farRtShadowView == VK_NULL_HANDLE ||
      g_farRtShadowSampler == VK_NULL_HANDLE) {
    outSampler = VK_NULL_HANDLE;
    outView = VK_NULL_HANDLE;
    return false;
  }
  outSampler = g_farRtShadowSampler;
  outView = g_farRtShadowView;
  return true;
}

int32_t getFarVoxelRtPendingCount() {
  return g_farPendingCount.load(std::memory_order_relaxed);
}

void drainFarVoxelRtEvictedKeys(std::vector<int64_t> &outKeys) {
  std::lock_guard<std::mutex> lk(g_farMutex);
  if (!g_farEvictedColKeys.empty()) {
    outKeys.insert(outKeys.end(), g_farEvictedColKeys.begin(),
                   g_farEvictedColKeys.end());
    g_farEvictedColKeys.clear();
  }
}

void clearFarVoxelRtState() {
  g_farEpoch.fetch_add(1u);
  std::lock_guard<std::mutex> lk(g_farMutex);
  g_farPendingCols.clear();
  g_farPendingCount.store(0, std::memory_order_relaxed);
  g_farEvictedColKeys.clear();
  g_farRenderedThisFrame = false;
  g_activeTlasRegionKeys.clear();
  g_farNightLightsDirty = true;
  clearCityMap();
  g_farNightLightCount = 0u;
  g_lastLightGridBuildFrame = 0u;
  g_brickCacheNearRegionCursor = 0u;
  g_brickCacheFarRegionCursor = 0u;
}

// Nonblocking GPU timing. Read only after the event following the final
// dispatch, so a new command buffer cannot observe stale available queries.
struct NightTimer {
  VkQueryPool pool{};
  VkEvent done{};
  uint64_t mask{};
  double ms{};
  bool tried{}, pending{}, rebuilt{};
  uint32_t frame{}, tasks{};
  void init() {
    tried=true;
    uint32_t n=0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_physicalDevice,&n,nullptr);
    std::vector<VkQueueFamilyProperties> families(n);
    vkGetPhysicalDeviceQueueFamilyProperties(g_physicalDevice,&n,families.data());
    if(g_queueFamily>=n || !families[g_queueFamily].timestampValidBits) return;
    mask=UINT64_MAX>>(64u-families[g_queueFamily].timestampValidBits);
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(g_physicalDevice,&props);
    ms=double(props.limits.timestampPeriod)*1e-6;
    VkQueryPoolCreateInfo ci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    ci.queryType=VK_QUERY_TYPE_TIMESTAMP;
    ci.queryCount=5;
    VkEventCreateInfo ei{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    if(vkCreateQueryPool(g_device,&ci,nullptr,&pool)!=VK_SUCCESS) {pool={}; return;}
    if(vkCreateEvent(g_device,&ei,nullptr,&done)!=VK_SUCCESS) done={};
  }
  void destroy() {
    if(done) vkDestroyEvent(g_device,done,nullptr);
    if(pool) vkDestroyQueryPool(g_device,pool,nullptr);
    *this={};
  }
  void stamp(VkCommandBuffer cmd,uint32_t index) {
    vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,pool,index);
  }
  bool begin(VkCommandBuffer cmd,bool rebuild,uint32_t id) {
    if(!tried) {
      init();
      if(!done) RTLog("[LOD-NIGHT-GPU] timestamps unavailable");
    }
    if(!done) return false;
    if(pending) {
      if(vkGetEventStatus(g_device,done)!=VK_EVENT_SET) return false;
      uint64_t t[5]{};
      if(vkGetQueryPoolResults(g_device,pool,0,5,sizeof(t),t,sizeof(uint64_t),
                               VK_QUERY_RESULT_64_BIT)!=VK_SUCCESS) return false;
      auto dt=[&](unsigned i,unsigned j){return double((t[j]-t[i])&mask)*ms;};
      char line[256];
      std::snprintf(line,sizeof(line),
        "[LOD-NIGHT-GPU] frame=%u rebuild=%u tasks=%u uploadMs=%.5f cacheMs=%.5f shadeMs=%.5f passMs=%.5f",
        frame,unsigned(rebuilt),tasks,rebuilt?dt(0,1):0.,tasks?dt(2,3):0.,dt(3,4),dt(0,4));
      RTLog(line);
      if(vkResetEvent(g_device,done)!=VK_SUCCESS) return false;
      pending=false;
    }
    if(!rebuild && (g_farNightLogCounter%120u)!=0u) return false;
    rebuilt=rebuild;
    frame=id;
    vkCmdResetQueryPool(cmd,pool,0,5);
    stamp(cmd,0);
    return true;
  }
  void finish(VkCommandBuffer cmd,uint32_t count) {
    tasks=count;
    stamp(cmd,4);
    vkCmdSetEvent(cmd,done,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    pending=true;
  }
};
static NightTimer g_nightTimer;

static void destroyFarNightRtResources() {
  if (g_device != VK_NULL_HANDLE) {
    g_nightTimer.destroy();
    if (g_nightAuditEvent) vkDestroyEvent(g_device, g_nightAuditEvent, nullptr);
    g_nightAuditEvent = VK_NULL_HANDLE;
    g_nightAuditPending = false;
    if (g_farLightUploadMapped != nullptr && g_farLightUploadMem != VK_NULL_HANDLE) {
      vkUnmapMemory(g_device, g_farLightUploadMem);
      g_farLightUploadMapped = nullptr;
    }
    if (g_brickTaskMapped != nullptr && g_brickTaskMem != VK_NULL_HANDLE) {
      vkUnmapMemory(g_device, g_brickTaskMem);
      g_brickTaskMapped = nullptr;
    }
    for (uint32_t i = 0u; i < kFarRingCount; ++i) {
      if (g_brickTaskUploadMapped[i] != nullptr &&
          g_brickTaskUploadMem[i] != VK_NULL_HANDLE) {
        vkUnmapMemory(g_device, g_brickTaskUploadMem[i]);
        g_brickTaskUploadMapped[i] = nullptr;
      }
      destroyFarBuffer(g_brickTaskUploadBuf[i], g_brickTaskUploadMem[i]);
    }
    if (g_farBrickCacheUpdatePipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(g_device, g_farBrickCacheUpdatePipeline, nullptr);
      g_farBrickCacheUpdatePipeline = VK_NULL_HANDLE;
    }
    if (g_farNightPipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(g_device, g_farNightPipeline, nullptr);
      g_farNightPipeline = VK_NULL_HANDLE;
    }
    if (g_farNightPipeLayout != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(g_device, g_farNightPipeLayout, nullptr);
      g_farNightPipeLayout = VK_NULL_HANDLE;
    }
    if (g_farNightDescPool != VK_NULL_HANDLE) {
      vkDestroyDescriptorPool(g_device, g_farNightDescPool, nullptr);
      g_farNightDescPool = VK_NULL_HANDLE;
      g_farNightDescSet = VK_NULL_HANDLE;
    }
    if (g_farNightDescLayout != VK_NULL_HANDLE) {
      vkDestroyDescriptorSetLayout(g_device, g_farNightDescLayout, nullptr);
      g_farNightDescLayout = VK_NULL_HANDLE;
    }
    destroyFarBuffer(g_brickTaskBuf, g_brickTaskMem);
    destroyFarBuffer(g_farLightUploadBuf, g_farLightUploadMem);
    destroyFarBuffer(g_farLightGridL1Buf, g_farLightGridL1Mem);
    destroyFarBuffer(g_farLightGridL0Buf, g_farLightGridL0Mem);
    destroyFarBuffer(g_farNightLightBuf, g_farNightLightMem);
  }
  g_farNightBoundRtOut = VK_NULL_HANDLE;
  g_farNightBoundDepth = VK_NULL_HANDLE;
  g_farNightBoundDiffAlb = VK_NULL_HANDLE;
  g_farNightBoundNormRough = VK_NULL_HANDLE;
  g_farNightBoundLodCol = VK_NULL_HANDLE;
  g_farNightBoundLodNorm = VK_NULL_HANDLE;
  g_farNightBoundLodDepth = VK_NULL_HANDLE;
  g_farNightBoundSpecHit = VK_NULL_HANDLE;
  g_farNightBoundHitInfo = VK_NULL_HANDLE;
  g_farNightBoundCam = VK_NULL_HANDLE;
  g_farNightBoundNearTlas = VK_NULL_HANDLE;
  g_farNightBoundAtlas = VK_NULL_HANDLE;
  g_farNightBoundAtlasGeneration = 0u;
  g_farNightBoundAerial = VK_NULL_HANDLE;
  g_farNightInitialized = false;
  g_farNightInitFailed = false;
  g_farNightLightsDirty = true;
  clearCityMap();
  g_farNightLightCount = 0u;
  g_lastLightGridBuildFrame = 0u;
  g_brickCacheNearRegionCursor = 0u;
  g_brickCacheFarRegionCursor = 0u;
  g_activeTlasRegionKeys.clear();
}

void destroyFarVoxelRtResources() {
  if (g_device != VK_NULL_HANDLE) {
    FGDeviceWaitIdle(g_device);
  }
  freeCloudAudit();
  destroyFarNightRtResources();
  auto destroyAS = getDestroyAccelerationStructure();
  for (auto &kv : g_farRegions) {
    retireRegionGpuState(kv.second, false);
  }
  g_farRegions.clear();
  g_pendingCompactions.clear();
  g_compactQueryInUse.fill(false);
  flushRetiredResources(true);
  g_totalBlasBytes = 0u;
  g_pendingRetireBricks = 0u;
  g_pendingRetireVoxels = 0u;
  g_pendingRetireBlasBytes = 0u;
  g_cachedTlasInstances.clear();

  destroyFarShadowTarget();
  if (g_device != VK_NULL_HANDLE) {
    if (g_farRtShadowSampler != VK_NULL_HANDLE) {
      vkDestroySampler(g_device, g_farRtShadowSampler, nullptr);
      g_farRtShadowSampler = VK_NULL_HANDLE;
    }
    if (g_farTracePipeline != VK_NULL_HANDLE) {
      vkDestroyPipeline(g_device, g_farTracePipeline, nullptr);
      g_farTracePipeline = VK_NULL_HANDLE;
    }
    if (g_farPipeLayout != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(g_device, g_farPipeLayout, nullptr);
      g_farPipeLayout = VK_NULL_HANDLE;
    }
    if (g_farDescPool != VK_NULL_HANDLE) {
      vkDestroyDescriptorPool(g_device, g_farDescPool, nullptr);
      g_farDescPool = VK_NULL_HANDLE;
    }
    if (g_farDescLayout != VK_NULL_HANDLE) {
      vkDestroyDescriptorSetLayout(g_device, g_farDescLayout, nullptr);
      g_farDescLayout = VK_NULL_HANDLE;
    }
    if (g_compactQueryPool != VK_NULL_HANDLE) {
      vkDestroyQueryPool(g_device, g_compactQueryPool, nullptr);
      g_compactQueryPool = VK_NULL_HANDLE;
    }
    if (g_farSingleTlas != VK_NULL_HANDLE && destroyAS != nullptr) {
      destroyAS(g_device, g_farSingleTlas, nullptr);
    }
    g_farSingleTlas = VK_NULL_HANDLE;
    destroyFarBuffer(g_farSingleTlasBuf, g_farSingleTlasMem);
    g_farSingleTlasBuiltOnce = false;
    g_farSingleTlasBuiltVer = 0u;

    for (uint32_t i = 0u; i < kFarRingCount; ++i) {
      destroyFarBuffer(g_tlasInstBuf[i], g_tlasInstMem[i]);
      destroyFarBuffer(g_nearMaskBuf[i], g_nearMaskMem[i]);
      destroyFarBuffer(g_aabbStagingBuf[i], g_aabbStagingMem[i]);
      destroyFarBuffer(g_stagingBuf[i], g_stagingMem[i]);
      g_stagingMapped[i] = nullptr;
      g_aabbStagingMapped[i] = nullptr;
      g_nearMaskMapped[i] = nullptr;
      g_tlasInstMapped[i] = nullptr;
      g_farBoundCol[i] = VK_NULL_HANDLE;
      g_farBoundNorm[i] = VK_NULL_HANDLE;
      g_farBoundDepth[i] = VK_NULL_HANDLE;
      g_farBoundShad[i] = VK_NULL_HANDLE;
      g_farBoundHitInfo[i] = VK_NULL_HANDLE;
      g_farBoundCam[i] = VK_NULL_HANDLE;
      g_farBoundNearTlas[i] = VK_NULL_HANDLE;
      g_farBoundAtlas[i] = VK_NULL_HANDLE;
      g_farBoundAtlasGeneration[i] = 0u;
      g_farBoundK1Landing[i] = VK_NULL_HANDLE;
      g_farBoundSceneDepth[i] = VK_NULL_HANDLE;
    }
  }
  g_deferredFarTrace.pending = false;
  destroyFarBuffer(g_farBlasPoolBuf, g_farBlasPoolMem);
  destroyFarBuffer(g_sharedScratchBuf, g_sharedScratchMem);
  destroyFarBuffer(g_farParamsUboBuf, g_farParamsUboMem);
  destroyFarBuffer(g_farFallbackZeroUboBuf, g_farFallbackZeroUboMem);
  destroyFarBuffer(g_brickRadCacheBuf, g_brickRadCacheMem);
  destroyFarBuffer(g_brickPreFilterBuf, g_brickPreFilterMem);
  destroyFarBuffer(g_voxelMatBuf, g_voxelMatMem);
  destroyFarBuffer(g_brickMaskBuf, g_brickMaskMem);
  destroyFarBuffer(g_brickMetaBuf, g_brickMetaMem);
  destroyFarBuffer(g_regionMetaBuf, g_regionMetaMem);
  g_farBoundMainRtPool = VK_NULL_HANDLE;
  g_farBoundMainRtReal = false;
  g_farInitialized = false;
  g_farInitFailed = false;
  g_farRenderedThisFrame = false;
}

bool recordFarVoxelRtPass(VkCommandBuffer cmd, uint32_t renderWidth,
                          uint32_t renderHeight, double camX, double camY,
                          double camZ, float outerRadiusBlocks,
                          float vanillaBlocks, int32_t quality,
                          const uint8_t *nearChunkMask128x128,
                          int32_t maskCenterCx, int32_t maskCenterCz,
                          bool nearMaskValid, VkImage lodColorImg,
                          VkImageView lodColorView, VkImage lodNormalMatImg,
                          VkImageView lodNormalMatView, VkImage lodDepthImg,
                          VkImageView lodDepthView, VkImageView atlasView,
                          VkImageView atlasFallbackView,
                          VkSampler atlasSampler) {
  g_farRenderedThisFrame = false;
  g_deferredFarTrace.pending = false;
  if (!kORION_LOD_BRICK_RT_PHASE1 || cmd == VK_NULL_HANDLE ||
      renderWidth == 0u || renderHeight == 0u ||
      g_cameraUboBuffer == VK_NULL_HANDLE || lodColorImg == VK_NULL_HANDLE ||
      lodColorView == VK_NULL_HANDLE || lodNormalMatImg == VK_NULL_HANDLE ||
      lodNormalMatView == VK_NULL_HANDLE || lodDepthImg == VK_NULL_HANDLE ||
      lodDepthView == VK_NULL_HANDLE) {
    return false;
  }

  if (!ensureFarVoxelRtResources()) {
    return false;
  }
  updateFarVoxelRtMainRtDescriptors();

  ++g_farFrame;
  const uint32_t ringIdx = static_cast<uint32_t>(g_farFrame % kFarRingCount);

  const uint64_t curEpoch = g_farEpoch.load();
  if (g_farRenderedEpoch != curEpoch) {
    g_handoff = {};
    for (auto &kv : g_farRegions) {
      retireRegionGpuState(kv.second, false);
    }
    g_farRegions.clear();
    g_pendingCompactions.clear();
    g_compactQueryInUse.fill(false);
    g_cachedTlasInstances.clear();
    g_tlasTopologyDirty = true;
    ++g_tlasTopologyVersion;
    g_farRenderedEpoch = curEpoch;
  }

  flushRetiredResources(false);

  {
    std::unordered_map<ColKey, CpuColumnBricks, ColKeyHash> localBatch;
    {
      if constexpr (kFAR_RT_CPU_BUDGET_OPT) {
        std::unique_lock<std::mutex> lk(g_farMutex, std::try_to_lock);
        if (lk.owns_lock() && !g_farPendingCols.empty()) {
          localBatch.swap(g_farPendingCols);
          g_farPendingCount.store(0, std::memory_order_relaxed);
        }
      } else {
        std::lock_guard<std::mutex> lk(g_farMutex);
        if (!g_farPendingCols.empty()) {
          localBatch.swap(g_farPendingCols);
          g_farPendingCount.store(0, std::memory_order_relaxed);
        }
      }
    }
    for (auto &kv : localBatch) {
      const int32_t lod = kv.first.lod;
      if (lod < 0 || lod >= kFarLevels) {
        continue;
      }
      const int32_t colsSide = kColsPerRegSide[lod];
      const int32_t regX = floorDivInt(kv.first.colX, colsSide);
      const int32_t regZ = floorDivInt(kv.first.colZ, colsSide);
      const int32_t localCx = floorModInt(kv.first.colX, colsSide);
      const int32_t localCz = floorModInt(kv.first.colZ, colsSide);
      const uint8_t subCol = static_cast<uint8_t>(localCz * colsSide + localCx);

      RegionKey rk{lod, regX, regZ};
      auto &reg = g_farRegions[rk];
      if (reg.columns.empty()) {
        reg.key = rk;
        reg.originWorldX = regX * kMacroBlocks[lod];
        reg.originWorldZ = regZ * kMacroBlocks[lod];
      }
      reg.columns[subCol] = std::move(kv.second);
      reg.presentColMask |= static_cast<uint16_t>(1u << subCol);
      if (!reg.dirty) {
        reg.dirty = true;
        reg.dirtySinceFrame = g_farFrame;
      }
      reg.lastUsedFrame = g_farFrame;
    }
  }

  evictFarthestRegionsIfNeeded(camX, camZ, false);
  processBlasCompactions(cmd);
  processDirtyRegionBuilds(cmd, ringIdx, camX, camZ);

  const int32_t camCellX = floorDivInt(static_cast<int32_t>(std::floor(camX)), 64);
  const int32_t camCellZ = floorDivInt(static_cast<int32_t>(std::floor(camZ)), 64);
  const int32_t anchorX = floorDivInt(static_cast<int32_t>(std::floor(camX)), 128) * 128;
  const int32_t anchorZ = floorDivInt(static_cast<int32_t>(std::floor(camZ)), 128) * 128;
  if (g_tlasTopologyDirty || camCellX != g_lastTlasCamCellX ||
      camCellZ != g_lastTlasCamCellZ || anchorX != g_lastTlasAnchorX ||
      anchorZ != g_lastTlasAnchorZ ||
      std::abs(outerRadiusBlocks - g_lastTlasOuterRadius) > 1.0f ||
      std::abs(vanillaBlocks - g_lastTlasVanillaBlocks) > 1.0f ||
      quality != g_lastTlasQuality) {
    rebuildDisjointTlasList(camX, camZ, outerRadiusBlocks, vanillaBlocks,
                            quality);
    g_tlasTopologyDirty = false;
    g_lastTlasCamCellX = camCellX;
    g_lastTlasCamCellZ = camCellZ;
    g_lastTlasAnchorX = anchorX;
    g_lastTlasAnchorZ = anchorZ;
    g_lastTlasOuterRadius = outerRadiusBlocks;
    g_lastTlasVanillaBlocks = vanillaBlocks;
    g_lastTlasQuality = quality;
    ++g_tlasTopologyVersion;
  }

  const uint32_t grassTop = g_farGrassTopTile.load(std::memory_order_relaxed) & 0xFFFFu;
  const uint32_t grassSide = g_farGrassSideTile.load(std::memory_order_relaxed) & 0xFFFFu;
  const uint32_t grassTilesPacked = grassTop | (grassSide << 16u);
  const bool hasAtlas = (atlasView != VK_NULL_HANDLE);
  const float maxTraceDist = std::max(512.0f, outerRadiusBlocks + 512.0f);

  // 首帧尚未有 BLAS 时：确保单句柄 TLAS 已做过一次 0 实例构建 + activeFlag=0，随后回退既有光栅
  if (g_cachedTlasInstances.empty()) {
    if (!g_farSingleTlasBuiltOnce) {
      recordSingleTlasBuild(cmd, ringIdx, 0u);
    }
    FarLodParamsUBO inactiveUbo{};
    inactiveUbo.activeFlag = 0u;
    inactiveUbo.maxTraceDist = maxTraceDist;
    inactiveUbo.grassTilesPacked = grassTilesPacked;
    inactiveUbo.flags = hasAtlas ? 1u : 0u;
    updateParamsUboInline(cmd, inactiveUbo);
    return false;
  }

  if (!g_farSingleTlasBuiltOnce ||
      g_farSingleTlasBuiltVer != g_tlasTopologyVersion) {
    const uint32_t instCount = static_cast<uint32_t>(
        std::min<size_t>(g_cachedTlasInstances.size(), kMaxTlasInstances));
    recordSingleTlasBuild(cmd, ringIdx, instCount);
    g_farSingleTlasBuiltVer = g_tlasTopologyVersion;
  }

  // 同步主 RT (Phase 2) 参数 UBO（binding 117）
  FarLodParamsUBO activeUbo{};
  activeUbo.tlasAnchorInt[0] = g_cachedTlasAnchorX;
  activeUbo.tlasAnchorInt[1] = 0;
  activeUbo.tlasAnchorInt[2] = g_cachedTlasAnchorZ;
  activeUbo.activeFlag = 1u;
  activeUbo.maxTraceDist = maxTraceDist;
  activeUbo.grassTilesPacked = grassTilesPacked;
  activeUbo.flags = hasAtlas ? 1u : 0u;
  updateParamsUboInline(cmd, activeUbo);

  syncNearChunkMaskBits(ringIdx, nearMaskValid ? nearChunkMask128x128 : nullptr, maskCenterCx, maskCenterCz);
  if (!ensureFarShadowTarget(renderWidth, renderHeight)) {
    return false;
  }

  VkImageView boundAtlasView =
      hasAtlas ? atlasView : atlasFallbackView;
  if (boundAtlasView == VK_NULL_HANDLE || atlasSampler == VK_NULL_HANDLE) {
    return false;
  }
  const bool hasNearTlas = (g_tlas != VK_NULL_HANDLE);
  VkAccelerationStructureKHR boundNearTlas =
      hasNearTlas ? g_tlas : g_farSingleTlas;
  const bool deferAfterK1 =
      kFAR_VOXEL_RT_POST_K1_OPT && k1k2SplitEnabled() &&
      (g_k1LandingBuffer != VK_NULL_HANDLE);
  const bool hasSceneDepthOut =
      deferAfterK1 && (g_dlssDepthView != VK_NULL_HANDLE) &&
      (g_dlssDepthWidth == renderWidth) && (g_dlssDepthHeight == renderHeight);
  VkBuffer boundK1Landing =
      deferAfterK1 ? g_k1LandingBuffer : g_brickPreFilterBuf;
  VkImageView boundSceneDepth =
      hasSceneDepthOut ? g_dlssDepthView : lodDepthView;

  updateTraceDescriptorSetIfNeeded(ringIdx, lodColorView, lodNormalMatView,
                                   lodDepthView, boundNearTlas, boundAtlasView,
                                   atlasSampler, boundK1Landing,
                                   boundSceneDepth);

  VkImageMemoryBarrier preImgs[5]{};
  VkImage targets[5] = {lodColorImg, lodNormalMatImg, lodDepthImg,
                        g_farRtShadowImage, g_farHitInfoImage};
  for (uint32_t i = 0u; i < 5u; ++i) {
    preImgs[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    preImgs[i].srcAccessMask = VK_ACCESS_SHADER_READ_BIT |
                               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                               VK_ACCESS_SHADER_WRITE_BIT;
    preImgs[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    preImgs[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    preImgs[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    preImgs[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preImgs[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preImgs[i].image = targets[i];
    preImgs[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
  }
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                       0u, nullptr, 5u, preImgs);

  bool traceSunShadow = false;
  bool traceFogTerrain = false;
  if (g_cameraUboMapped != nullptr) {
    const CameraUBO *ubo = static_cast<const CameraUBO *>(g_cameraUboMapped);
    const bool isOverworld = std::abs(ubo->weatherParams[2] - 1.0f) < 0.25f;
    const float phase = ubo->historyParamsPadding1;
    const float angle = (phase - std::floor(phase)) * 6.28318530718f;
    const float sdy = solarLatitudeCos() * std::sin(angle);
    traceSunShadow = isOverworld && (sdy > 0.01f);
    traceFogTerrain = isOverworld && !ubo->cameraInWater && g_fogEnabled.load() &&
                      g_fogShapeStrength.load() > 0.01f && g_fogBaseDensity.load() > 0.001f;
  }

  double effCamX = camX;
  double effCamY = camY;
  double effCamZ = camZ;
  if (g_cameraUboMapped != nullptr) {
    const CameraUBO *ubo = static_cast<const CameraUBO *>(g_cameraUboMapped);
    effCamX = static_cast<double>(ubo->viewInverse[12]);
    effCamY = static_cast<double>(ubo->viewInverse[13]);
    effCamZ = static_cast<double>(ubo->viewInverse[14]);
  }
  const int32_t camIntX = static_cast<int32_t>(std::floor(effCamX));
  const int32_t camIntY = static_cast<int32_t>(std::floor(effCamY));
  const int32_t camIntZ = static_cast<int32_t>(std::floor(effCamZ));

  FarVoxelTracePush pc{};
  pc.camOriginInt[0] = camIntX;
  pc.camOriginInt[1] = camIntY;
  pc.camOriginInt[2] = camIntZ;
  pc.width = renderWidth;
  pc.camOriginFrac[0] = static_cast<float>(effCamX - static_cast<double>(camIntX));
  pc.camOriginFrac[1] = static_cast<float>(effCamY - static_cast<double>(camIntY));
  pc.camOriginFrac[2] = static_cast<float>(effCamZ - static_cast<double>(camIntZ));
  pc.height = renderHeight;
  pc.tlasAnchorInt[0] = g_cachedTlasAnchorX;
  pc.tlasAnchorInt[1] = 0;
  pc.tlasAnchorInt[2] = g_cachedTlasAnchorZ;
  pc.flags = (traceSunShadow ? 1u : 0u) | (nearMaskValid ? 2u : 0u) |
             (hasAtlas ? 4u : 0u) | (hasNearTlas ? 8u : 0u) |
             (deferAfterK1 ? 16u : 0u) | (hasSceneDepthOut ? 32u : 0u);
  pc.maskCenterChunk[0] = maskCenterCx;
  pc.maskCenterChunk[1] = maskCenterCz;
  pc.maxTraceDist = maxTraceDist;
  pc.grassTilesPacked = grassTilesPacked;

  // Fog may overlap K1. Generate the light-space map before any deferred camera trace.
  if (g_lodFogShadowBuffer && (traceFogTerrain ||
      (traceSunShadow && (g_fogEnabled.load() || g_godRayEnabled.load())))) {
    auto shadow = pc;
    shadow.flags = (pc.flags & 2u) | 64u;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_farTracePipeline);
    vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,g_farPipeLayout,
                            0u,1u,&g_farDescSets[ringIdx],0u,nullptr);
    if (traceSunShadow) {
      vkCmdPushConstants(cmd,g_farPipeLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(shadow),&shadow);
      vkCmdDispatch(cmd,32,32,1);
    }
    if (traceFogTerrain) {
      shadow.flags = 128u;
      vkCmdPushConstants(cmd,g_farPipeLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(shadow),&shadow);
      // Two world-aligned 160^2 grids at 32 and 64 blocks per cell.
      vkCmdDispatch(cmd,20,20,2);
      VkMemoryBarrier probes{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      probes.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      probes.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0,1,&probes,0,nullptr,0,nullptr);
      shadow.flags = 256u;
      vkCmdPushConstants(cmd,g_farPipeLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(shadow),&shadow);
      vkCmdDispatch(cmd,20,20,2);
    }
    VkBufferMemoryBarrier ready{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    ready.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    ready.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    ready.srcQueueFamilyIndex = ready.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ready.buffer = g_lodFogShadowBuffer;
    ready.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0,0,nullptr,1,&ready,0,nullptr);
    if ((g_farFrame % 300u) == 0u)
      RTLog("[LOD-FOG-SHADOW] terrain=" + std::to_string(traceFogTerrain) + " sun=" + std::to_string(traceSunShadow) + " map=256 pitch=2 reach=" +
            std::to_string(std::min(4096.0f,pc.maxTraceDist)));
  }

  if (deferAfterK1) {
    g_deferredFarTrace.pending = true;
    g_deferredFarTrace.ringIdx = ringIdx;
    g_deferredFarTrace.width = renderWidth;
    g_deferredFarTrace.height = renderHeight;
    g_deferredFarTrace.pc = pc;
    for (uint32_t i = 0u; i < 5u; ++i) {
      g_deferredFarTrace.targets[i] = targets[i];
    }
  } else {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_farTracePipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_farPipeLayout,
                            0u, 1u, &g_farDescSets[ringIdx], 0u, nullptr);
    vkCmdPushConstants(cmd, g_farPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                       sizeof(pc), &pc);
    vkCmdDispatch(cmd, (renderWidth + 7u) / 8u, (renderHeight + 7u) / 8u, 1u);

    VkImageMemoryBarrier postImgs[5]{};
    for (uint32_t i = 0u; i < 5u; ++i) {
      postImgs[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      postImgs[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      postImgs[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      postImgs[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      postImgs[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
      postImgs[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      postImgs[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      postImgs[i].image = targets[i];
      postImgs[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0u, 0u, nullptr, 0u, nullptr, 5u, postImgs);
  }

  g_farRenderedThisFrame = true;
  g_lastNightMaxTraceDist = maxTraceDist;

  if (g_farFrame == 60u || g_farFrame % 600u == 0u) {
    // Snapshot the committed footprints, not CPU tasks. A missing tile
    // can be outside the save or empty space, not necessarily a screen hole.
    constexpr int grid = 1024; // 32-block tiles across a 1024-chunk radius
    static std::vector<uint8_t> covered(grid*grid);
    std::fill(covered.begin(), covered.end(), 0);
    const int tx = floorDivInt(int(std::floor(camX)), 32);
    const int tz = floorDivInt(int(std::floor(camZ)), 32);
    const int radius = std::min(grid/2, int(outerRadiusBlocks/32));
    for (const auto &key : g_activeTlasRegionKeys) {
      auto it = g_farRegions.find(key);
      if (it == g_farRegions.end()) continue;
      const auto &r = it->second;
      const int side = kColsPerRegSide[key.lod], span = 1 << key.lod;
      for (int c=0; c<side*side; ++c) {
        if (!(r.gpuColMask & (1u<<c))) continue;
        int x = r.originWorldX/32 + c%side*span - tx + grid/2;
        int z = r.originWorldZ/32 + c/side*span - tz + grid/2;
        for (int iz=std::max(0,z); iz<std::min(grid,z+span); ++iz)
          for (int ix=std::max(0,x); ix<std::min(grid,x+span); ++ix)
            covered[iz*grid+ix] = 1;
      }
    }
    unsigned n[4]{}, ready[4]{}, gaps=0, nearTiles=0;
    for (int z=-radius; z<radius; ++z) for (int x=-radius; x<radius; ++x) {
      double dx=(tx+x)*32.0+16-camX, dz=(tz+z)*32.0+16-camZ;
      double d2=(dx*dx+dz*dz)/256.0;
      if (d2 > double(outerRadiusBlocks)*outerRadiusBlocks/256.0) continue;
      int band = d2<=128*128 ? 0 : d2<=256*256 ? 1 : d2<=512*512 ? 2 : 3;
      bool ok=covered[(z+grid/2)*grid+x+grid/2]!=0;
      ++n[band]; ready[band]+=ok;
      if (d2<=double(vanillaBlocks+32)*(vanillaBlocks+32)/256.0) {
        ++nearTiles; gaps+=!ok;
      }
    }
    const auto &h = g_handoff;
    RTLog("[LOD-HANDOFF] xyzSections="+std::to_string(h.sections)+
          " missingFallbackTiles="+std::to_string(gaps)+"/"+std::to_string(nearTiles)+
          " sampleStride=16 traces="+std::to_string(h.traces)+" missInclSky="+std::to_string(h.misses)+
          " L0hits="+std::to_string(h.hits)+" oldMaskRejected="+std::to_string(h.rescued)+
          " maxHitChunks="+std::to_string(h.maxHit/16)+" hits512plus="+std::to_string(h.outer));
    std::string bands, byLod;
    for (int i=0;i<4;++i)
      bands+=" to"+std::to_string(128<<i)+"="+std::to_string(ready[i])+"/"+std::to_string(n[i]);
    for (int i=0;i<kFarLevels;++i)
      byLod+=" L"+std::to_string(i)+"="+std::to_string(h.byLod[i]);
    RTLog("[LOD-COVERAGE] tileBlocks=32 disjointBands"+bands);
    RTLog("[LOD-EVICT] regions="+std::to_string(h.evicted)+" recent30="+std::to_string(h.recent)+
          " forced="+std::to_string(h.forced)+" retryFailed="+std::to_string(h.retryFailed)+
          " bricks="+std::to_string(h.bricks)+" voxels="+std::to_string(h.voxels)+
          " effectiveVoxels="+std::to_string(g_voxelAlloc.used-std::min(g_voxelAlloc.used,g_pendingRetireVoxels))+byLod);
    g_handoff = {};
    const double blasMb =
        static_cast<double>(g_totalBlasBytes) / (1024.0 * 1024.0);
    if (g_uploadHiY > g_uploadLoY) {
      RTLog("[LOD-HEIGHT] builtY=[" + std::to_string(g_uploadLoY) + "," +
            std::to_string(g_uploadHiY) + ") bricksAbove320=" + std::to_string(g_uploadAbove) +
            " bricksBelowMinus64=" + std::to_string(g_uploadBelow));
      g_uploadLoY = 32767; g_uploadHiY = -32768;
      g_uploadAbove = g_uploadBelow = 0;
    }
    RTLog("[FAR-VOXEL-RT] regions=" + std::to_string(g_farRegions.size()) +
          " tlasInst=" + std::to_string(g_cachedTlasInstances.size()) +
          " (L0=" + std::to_string(g_lastLodInstCounts[0]) +
          "/L1=" + std::to_string(g_lastLodInstCounts[1]) +
          "/L2=" + std::to_string(g_lastLodInstCounts[2]) +
          "/L3=" + std::to_string(g_lastLodInstCounts[3]) +
          "/L4=" + std::to_string(g_lastLodInstCounts[4]) +
          "/L5=" + std::to_string(g_lastLodInstCounts[5]) +
          "/L6=" + std::to_string(g_lastLodInstCounts[6]) + ") radiusChunks=" +
          std::to_string(static_cast<int>(outerRadiusBlocks / 16.0f)) +
          " bricks=" + std::to_string(g_brickAlloc.used) + "/" +
          std::to_string(kMaxBricks) +
          " voxels=" + std::to_string(g_voxelAlloc.used) + "/" +
          std::to_string(kMaxVoxels) + " blasMB=" +
          std::to_string(static_cast<int>(blasMb * 10.0) / 10.0) +
          " phase2=ON");
  }
  return true;
}

void recordFarVoxelRtDeferredTrace(VkCommandBuffer cmd,
                                   bool emitTrailingBarrier) {
  if (!g_deferredFarTrace.pending || cmd == VK_NULL_HANDLE ||
      g_farTracePipeline == VK_NULL_HANDLE || g_farPipeLayout == VK_NULL_HANDLE) {
    g_deferredFarTrace.pending = false;
    return;
  }
  const DeferredFarVoxelTraceState st = g_deferredFarTrace;
  g_deferredFarTrace.pending = false;

  {
    ScopedVkDebugLabel farTraceLabel(cmd, "FarVoxel-BrickRT-PostK1");
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_farTracePipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            g_farPipeLayout, 0u, 1u,
                            &g_farDescSets[st.ringIdx], 0u, nullptr);
    vkCmdPushConstants(cmd, g_farPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                       sizeof(st.pc), &st.pc);
    vkCmdDispatch(cmd, (st.width + 7u) / 8u, (st.height + 7u) / 8u, 1u);
  }

  if (emitTrailingBarrier) {
    VkImageMemoryBarrier postImgs[5]{};
    for (uint32_t i = 0u; i < 5u; ++i) {
      postImgs[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      postImgs[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      postImgs[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      postImgs[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      postImgs[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
      postImgs[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      postImgs[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      postImgs[i].image = st.targets[i];
      postImgs[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0u, 0u, nullptr, 0u, nullptr, 5u, postImgs);
  }
}

// ============================================================================
// Far-Field True Night RT Pass (Plan A: ReSTIR DI + True Hardware Reflections)
// ============================================================================
static float computeCurrentRealNightFactor() {
  if (g_cameraUboMapped == nullptr) {
    return 0.0f;
  }
  const CameraUBO *ubo = static_cast<const CameraUBO *>(g_cameraUboMapped);
  const bool isOverworld = std::abs(ubo->weatherParams[2] - 1.0f) < 0.25f;
  if (!isOverworld || ubo->cameraInWater != 0u) {
    return 0.0f;
  }
  const float phase = ubo->historyParamsPadding1;
  const float angle = (phase - std::floor(phase)) * 6.28318530718f;
  const float realSunY = solarLatitudeCos() * std::sin(angle);
  // Matches GLSL: 1.0 - smoothstep(-0.02, 0.14, realSunY)
  const float t = std::clamp((realSunY - (-0.02f)) / (0.14f - (-0.02f)), 0.0f, 1.0f);
  const float s = t * t * (3.0f - 2.0f * t);
  return 1.0f - s;
}

static bool ensureFarNightRtResources() {
  if (g_farNightInitialized) {
    return true;
  }
  if (g_farNightInitFailed || !g_farInitialized || g_device == VK_NULL_HANDLE) {
    return false;
  }

  const VkDeviceSize lightPoolBytes =
      VkDeviceSize(kMaxFarNightLights) * sizeof(FarNightLightGpu);
  const VkDeviceSize gridL0Bytes =
      VkDeviceSize(kLightGridL0Buckets) * sizeof(FarLightGridBucketGpu);
  const VkDeviceSize gridL1Bytes =
      VkDeviceSize(kLightGridL1Buckets) * sizeof(FarLightGridBucketGpu);
  const VkDeviceSize uploadTotalBytes = lightPoolBytes + gridL0Bytes + gridL1Bytes;
  const VkDeviceSize taskBufBytes = kTaskEnd + sizeof(NightAuditBin) * kNightBins;

  const VkBufferUsageFlags devSsbo =
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  if (!createFarBuffer(lightPoolBytes, devSsbo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                       false, g_farNightLightBuf, g_farNightLightMem) ||
      !createFarBuffer(gridL0Bytes, devSsbo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                       false, g_farLightGridL0Buf, g_farLightGridL0Mem) ||
      !createFarBuffer(gridL1Bytes, devSsbo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                       false, g_farLightGridL1Buf, g_farLightGridL1Mem)) {
    RTLog("[FAR-BRICK-CACHE] failed to allocate GPU light/grid buffers");
    g_farNightInitFailed = true;
    return false;
  }

  const VkMemoryPropertyFlags hostCoherent =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  if (!createFarBuffer(uploadTotalBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                       hostCoherent, false, g_farLightUploadBuf,
                       g_farLightUploadMem) ||
      vkMapMemory(g_device, g_farLightUploadMem, 0u, uploadTotalBytes, 0u,
                  &g_farLightUploadMapped) != VK_SUCCESS ||
      !createFarBuffer(taskBufBytes,
                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                           VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                       hostCoherent, false, g_brickTaskBuf, g_brickTaskMem) ||
      vkMapMemory(g_device, g_brickTaskMem, 0u, taskBufBytes, 0u,
                  &g_brickTaskMapped) != VK_SUCCESS) {
    RTLog("[FAR-BRICK-CACHE] failed to allocate upload/task buffers");
    g_farNightInitFailed = true;
    return false;
  }
  for (uint32_t i = 0u; i < kFarRingCount; ++i) {
    if (!createFarBuffer(kTaskEnd, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         hostCoherent, false, g_brickTaskUploadBuf[i],
                         g_brickTaskUploadMem[i]) ||
        vkMapMemory(g_device, g_brickTaskUploadMem[i], 0u, kTaskEnd, 0u,
                    &g_brickTaskUploadMapped[i]) != VK_SUCCESS) {
      RTLog("[FAR-BRICK-CACHE] failed to allocate task upload ring buffers");
      g_farNightInitFailed = true;
      return false;
    }
    std::memset(g_brickTaskUploadMapped[i], 0, kTaskEnd);
  }
  std::memset(g_farLightUploadMapped, 0, uploadTotalBytes);
  std::memset(g_brickTaskMapped, 0, taskBufBytes);
  VkEventCreateInfo auditEvent{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
  if (vkCreateEvent(g_device, &auditEvent, nullptr, &g_nightAuditEvent) != VK_SUCCESS) {
    g_nightAuditEvent = VK_NULL_HANDLE;
    RTLog("[LOD-NIGHT-Y] event unavailable, sampling disabled");
  }

  // 24 shared bindings for orion_lod_brick_cache_update + orion_lod_night_rt
  std::array<VkDescriptorSetLayoutBinding, 24> bindings{};
  bindings[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u,
                 VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bindings[1] = {1u, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u,
                 VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  for (uint32_t b = 2u; b <= 11u; ++b) {
    bindings[b] = {b, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  }
  for (uint32_t b = 12u; b <= 19u; ++b) {
    bindings[b] = {b, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  }
  bindings[20] = {20u, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u,
                  VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bindings[21] = {21u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                  VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bindings[22] = {22u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u,
                  VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bindings[23] = {23u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u,
                  VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

  VkDescriptorSetLayoutCreateInfo dslci{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dslci.bindingCount = static_cast<uint32_t>(bindings.size());
  dslci.pBindings = bindings.data();
  if (vkCreateDescriptorSetLayout(g_device, &dslci, nullptr,
                                  &g_farNightDescLayout) != VK_SUCCESS) {
    g_farNightInitFailed = true;
    return false;
  }

  VkDescriptorPoolSize poolSizes[5] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u},
      {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 2u},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 10u},
      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 9u},
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2u}};
  VkDescriptorPoolCreateInfo dpci{
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpci.maxSets = 1u;
  dpci.poolSizeCount = 5u;
  dpci.pPoolSizes = poolSizes;
  if (vkCreateDescriptorPool(g_device, &dpci, nullptr, &g_farNightDescPool) !=
      VK_SUCCESS) {
    g_farNightInitFailed = true;
    return false;
  }

  VkDescriptorSetAllocateInfo dsai{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dsai.descriptorPool = g_farNightDescPool;
  dsai.descriptorSetCount = 1u;
  dsai.pSetLayouts = &g_farNightDescLayout;
  if (vkAllocateDescriptorSets(g_device, &dsai, &g_farNightDescSet) !=
      VK_SUCCESS) {
    g_farNightInitFailed = true;
    return false;
  }

  VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                          sizeof(FarNightRtPush)};
  VkPipelineLayoutCreateInfo plci{
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plci.setLayoutCount = 1u;
  plci.pSetLayouts = &g_farNightDescLayout;
  plci.pushConstantRangeCount = 1u;
  plci.pPushConstantRanges = &pcr;
  if (vkCreatePipelineLayout(g_device, &plci, nullptr, &g_farNightPipeLayout) !=
      VK_SUCCESS) {
    g_farNightInitFailed = true;
    return false;
  }

  auto buildNightPipe = [&](const char *spvPath, VkPipeline &outPipe) -> bool {
    std::vector<uint8_t> spv;
    try {
      spv = loadSpv(spvPath);
    } catch (const std::exception &e) {
      RTLog(std::string("[FAR-BRICK-CACHE] missing spv: ") + e.what());
      return false;
    }
    if (spv.empty()) {
      RTLog(std::string("[FAR-BRICK-CACHE] empty spv: ") + spvPath);
      return false;
    }
    VkShaderModule mod = createShaderModule(g_device, spv);
    VkComputePipelineCreateInfo cpci{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = mod;
    cpci.stage.pName = "main";
    cpci.layout = g_farNightPipeLayout;
    VkResult res = vkCreateComputePipelines(g_device, VK_NULL_HANDLE, 1u, &cpci,
                                            nullptr, &outPipe);
    vkDestroyShaderModule(g_device, mod, nullptr);
    if (res != VK_SUCCESS) {
      RTLog(std::string("[FAR-BRICK-CACHE] pipeline create failed: ") + spvPath);
      return false;
    }
    return true;
  };

  if (!buildNightPipe("shaders/orion_lod_brick_cache_update.comp.spv",
                      g_farBrickCacheUpdatePipeline) ||
      !buildNightPipe("shaders/orion_lod_night_rt.comp.spv",
                      g_farNightPipeline)) {
    g_farNightInitFailed = true;
    return false;
  }

  g_farNightInitialized = true;
  g_farNightLightsDirty = true;
  RTLog("[FAR-BRICK-CACHE] M2+M3 initialized: BrickPreFilter(24MB) + BrickRadCache(96MB) + VerifiedGrid(L0=32k/L1=16k)");
  return true;
}

void populateCloudCityLights(cloud_city::Field &out, uint32_t frame) {
  std::lock_guard<std::mutex> lock(g_cityMutex);
  out = frame - g_cityFrame <= 4u ? g_cityMap : cloud_city::Field{};
}

static void rebuildAndUploadNightLightGrid(VkCommandBuffer cmd, double camX,
                                           double camZ) {
  g_cpuNightLights.clear();
  uint32_t rawLights = 0;
  double regionalLoss = 0, regionalFolded = 0;
  for (const RegionKey &rk : g_activeTlasRegionKeys) {
    auto it = g_farRegions.find(rk);
    if (it == g_farRegions.end() || it->second.lights.empty()) {
      continue;
    }
    const auto &rl = it->second.lights;
    rawLights += it->second.beforeRegionCap;
    regionalLoss += it->second.regionalLoss;
    regionalFolded += it->second.regionalFolded;
    g_cpuNightLights.insert(g_cpuNightLights.end(), rl.begin(), rl.end());
  }

  {
    auto field = cloud_city::build(g_cpuNightLights, camX, camZ);
    std::lock_guard<std::mutex> lock(g_cityMutex);
    g_cityMap = field;
  }
  const auto beforeGlobal = g_cpuNightLights.size();
  auto countRanges = [&](uint32_t *bins, size_t count) {
    for (size_t i=0;i<count;++i) {
      const auto &lt=g_cpuNightLights[i];
      const double x=lt.posX-camX, z=lt.posZ-camZ;
      ++bins[night_budget::band(x*x+z*z)];
    }
  };
  uint32_t before[kNightBins]{}, after[kNightBins]{};
  countRanges(before,beforeGlobal);
  static night_budget::Planner plan;
  const auto cpuStart=std::chrono::steady_clock::now();
  g_farNightLightCount=plan.select(g_cpuNightLights,camX,camZ);
  const auto cpuGrid=std::chrono::steady_clock::now();
  countRanges(after,g_farNightLightCount);
  char summary[384];
  std::snprintf(summary,sizeof(summary),
      "[LOD-NIGHT-LIGHTS] raw=%u regionDropped=%u globalInput=%u globalDropped=%u kept=%u "
      "xzBeforeAfter=0-900:%u/%u,900-1800:%u/%u,1800-2600:%u/%u,2600-4096:%u/%u,4096-8192:%u/%u,8192+:%u/%u",
      rawLights,rawLights-uint32_t(beforeGlobal),uint32_t(beforeGlobal),
      uint32_t(beforeGlobal)-g_farNightLightCount,g_farNightLightCount,
      before[0],after[0],before[1],after[1],before[2],after[2],
      before[3],after[3],before[4],after[4],before[5],after[5]);

  if (g_cpuGridL0.size() != kLightGridL0Buckets) {
    g_cpuGridL0.resize(kLightGridL0Buckets);
  }
  std::memset(g_cpuGridL0.data(), 0,
              g_cpuGridL0.size() * sizeof(FarLightGridBucketGpu));
  if (g_cpuGridL1.size() != kLightGridL1Buckets) {
    g_cpuGridL1.resize(kLightGridL1Buckets);
  }
  std::memset(g_cpuGridL1.data(), 0,
              g_cpuGridL1.size() * sizeof(FarLightGridBucketGpu));
  g_cpuGridL0Flux.assign(size_t(kLightGridL0Buckets) * kLightGridSlots, -1.0f);
  g_cpuGridL1Flux.assign(size_t(kLightGridL1Buckets) * kLightGridSlots, -1.0f);

  // Collision-proof 4-step open-addressing linear probe storing exact (cx, cy, cz)
  auto insertVerifiedCell = [](std::vector<FarLightGridBucketGpu> &grid,
                               std::vector<float> &fluxArr, uint32_t mask,
                               int32_t cx, int32_t cy, int32_t cz,
                               uint32_t lightIdx, float luma) {
    const uint32_t h = farLightCellHash(cx, cy, cz, mask);
    for (uint32_t p = 0u; p < 4u; ++p) {
      const uint32_t bIdx = (h + p) & mask;
      FarLightGridBucketGpu &b = grid[bIdx];
      const size_t fBase = size_t(bIdx) * kLightGridSlots;
      if (b.count == 0u) {
        b.cellX = cx;
        b.cellY = cy;
        b.cellZ = cz;
        b.count = 1u;
        b.lights[0] = lightIdx;
        fluxArr[fBase] = luma;
        return;
      }
      if (b.cellX == cx && b.cellY == cy && b.cellZ == cz) {
        for (uint32_t s = 0u; s < b.count; ++s) {
          if (b.lights[s] == lightIdx) {
            return;
          }
        }
        if (b.count < kLightGridSlots) {
          const uint32_t s = b.count++;
          b.lights[s] = lightIdx;
          fluxArr[fBase + s] = luma;
          return;
        }
        uint32_t worstSlot = 0u;
        float worstFlux = fluxArr[fBase];
        for (uint32_t s = 1u; s < kLightGridSlots; ++s) {
          if (fluxArr[fBase + s] < worstFlux) {
            worstFlux = fluxArr[fBase + s];
            worstSlot = s;
          }
        }
        if (luma > worstFlux) {
          b.lights[worstSlot] = lightIdx;
          fluxArr[fBase + worstSlot] = luma;
        }
        return;
      }
    }
  };

  // Disjoint assignment by construction (ZERO double-counting between L0 and L1):
  //   Grid L0 (24m x 32m x 24m)  : local emissives (lod <= 1 && kind == 0)
  //   Grid L1 (96m x 128m x 96m) : skyline facades & L2-L4 clusters (lod >= 2 || kind >= 1)
  // Register into both cy and cy-1 so elevated streetlamps & skyscrapers illuminate roads beneath!
  g_farNightEmissiveCount = 0u;
  g_farNightFacadeCount = 0u;
  for (uint32_t i = 0u; i < g_farNightLightCount; ++i) {
    const FarNightLightGpu &lt = g_cpuNightLights[i];
    const uint32_t kind = (lt.packedMeta >> 11u) & 7u;
    const uint32_t lod = (lt.packedMeta >> 14u) & 7u;
    const float luma = lt.fluxR * 0.2126f + lt.fluxG * 0.7152f + lt.fluxB * 0.0722f;
    if (lod <= 1u && kind == 0u) {
      ++g_farNightEmissiveCount;
      const int32_t cx = static_cast<int32_t>(std::floor(lt.posX / 24.0f));
      const int32_t cy = static_cast<int32_t>(std::floor(lt.posY / 32.0f));
      const int32_t cz = static_cast<int32_t>(std::floor(lt.posZ / 24.0f));
      insertVerifiedCell(g_cpuGridL0, g_cpuGridL0Flux, kLightGridL0Mask, cx, cy, cz, i, luma);
      insertVerifiedCell(g_cpuGridL0, g_cpuGridL0Flux, kLightGridL0Mask, cx, cy - 1, cz, i, luma);
    } else {
      ++g_farNightFacadeCount;
      const int32_t cx = static_cast<int32_t>(std::floor(lt.posX / 96.0f));
      const int32_t cy = static_cast<int32_t>(std::floor(lt.posY / 128.0f));
      const int32_t cz = static_cast<int32_t>(std::floor(lt.posZ / 96.0f));
      insertVerifiedCell(g_cpuGridL1, g_cpuGridL1Flux, kLightGridL1Mask, cx, cy, cz, i, luma);
      insertVerifiedCell(g_cpuGridL1, g_cpuGridL1Flux, kLightGridL1Mask, cx, cy - 1, cz, i, luma);
    }
  }

  const auto cpuMerge=std::chrono::steady_clock::now();
  for (const auto *grid : {&g_cpuGridL0,&g_cpuGridL1})
    for (const auto &bucket : *grid)
      for (unsigned j=0;j<bucket.count;++j) plan.mark(bucket.lights[j]);
  plan.fold(g_cpuNightLights);
  const auto cpuEnd=std::chrono::steady_clock::now();
  auto elapsed=[](auto start,auto end) {
    return std::chrono::duration<double,std::milli>(end-start).count();
  };
  RTLog(summary);
  double input=regionalLoss, output=0;
  auto pct=[](double n,double d){ return d>0. ? 100.*n/d : -1.; };
  for(unsigned b=0;b<kNightBins;++b) {
    const auto &e=plan.energy[b];
    input+=e.input;
    output+=e.reachable+e.folded;
    char line[448];
    std::snprintf(line,sizeof(line),
        "[LOD-NIGHT-ENERGY] frame=%llu range=%s input=%u kept=%u grid=%u cells=%u/%u "
        "flux=%.3f selectedPct=%.3f gridPct=%.3f merged=%u limited=%u unmatched=%u "
        "recoveredFlux=%.3f finalPct=%.3f",
        (unsigned long long)g_farFrame,kNightRanges[b],before[b],after[b],e.live,e.covered,e.cells,
        e.input,pct(e.selected,e.input),pct(e.reachable,e.input),e.merged,e.limited,e.unmatched,
        e.folded,pct(e.reachable+e.folded,e.input));
    RTLog(line);
  }
  char line[320];
  std::snprintf(line,sizeof(line),
      "[LOD-NIGHT-BUDGET] frame=%llu rawFlux=%.3f regionFolded=%.3f regionLoss=%.3f "
      "gridFlux=%.3f totalPct=%.3f selectCpuMs=%.3f gridCpuMs=%.3f mergeCpuMs=%.3f",
      (unsigned long long)g_farFrame,input,regionalFolded,regionalLoss,output,pct(output,input),
      elapsed(cpuStart,cpuGrid),elapsed(cpuGrid,cpuMerge),elapsed(cpuMerge,cpuEnd));
  RTLog(line);

  const VkDeviceSize lightPoolBytes =
      VkDeviceSize(kMaxFarNightLights) * sizeof(FarNightLightGpu);
  const VkDeviceSize gridL0Bytes =
      VkDeviceSize(kLightGridL0Buckets) * sizeof(FarLightGridBucketGpu);
  const VkDeviceSize gridL1Bytes =
      VkDeviceSize(kLightGridL1Buckets) * sizeof(FarLightGridBucketGpu);
  auto *dst = static_cast<uint8_t *>(g_farLightUploadMapped);

  if (g_farNightLightCount > 0u) {
    std::memcpy(dst, g_cpuNightLights.data(),
                VkDeviceSize(g_farNightLightCount) * sizeof(FarNightLightGpu));
  }
  std::memcpy(dst + lightPoolBytes, g_cpuGridL0.data(), gridL0Bytes);
  std::memcpy(dst + lightPoolBytes + gridL0Bytes, g_cpuGridL1.data(), gridL1Bytes);

  VkMemoryBarrier preCopy{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  preCopy.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
  preCopy.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u, &preCopy, 0u,
                       nullptr, 0u, nullptr);

  if (g_farNightLightCount > 0u) {
    VkBufferCopy cpLights{0u, 0u,
                          VkDeviceSize(g_farNightLightCount) *
                              sizeof(FarNightLightGpu)};
    vkCmdCopyBuffer(cmd, g_farLightUploadBuf, g_farNightLightBuf, 1u, &cpLights);
  }
  VkBufferCopy cpL0{lightPoolBytes, 0u, gridL0Bytes};
  vkCmdCopyBuffer(cmd, g_farLightUploadBuf, g_farLightGridL0Buf, 1u, &cpL0);
  VkBufferCopy cpL1{lightPoolBytes + gridL0Bytes, 0u, gridL1Bytes};
  vkCmdCopyBuffer(cmd, g_farLightUploadBuf, g_farLightGridL1Buf, 1u, &cpL1);

  VkMemoryBarrier postCopy{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  postCopy.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  postCopy.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u, &postCopy,
                       0u, nullptr, 0u, nullptr);

  g_lastLightGridBuildFrame = g_farFrame;
  g_farNightLightsDirty = false;
}

static uint32_t buildBrickCacheUpdateTasks(double camX, double camZ,
                                           uint32_t &outFreshTasks,
                                           void *dstMapped) {
  outFreshTasks = 0u;
  if (dstMapped == nullptr || g_activeTlasRegionKeys.empty()) {
    return 0u;
  }

  // Face visit order: +Y roof, +X/-X/+Z/-Z walls first, -Y underside last
  static constexpr uint32_t kFaceOrder[6] = {2u, 0u, 1u, 4u, 5u, 3u};

  struct RegRef {
    MacroRegion *reg;
    double distSq;
  };
  std::vector<RegRef> freshRegs;
  std::vector<MacroRegion *> nearRegs;
  std::vector<MacroRegion *> farRegs;
  freshRegs.reserve(64u);
  nearRegs.reserve(g_activeTlasRegionKeys.size());
  farRegs.reserve(g_activeTlasRegionKeys.size());

  for (const RegionKey &rk : g_activeTlasRegionKeys) {
    auto it = g_farRegions.find(rk);
    if (it == g_farRegions.end()) {
      continue;
    }
    MacroRegion &r = it->second;
    if (r.regionSlot == UINT32_MAX || r.brickCount == 0u ||
        r.brickSubMasks.size() < r.brickCount) {
      continue;
    }
    const double half = 0.5 * static_cast<double>(kMacroBlocks[r.key.lod]);
    const double dx = (static_cast<double>(r.originWorldX) + half) - camX;
    const double dz = (static_cast<double>(r.originWorldZ) + half) - camZ;
    const double d2 = dx * dx + dz * dz;
    r.scheduledFresh = false;
    if (r.freshPassesLeft > 0u) {
      freshRegs.push_back({&r, d2});
    }
    if (d2 <= 380.0 * 380.0) {
      nearRegs.push_back(&r);
    } else {
      farRegs.push_back(&r);
    }
  }

  auto *outTasks = static_cast<BrickCacheTaskGpu *>(dstMapped);
  uint32_t total = 0u;
  const uint32_t totalBudget =
      freshRegs.empty() ? kSteadyBrickCacheTasks : kMaxBrickCacheTasks;

  auto emitFromRegion = [&](MacroRegion &r, uint32_t &cursor, uint32_t maxEmit,
                            bool isFresh) -> uint32_t {
    const uint32_t totalSlots = r.brickCount * 48u; // brick * 8 sub * 6 face
    if (totalSlots == 0u || maxEmit == 0u) {
      return 0u;
    }
    uint32_t emitted = 0u;
    uint32_t steps = 0u;
    while (emitted < maxEmit && steps < totalSlots) {
      const uint32_t cur = cursor;
      const uint32_t faceOrderIdx = cur / (r.brickCount * 8u);
      const uint32_t rem = cur % (r.brickCount * 8u);
      const uint32_t bi = rem >> 3u;
      const uint32_t subIdx = rem & 7u;
      cursor = (cur + 1u);
      if (cursor >= totalSlots) {
        cursor = 0u;
        if (isFresh && r.freshPassesLeft > 0u) {
          --r.freshPassesLeft;
        }
      }
      ++steps;
      if ((r.brickSubMasks[bi] & (1u << subIdx)) == 0u) {
        continue;
      }
      const uint32_t faceIdx = kFaceOrder[faceOrderIdx % 6u];
      const uint32_t brickId = r.brickOffset + bi;
      BrickCacheTaskGpu t{};
      t.packedId = (brickId & 0xFFFFFu) | ((subIdx & 7u) << 20u) |
                   ((faceIdx & 7u) << 23u) | (isFresh ? (1u << 26u) : 0u);
      t.regIdx = r.regionSlot;
      outTasks[total++] = t;
      ++emitted;
      if (isFresh && r.freshPassesLeft == 0u) {
        break;
      }
    }
    return emitted;
  };

  // Tier 0: Newly loaded / unlit regions (closest to camera first, up to 2,048 tasks/frame)
  if (!freshRegs.empty()) {
    // Give distant bricks their first pass before repeating nearby warmups.
    std::sort(freshRegs.begin(), freshRegs.end(), [](const RegRef &a, const RegRef &b) {
      if (a.reg->freshPassesLeft != b.reg->freshPassesLeft)
        return a.reg->freshPassesLeft > b.reg->freshPassesLeft;
      return a.distSq < b.distSq;
    });
    const uint32_t freshCap = std::min(2048u, totalBudget);
    for (const RegRef &rr : freshRegs) {
      if (total >= freshCap) {
        break;
      }
      const uint32_t slice = std::min(192u, freshCap - total);
      rr.reg->scheduledFresh = true; // single writer per face per dispatch
      outFreshTasks += emitFromRegion(*rr.reg, rr.reg->freshCursor, slice, true);
    }
  }

  // Tier 1 (Near-mid < 380m: 60%) & Tier 2 (Far >= 380m: 40%) steady-state cycling
  const uint32_t remBudget = (totalBudget > total) ? (totalBudget - total) : 0u;
  uint32_t nearBudget = farRegs.empty() ? remBudget : (remBudget * 60u) / 100u;
  uint32_t farBudget = remBudget - nearBudget;
  if (nearRegs.empty()) {
    farBudget = remBudget;
    nearBudget = 0u;
  }

  if (nearBudget > 0u && !nearRegs.empty()) {
    const uint32_t nReg = static_cast<uint32_t>(nearRegs.size());
    uint32_t left = nearBudget;
    uint32_t visited = 0;
    while (visited < nReg && left > 0u) {
      MacroRegion *r = nearRegs[(g_brickCacheNearRegionCursor + visited++) % nReg];
      if (r->scheduledFresh) continue;
      const uint32_t slice = std::min(64u, left);
      const uint32_t done = emitFromRegion(*r, r->steadyCursor, slice, false);
      left -= done;
    }
    g_brickCacheNearRegionCursor = (g_brickCacheNearRegionCursor + visited) % nReg;
    farBudget += left;
  }

  if (farBudget > 0u && !farRegs.empty()) {
    const uint32_t nReg = static_cast<uint32_t>(farRegs.size());
    uint32_t left = farBudget;
    uint32_t visited = 0;
    while (visited < nReg && left > 0u) {
      MacroRegion *r = farRegs[(g_brickCacheFarRegionCursor + visited++) % nReg];
      if (r->scheduledFresh) continue;
      const uint32_t slice = std::min(48u, left);
      const uint32_t done = emitFromRegion(*r, r->steadyCursor, slice, false);
      left -= done;
    }
    g_brickCacheFarRegionCursor = (g_brickCacheFarRegionCursor + visited) % nReg;
  }

  return total;
}

static void updateFarNightDescriptorSetIfNeeded(
    VkImageView lodColorView, VkImageView lodNormalMatView,
    VkImageView lodDepthView, VkAccelerationStructureKHR nearTlasHandle,
    VkImageView atlasView, VkSampler atlasSampler, VkImageView aerialView,
    bool hasAerial) {
  if (g_farNightBoundRtOut == g_rtOutputView &&
      g_farNightBoundDepth == g_dlssDepthView &&
      g_farNightBoundDiffAlb == g_rrDiffuseAlbedoView &&
      g_farNightBoundNormRough == g_rrNormalRoughnessView &&
      g_farNightBoundLodCol == lodColorView &&
      g_farNightBoundLodNorm == lodNormalMatView &&
      g_farNightBoundLodDepth == lodDepthView &&
      g_farNightBoundSpecHit == g_rrSpecularHitDistanceView &&
      g_farNightBoundHitInfo == g_farHitInfoView &&
      g_farNightBoundCam == g_cameraUboBuffer &&
      g_farNightBoundNearTlas == nearTlasHandle &&
      g_farNightBoundAtlas == atlasView &&
      g_farNightBoundAtlasGeneration == g_voxyAtlasGeneration &&
      g_farNightBoundAerial == aerialView) {
    return;
  }

  if (g_farNightBoundCam != VK_NULL_HANDLE) {
    FGDeviceWaitIdle(g_device);
  }

  VkDescriptorSet ds = g_farNightDescSet;
  VkDescriptorBufferInfo camInfo{g_cameraUboBuffer, 0u, sizeof(CameraUBO)};
  VkWriteDescriptorSetAccelerationStructureKHR farAsW{
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
  farAsW.accelerationStructureCount = 1u;
  farAsW.pAccelerationStructures = &g_farSingleTlas;

  VkWriteDescriptorSetAccelerationStructureKHR nearAsW{
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
  nearAsW.accelerationStructureCount = 1u;
  nearAsW.pAccelerationStructures = &nearTlasHandle;

  VkDescriptorBufferInfo ssbos[10] = {
      {g_regionMetaBuf, 0u, VK_WHOLE_SIZE},
      {g_brickMetaBuf, 0u, VK_WHOLE_SIZE},
      {g_brickMaskBuf, 0u, VK_WHOLE_SIZE},
      {g_voxelMatBuf, 0u, VK_WHOLE_SIZE},
      {g_farNightLightBuf, 0u, VK_WHOLE_SIZE},
      {g_farLightGridL0Buf, 0u, VK_WHOLE_SIZE},
      {g_farLightGridL1Buf, 0u, VK_WHOLE_SIZE},
      {g_brickPreFilterBuf, 0u, VK_WHOLE_SIZE},
      {g_brickRadCacheBuf, 0u, VK_WHOLE_SIZE},
      {g_brickTaskBuf, 0u, VK_WHOLE_SIZE}};

  VkDescriptorImageInfo imgs[8] = {
      {VK_NULL_HANDLE, g_rtOutputView, VK_IMAGE_LAYOUT_GENERAL},
      {VK_NULL_HANDLE, g_dlssDepthView, VK_IMAGE_LAYOUT_GENERAL},
      {VK_NULL_HANDLE, g_rrDiffuseAlbedoView, VK_IMAGE_LAYOUT_GENERAL},
      {VK_NULL_HANDLE, g_rrNormalRoughnessView, VK_IMAGE_LAYOUT_GENERAL},
      {VK_NULL_HANDLE, lodColorView, VK_IMAGE_LAYOUT_GENERAL},
      {VK_NULL_HANDLE, lodNormalMatView, VK_IMAGE_LAYOUT_GENERAL},
      {VK_NULL_HANDLE, lodDepthView, VK_IMAGE_LAYOUT_GENERAL},
      {VK_NULL_HANDLE, g_rrSpecularHitDistanceView, VK_IMAGE_LAYOUT_GENERAL}};

  VkDescriptorImageInfo atlasInfo{atlasSampler, atlasView,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkDescriptorImageInfo aerialInfo{
      hasAerial ? g_hilLutSampler : atlasSampler, aerialView,
      hasAerial ? VK_IMAGE_LAYOUT_GENERAL
                : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkDescriptorImageInfo hitInfoImg{VK_NULL_HANDLE, g_farHitInfoView,
                                   VK_IMAGE_LAYOUT_GENERAL};

  std::array<VkWriteDescriptorSet, 24> writes{};
  writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               nullptr, ds, 0u, 0u, 1u,
               VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &camInfo, nullptr};
  writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               &farAsW, ds, 1u, 0u, 1u,
               VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, nullptr, nullptr,
               nullptr};
  for (uint32_t i = 0u; i < 10u; ++i) {
    writes[2u + i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                      nullptr, ds, 2u + i, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ssbos[i],
                      nullptr};
  }
  for (uint32_t i = 0u; i < 8u; ++i) {
    writes[12u + i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       nullptr, ds, 12u + i, 0u, 1u,
                       VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &imgs[i], nullptr,
                       nullptr};
  }
  writes[20] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                &nearAsW, ds, 20u, 0u, 1u,
                VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, nullptr, nullptr,
                nullptr};
  writes[21] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr, ds, 21u, 0u, 1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &atlasInfo, nullptr,
                nullptr};
  writes[22] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr, ds, 22u, 0u, 1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &aerialInfo, nullptr,
                nullptr};
  writes[23] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr, ds, 23u, 0u, 1u,
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &hitInfoImg, nullptr,
                nullptr};
  vkUpdateDescriptorSets(g_device, static_cast<uint32_t>(writes.size()),
                         writes.data(), 0u, nullptr);

  g_farNightBoundRtOut = g_rtOutputView;
  g_farNightBoundDepth = g_dlssDepthView;
  g_farNightBoundDiffAlb = g_rrDiffuseAlbedoView;
  g_farNightBoundNormRough = g_rrNormalRoughnessView;
  g_farNightBoundLodCol = lodColorView;
  g_farNightBoundLodNorm = lodNormalMatView;
  g_farNightBoundLodDepth = lodDepthView;
  g_farNightBoundSpecHit = g_rrSpecularHitDistanceView;
  g_farNightBoundHitInfo = g_farHitInfoView;
  g_farNightBoundCam = g_cameraUboBuffer;
  g_farNightBoundNearTlas = nearTlasHandle;
  g_farNightBoundAtlas = atlasView;
  g_farNightBoundAtlasGeneration = g_voxyAtlasGeneration;
  g_farNightBoundAerial = aerialView;
}

bool isFarVoxelNightRtActiveThisFrame() {
  if (!g_farRenderedThisFrame || !g_farSingleTlasBuiltOnce ||
      g_cachedTlasInstances.empty() || g_farNightInitFailed) {
    return false;
  }
  return computeCurrentRealNightFactor() > 0.01f;
}

bool recordFarVoxelNightRtPass(VkCommandBuffer cmd, uint32_t renderWidth,
                               uint32_t renderHeight, VkImageView lodColorView,
                               VkImageView lodNormalMatView,
                               VkImageView lodDepthView, VkImageView atlasView,
                               VkImageView atlasFallbackView,
                               VkSampler atlasSampler,
                               VkImageView skyAerialView, bool hasSkyAerial) {
  const float nightFactor = computeCurrentRealNightFactor();
  if (nightFactor <= 0.01f || !g_farRenderedThisFrame ||
      !g_farSingleTlasBuiltOnce || g_cachedTlasInstances.empty() ||
      cmd == VK_NULL_HANDLE || renderWidth == 0u || renderHeight == 0u ||
      g_cameraUboMapped == nullptr || g_rtOutputView == VK_NULL_HANDLE ||
      g_dlssDepthView == VK_NULL_HANDLE ||
      g_rrDiffuseAlbedoView == VK_NULL_HANDLE ||
      g_rrNormalRoughnessView == VK_NULL_HANDLE ||
      lodColorView == VK_NULL_HANDLE ||
      lodNormalMatView == VK_NULL_HANDLE ||
      lodDepthView == VK_NULL_HANDLE ||
      g_farHitInfoView == VK_NULL_HANDLE ||
      g_rrSpecularHitDistanceView == VK_NULL_HANDLE) {
    return false;
  }

  if (!ensureFarNightRtResources()) {
    return false;
  }

  const CameraUBO *ubo = static_cast<const CameraUBO *>(g_cameraUboMapped);
  const double effCamX = static_cast<double>(ubo->viewInverse[12]);
  const double effCamY = static_cast<double>(ubo->viewInverse[13]);
  const double effCamZ = static_cast<double>(ubo->viewInverse[14]);

  const bool hasAtlas = (atlasView != VK_NULL_HANDLE && atlasSampler != VK_NULL_HANDLE);
  VkImageView boundAtlas = hasAtlas ? atlasView : atlasFallbackView;
  if (boundAtlas == VK_NULL_HANDLE || atlasSampler == VK_NULL_HANDLE) {
    return false;
  }
  // Rescore a static grid as the camera moves across distance bands.
  static double lastX=0, lastZ=0;
  const double dx=effCamX-lastX, dz=effCamZ-lastZ;
  const bool rebuild=(g_farNightLightsDirty || dx*dx+dz*dz>=64.*64.) &&
      (g_farNightLightCount==0u || g_farFrame-g_lastLightGridBuildFrame>=kNightLightGridRebuildIntervalFrames);
  const bool timed=g_nightTimer.begin(cmd,rebuild,ubo->frameCount);
  if(rebuild) {
    rebuildAndUploadNightLightGrid(cmd,effCamX,effCamZ);
    lastX=effCamX; lastZ=effCamZ;
  }
  if(timed) g_nightTimer.stamp(cmd,1);
  const bool effAerial =
      (hasSkyAerial && skyAerialView != VK_NULL_HANDLE &&
       g_hilLutSampler != VK_NULL_HANDLE);
  VkImageView boundAerial = effAerial ? skyAerialView : boundAtlas;

  const bool hasNearTlas = (g_tlas != VK_NULL_HANDLE);
  VkAccelerationStructureKHR boundNearTlas =
      hasNearTlas ? g_tlas : g_farSingleTlas;

  updateFarNightDescriptorSetIfNeeded(lodColorView, lodNormalMatView,
                                      lodDepthView, boundNearTlas, boundAtlas,
                                      atlasSampler, boundAerial, effAerial);

  const uint32_t taskRingIdx =
      static_cast<uint32_t>(g_farNightLogCounter % kFarRingCount);
  uint32_t freshTasks = 0u;
  const uint32_t numTasks =
      (g_farNightLightCount > 0u)
          ? buildBrickCacheUpdateTasks(effCamX, effCamZ, freshTasks,
                                       g_brickTaskUploadMapped[taskRingIdx])
          : 0u;

  const int32_t camIntX = static_cast<int32_t>(std::floor(effCamX));
  const int32_t camIntY = static_cast<int32_t>(std::floor(effCamY));
  const int32_t camIntZ = static_cast<int32_t>(std::floor(effCamZ));

  FarNightRtPush pc{};
  pc.camOriginInt[0] = camIntX;
  pc.camOriginInt[1] = camIntY;
  pc.camOriginInt[2] = camIntZ;
  pc.width = renderWidth;
  pc.camOriginFrac[0] = static_cast<float>(effCamX - static_cast<double>(camIntX));
  pc.camOriginFrac[1] = static_cast<float>(effCamY - static_cast<double>(camIntY));
  pc.camOriginFrac[2] = static_cast<float>(effCamZ - static_cast<double>(camIntZ));
  pc.height = renderHeight;
  pc.tlasAnchorInt[0] = g_cachedTlasAnchorX;
  pc.tlasAnchorInt[1] = 0;
  pc.tlasAnchorInt[2] = g_cachedTlasAnchorZ;
  {
    std::lock_guard<std::mutex> lock(g_cityMutex);
    g_cityFrame = ubo->frameCount;
  }
  pc.frameSeed = ubo->frameCount;
  pc.lightCount = g_farNightLightCount;
  pc.flags = (hasNearTlas ? 1u : 0u) | (hasAtlas ? 2u : 0u) |
             (effAerial ? 4u : 0u);
  pc.nightFactor = nightFactor;
  pc.maxTraceDist = g_lastNightMaxTraceDist;
  pc.jitterX = ubo->cloudLightParams[0];
  pc.jitterY = ubo->cloudLightParams[1];
  pc.numUpdateTasks = numTasks;

  // One sparse capture at a time. The task prefix remains available to
  // the cache updater. Read the coherent tail only after device completion.
  auto *auditTail = static_cast<uint8_t *>(g_brickTaskMapped) + kTaskEnd;
  if (g_nightAuditPending && vkGetEventStatus(g_device, g_nightAuditEvent) == VK_EVENT_SET) {
    NightAuditBin bins[kNightBins];
    std::memcpy(bins, auditTail, sizeof(bins));
    for (uint32_t i = 0; i < kNightBins; ++i) {
      const auto &b = bins[i];
      const double denom = 4096.0 * std::max(b.count, 1u);
      char line[256];
      std::snprintf(line,sizeof(line),
          "[LOD-NIGHT-Y] frame=%u range=%s n=%u source=%u lifted=%u before=%.7f added=%.7f after=%.7f clipped=%u",
          g_nightAuditFrame,kNightRanges[i],b.count,b.source,b.brightened,
          b.before/denom,b.added/denom,(double(b.before)+b.added)/denom,b.clipped);
      RTLog(std::string(line));
      const double scale = 16384.0 * std::max(b.count, 1u);
      const double now = (double(b.before)+b.added)/denom;
      const double delta = b.delta/scale;
      char cacheLine[384];
      std::snprintf(cacheLine,sizeof(cacheLine),
          "[LOD-NIGHT-CACHE] frame=%u range=%s n=%u reads=%u lit=%u surfaceY=%.8f "
          "oldFadeY=%.8f newFadeY=%.8f deltaY=%.8f probes=%u valid=%u meanAgeFrames=%.2f over600=%u",
          g_nightAuditFrame,kNightRanges[i],b.count,b.reads,b.lit,b.surface/scale,
          std::max(0.0,now-delta),now,delta,b.probes,b.valid,
          b.valid ? double(b.age)/b.valid : -1.0,b.stale);
      RTLog(std::string(cacheLine));
    }
    if (vkResetEvent(g_device, g_nightAuditEvent) != VK_SUCCESS) {
      RTLog("[LOD-NIGHT-Y] event reset failed");
      vkDestroyEvent(g_device, g_nightAuditEvent, nullptr);
      g_nightAuditEvent = VK_NULL_HANDLE;
    }
    g_nightAuditPending = false;
  }
  const bool sampleNight = g_nightAuditEvent && !g_nightAuditPending &&
                           g_farNightLogCounter % 120u == 0u;
  if (sampleNight) {
    std::memset(auditTail, 0, sizeof(NightAuditBin)*kNightBins);
    pc.flags |= 8u;
    g_nightAuditFrame = pc.frameSeed;
  }

  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_farNightPipeLayout, 0u, 1u, &g_farNightDescSet, 0u,
                          nullptr);
  vkCmdPushConstants(cmd, g_farNightPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                     sizeof(pc), &pc);

  if(timed) g_nightTimer.stamp(cmd,2);
  // Pass 1 (M3): Async World-Space Brick Surface Radiance Cache Updater (3 shadow rays + 1 GI ray / task)
  if (numTasks > 0u) {
    VkBufferMemoryBarrier preTaskCopy{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    preTaskCopy.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    preTaskCopy.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    preTaskCopy.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preTaskCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preTaskCopy.buffer = g_brickTaskBuf;
    preTaskCopy.offset = 0u;
    preTaskCopy.size = kTaskEnd;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 1u,
                         &preTaskCopy, 0u, nullptr);

    VkBufferCopy taskCopy{0u, 0u,
                          VkDeviceSize(numTasks) * sizeof(BrickCacheTaskGpu)};
    vkCmdCopyBuffer(cmd, g_brickTaskUploadBuf[taskRingIdx], g_brickTaskBuf, 1u,
                    &taskCopy);

    VkBufferMemoryBarrier postTaskCopy{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    postTaskCopy.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    postTaskCopy.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    postTaskCopy.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    postTaskCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    postTaskCopy.buffer = g_brickTaskBuf;
    postTaskCopy.offset = 0u;
    postTaskCopy.size = kTaskEnd;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr,
                         1u, &postTaskCopy, 0u, nullptr);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                      g_farBrickCacheUpdatePipeline);
    vkCmdDispatch(cmd, (numTasks + 63u) / 64u, 1u, 1u);

    VkMemoryBarrier ssboBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    ssboBar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    ssboBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 1u, &ssboBar,
                         0u, nullptr, 0u, nullptr);
  }

  if(timed) g_nightTimer.stamp(cmd,3);
  // Pass 2 (M2 + M3): Trilinear Brick Cache Read + Pre-Filtered Emissives + Shimmer-Free RT Reflections
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_farNightPipeline);
  vkCmdDispatch(cmd, (renderWidth + 7u) / 8u, (renderHeight + 7u) / 8u, 1u);
  if(timed) g_nightTimer.finish(cmd,numTasks);
  if (sampleNight) {
    VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    host.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_HOST_BIT,
                         0,1,&host,0,nullptr,0,nullptr);
    vkCmdSetEvent(cmd,g_nightAuditEvent,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    g_nightAuditPending = true;
  }

  VkImageMemoryBarrier postImgs[4]{};
  VkImage postTargets[4] = {g_rtOutputImage, g_rrDiffuseAlbedoImage,
                            g_rrNormalRoughnessImage,
                            g_rrSpecularHitDistanceImage};
  for (uint32_t i = 0u; i < 4u; ++i) {
    postImgs[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    postImgs[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    postImgs[i].dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    postImgs[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    postImgs[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    postImgs[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    postImgs[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    postImgs[i].image = postTargets[i];
    postImgs[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
  }
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0u, 0u, nullptr, 0u, nullptr, 4u, postImgs);

  ++g_farNightLogCounter;
  if (g_farNightLogCounter == 45u || (g_farNightLogCounter % 300u) == 0u) {
    char buf[224];
    std::snprintf(buf, sizeof(buf),
                  "[FAR-BRICK-CACHE] tasks=%u (fresh=%u) lights=%u (em=%u fac=%u) activeRegions=%u",
                  numTasks, freshTasks, g_farNightLightCount,
                  g_farNightEmissiveCount, g_farNightFacadeCount,
                  static_cast<uint32_t>(g_activeTlasRegionKeys.size()));
    RTLog(std::string(buf));
  }
  return true;
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_submitOrionLodColumnBricks(
    JNIEnv *env, jclass, jint lodLevel, jint colX, jint colZ,
    jbyteArray brickMetaBytes, jbyteArray brickMaskBytes,
    jintArray voxelMats) {
  if (env == nullptr || lodLevel < 0 || lodLevel >= kFarLevels ||
      brickMetaBytes == nullptr || brickMaskBytes == nullptr ||
      voxelMats == nullptr) {
    return;
  }

  const jsize metaLen = env->GetArrayLength(brickMetaBytes);
  const jsize maskLen = env->GetArrayLength(brickMaskBytes);
  const jsize matLen = env->GetArrayLength(voxelMats);
  if (metaLen <= 0 || (metaLen % 16) != 0 || maskLen != (metaLen / 16) * 64 ||
      matLen <= 0) {
    return;
  }

  const size_t brickCount = static_cast<size_t>(metaLen / 16);
  CpuColumnBricks col;
  col.metas.resize(brickCount);
  col.masks.resize(static_cast<size_t>(maskLen));
  col.voxelMats.resize(static_cast<size_t>(matLen));

  env->GetByteArrayRegion(brickMetaBytes, 0, metaLen,
                          reinterpret_cast<jbyte *>(col.metas.data()));
  env->GetByteArrayRegion(brickMaskBytes, 0, maskLen,
                          reinterpret_cast<jbyte *>(col.masks.data()));
  env->GetIntArrayRegion(voxelMats, 0, matLen,
                         reinterpret_cast<jint *>(col.voxelMats.data()));

  std::lock_guard<std::mutex> lk(g_farMutex);
  g_farPendingCols[{static_cast<int32_t>(lodLevel),
                    static_cast<int32_t>(colX),
                    static_cast<int32_t>(colZ)}] = std::move(col);
  g_farPendingCount.store(static_cast<int32_t>(g_farPendingCols.size()),
                          std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_setOrionLodGrassTiles(
    JNIEnv *, jclass, jint grassTopTileId, jint grassSideTileId) {
  const uint32_t topSafe =
      (grassTopTileId >= 0 && grassTopTileId < 2047)
          ? static_cast<uint32_t>(grassTopTileId)
          : 2047u;
  const uint32_t sideSafe =
      (grassSideTileId >= 0 && grassSideTileId < 2047)
          ? static_cast<uint32_t>(grassSideTileId)
          : 2047u;
  g_farGrassTopTile.store(topSafe, std::memory_order_relaxed);
  g_farGrassSideTile.store(sideSafe, std::memory_order_relaxed);
}
